# libmsi2500 API reference

Signal processing (spectrum, demodulators, signal detection, RDS, Mode S) has its own guide: [DSP.md](DSP.md).

This covers version 0.9.0. The header [`include/msi2500.h`](../include/msi2500.h) is the authoritative contract. This page explains how to use it.

## Concepts

- **Handle.** `msi_dev *` is opaque. Each handle owns its own libusb context and one USB thread while streaming, so handles for different receivers are fully independent.
- **Samples.** The receive callback gets interleaved signed 16-bit I/Q (`I0, Q0, I1, Q1, …`), left-justified to full scale (±32767) whatever wire format is in use. The pointer is valid only for the duration of the call.
- **Threads.** Every function is thread-safe. Callbacks run on the library's USB thread. Keep them short (copy into a ring buffer and process elsewhere), and never call `msi_stop_rx()` or `msi_close()` for the same device from inside a callback.
- **Errors.** Functions return `MSI_OK` (0) or a negative `MSI_ERR_*` code. `msi_strerror()` gives the text.

## Minimal receiver

```c
#include <msi2500.h>
#include <stdio.h>
#include <unistd.h>

static void on_iq(const int16_t *iq, size_t n, void *ctx)
{
    fwrite(iq, 4, n, (FILE *)ctx);          /* n complex samples, 4 bytes each */
}

int main(void)
{
    msi_dev *dev;
    int r = msi_open(&dev, 0);
    if (r) { fprintf(stderr, "%s\n", msi_strerror(r)); return 1; }

    msi_set_sample_rate(dev, 2400000);
    msi_set_frequency(dev, 104900000);
    msi_set_gain(dev, 60);
    msi_set_ppm(dev, 1.35);                 /* from calibration, see below */

    FILE *out = fopen("capture.cs16", "wb");
    msi_start_rx(dev, on_iq, out);
    sleep(10);
    msi_stop_rx(dev);
    fclose(out);
    msi_close(dev);
    return 0;
}
```

Build it with `cc app.c $(pkg-config --cflags --libs libmsi2500 libusb-1.0)`.

## Discovery and opening

| Function | Notes |
|---|---|
| `msi_device_count()` | Number of attached `1df7:2500` receivers. |
| `msi_list_devices(list, max)` | Fills `msi_device_info_t` entries and returns the total found. `path` is the USB topology (`bus-port.port`). It stays the same across replugs into the same port, so use it to tell several receivers apart. |
| `msi_open(&dev, index)` | Opens by position in the list. |
| `msi_open_path(&dev, path)` | Opens by topology path. Use this when several receivers are attached. |
| `msi_close(dev)` | Stops streaming, puts the tuner and ADC to sleep, and frees the handle. Safe after an unplug. |

Opening checks that the device answers a control request. If the control endpoint is wedged, the library resets the device and tries once more before returning `MSI_ERR_USB`. `MSI_ERR_ACCESS` means another process holds the device, or (on Linux) you need a udev rule.

## Configuration

| Setter | Range | While streaming |
|---|---|---|
| `msi_set_sample_rate` | 1.3–12.096 MS/s | `MSI_ERR_BUSY` |
| `msi_set_format` | `MSI_FMT_AUTO`, `14BIT`, `12BIT`, `10BIT`, `8BIT` | `MSI_ERR_BUSY` |
| `msi_set_transfer` | `MSI_XFER_ISOC` (default and only supported mode; `MSI_XFER_BULK` returns `MSI_ERR_UNSUPPORTED`, see below) | `MSI_ERR_BUSY` |
| `msi_set_frequency` | 100 kHz–2 GHz, except 250–420 MHz (`MSI_ERR_UNSUPPORTED`; check with `msi_frequency_supported`) | live |
| `msi_set_bandwidth` | 0 (auto) or 200 kHz–8 MHz, rounded up to 200k / 300k / 600k / 1.536M / 5M / 6M / 7M / 8M (`msi_list_bandwidths`) | live |
| `msi_set_gain` | 0–102 dB total | live |
| `msi_set_gain_reduction` | LNA on/off (24 dB), mixer on/off (19 dB), baseband 0–59 dB | live |
| `msi_set_ppm` | ±200 ppm | tuning is live; sample rate applies at the next start |

`AUTO` format picks the deepest format the rate allows: 14-bit up to 6.048 MS/s, 12-bit up to 8.064, 10+2-bit up to 9.216, and 8-bit up to 12.096. Keep `AUTO`. Forcing 8-bit below 9.2 MS/s produced about 30 times more dropped USB transfers on macOS (research log, 2026-12-01 night, item 9).

The `msi_get_actual_*` getters return what the synthesizers really produce. Tuning resolution is below 1 Hz up to 960 MHz and about 4 Hz in L-band. Sample-rate resolution is below 1 Hz.

### IF filters

The tuner has eight analogue filters ahead of the ADC. By default (`msi_set_bandwidth(dev, 0)`) the library uses the widest that fits the sample rate. Measured from the receiver's own noise with `tools/msi_filters.c`, every filter's −3 dB width is within 10% of its rating:

| Filter | −3 dB width measured | Noise at the edge of the capture |
|---|---|---|
| 200 kHz | 220 kHz | −43 dB (2.048 MS/s) |
| 300 kHz | 326 kHz | −44 dB |
| 600 kHz | 656 kHz | −43 dB |
| 1.536 MHz | 1.66 MHz | −47 dB (4.096 MS/s) |
| 5 / 6 / 7 MHz | 4.84 / 5.90 / 6.79 MHz | −32 / −29 / −27 dB (8.064 MS/s) |

A narrow filter is for listening to one channel near a strong transmitter elsewhere in the band. That transmitter then never reaches the ADC, so automatic gain can go higher before anything clips. Put the channel off centre (clear of the DC notch) but inside the filter. On a quiet antenna the benefit is small: on the unit tested, automatic gain went up 2–3 dB on FM broadcast with a 300 kHz filter instead of 1.536 MHz.

### Fast retuning (settle hold)

`msi_set_frequency()` can be called while streaming. On its own, the callback keeps receiving about 1 ms of the old frequency after the call returns (what was already captured), and then a short transient while the synthesizer locks. A scanner used to guess, sleeping and discarding for several milliseconds per hop.

`msi_set_settle_hold(dev, 1, 0)` removes the guessing. From the moment `msi_set_frequency()` is called, the library withholds samples until the tuner has settled. It knows when each block was captured from the device's own sample counter. After the call returns, a scanner can discard what it had buffered and use the next samples at once. Measured with `tools/msi_settle.c` on the 24 MHz reference harmonics:

| Retune | Synthesizer settles in | Held by default |
|---|---|---|
| within a band, any distance | 0.1–0.25 ms | 2.5 ms after the call |
| across bands (LO divider change) | 0.4–0.75 ms | 3 ms after the call |

Across 1,185 test hops with the hold on, no sample of the old frequency or of the transient reached the callback. Including the samples that were in flight, each hop costs about 5 ms of data. `msi_get_retune_stats()` counts retunes and withheld samples. Withheld samples are not counted as lost.

A retune within a band now sends five control transfers instead of nine. The front-end switches, the mode/filter word and the gain are written only when they change, and the call takes 0.73 ms instead of 1.12 ms.

## Power when idle

Whenever a handle is not streaming, the tuner is in standby (synthesizer, LNA and mixers off) and the ADC is asleep. That covers the time after `msi_open()` and after `msi_stop_rx()`, so applications that keep a handle open between uses (SoapySDR programs, for example) no longer keep the tuner running. `msi_start_rx()` programs everything again. It costs nothing measurable: first samples arrive 227 ms after start either way. The current saved was not measured, because that needs a USB power meter.

## Plug and unplug

```c
static void on_plug(int arrived, const msi_device_info_t *info, void *ctx)
{
    printf("%s %s\n", arrived ? "plugged in" : "unplugged", info->path);
}

msi_monitor *m;
msi_monitor_start(&m, on_plug, NULL);   /* reports receivers already attached first */
/* ... */
msi_monitor_stop(m);
```

The monitor uses libusb's hotplug events (macOS and Linux) and falls back to comparing the device list twice a second where they are missing (Windows). On the test Mac, the unplug and the plug-in were each reported the moment they happened. The callback runs on the monitor's thread. A receiver that has just arrived can take a moment before `msi_open()` succeeds. `tools/msi_monitor.c` prints events with timestamps.

## Automatic gain

```c
msi_set_agc(dev, 1, -30.0);       /* on, aiming for -30 dBFS average */
float rms, peak;
msi_get_level(dev, &rms, &peak);  /* last 250 ms window, dBFS */
int g = msi_get_gain(dev);        /* the gain the AGC chose */
```

While streaming, the library measures the level at the ADC every 250 ms, with the receiver's DC offset removed, and adjusts the total gain:

- peak above −3 dBFS: drop 6 dB at once
- average more than 4 dB above target: drop by half the excess, at most 6 dB per step
- average more than 4 dB below target: raise by half the shortfall, at most 6 dB, and never so far that peaks pass −6 dBFS

The 8 dB dead band stops it chasing normal changes in programme level. Targets from −60 to −6 dBFS are accepted. On the unit tested it settles in about 1.5 s from full gain and about 3 s from zero gain. `msi_set_gain()` and `msi_set_gain_reduction()` switch it off. `msi_get_level()` works whether or not AGC is on, so an application can draw its own input meter.

## DC and mirror-image correction

```c
msi_set_iq_correction(dev, 1);
```

The receiver's I and Q paths are not perfectly matched, so every strong signal leaves a weak mirror on the opposite side of the centre (about 42 dB down on the unit tested), plus a DC spike in the middle. With correction on, the library learns the DC offset and the gain and phase mismatch from the signal itself, and removes them from every sample before your callback sees it. It converges in well under a second and keeps tracking. Measured improvement: mirrors about 14 dB lower, DC about 30 dB lower. It costs four multiply-adds per sample on the USB thread.

## Calibration

The 24 MHz crystal sets both tuning and sample rate, so one ppm figure corrects both. To measure it, record an FM stereo station and let `msi_fm` time the 19 kHz pilot, which every transmitter locks exactly:

```bash
msi_rx -f 104.6e6 -s 2.4e6 -g 60 -n 48e6 -o cal.cs16
msi_fm -o 300e3 cal.cs16 /dev/null      # prints "sample clock error +1.35 ppm"
```

Pass that number to `msi_set_ppm()`. Over 20 s the method repeats to about ±0.3 ppm.

## Streaming, states and recovery

```
IDLE --start--> STREAMING --stall--> RECOVERING --data--> STREAMING
                    |                    |  (max restarts)
                    |                    v
                    |                  FAILED --stop--> IDLE
                    +--unplug--> DISCONNECTED (only msi_close is useful)
```

- **Warm-up.** Delivery starts once the device's sample counter has run contiguously for 32 blocks, which takes a few milliseconds. A stream therefore never begins with a discontinuity. Counted in `stats.startup_blocks`.
- **Stall watchdog.** If no samples arrive for `timeout_ms` (default 1000), the library stops and restarts the stream itself, up to `max_restarts` (default 5) times in a row, then moves to `FAILED`. Configure it with `msi_set_watchdog()`.
- **Events.** `msi_set_event_callback()` reports `MSI_EVENT_STALL`, `RECOVERED`, `FAILED` and `DISCONNECTED`.
- **Unplug.** Detected within one transfer completion, typically under 100 ms. `msi_stop_rx()` and `msi_close()` stay safe afterwards, and `msi_start_rx()` returns `MSI_ERR_NO_DEVICE`.

### Statistics (`msi_get_stats`, reset at each start)

| Field | Meaning |
|---|---|
| `samples` | complex samples delivered |
| `samples_lost`, `gap_events` | missing samples detected from the device's own counter |
| `usb_errors` | failed isochronous packets or transfers |
| `resyncs` | the device restarted its counter mid-stream |
| `stale_blocks` | blocks dropped that were left over from the previous run |
| `startup_blocks` | blocks held back during warm-up |
| `stalls`, `restarts` | watchdog activity |

## Interference

The boards tested leak harmonics of their own 24 MHz reference into the antenna input. These show up as strong carriers at 96, 120, 144, 168, 192, 216, 240 and 480 MHz. `msi_get_reference_spurs()` lists those inside the current passband so an application can notch them.

## Environment variables (diagnostics)

| Variable | Effect |
|---|---|
| `MSI_DEBUG=1` | Log events, restarts and USB errors to stderr. `2` also logs sample-counter gaps. |
| `MSI_RT=0` | Do not request real-time scheduling for the USB thread. |
| `MSI_ISO_PACKETS`, `MSI_NUM_XFERS` | Isochronous queue geometry (default 16 × 128, about 256 ms). |
| `MSI_EXPERIMENTAL_BULK=1` | Allow `MSI_XFER_BULK` (research only, see Platform notes). |
| `MSI_REG8`, `MSI_ALT`, `MSI_EXTRA_REGS`, `MSI_IF_MODE`, `MSI_IF_BW` | Research hooks for protocol work (`MSI_IF_MODE` sets the tuner IF mode bits, see the research log of 2026-12-02). Not for production use. |

## Platform notes

- **macOS.** No driver install is needed. The USB thread asks for the time-constraint (real-time) scheduling class, which kept a 12 MS/s stream intact at a load average of 30–40.
- **Linux.** Run `sudo linux/setup.sh` once. It installs a udev rule (`linux/60-msi2500.rules`) so the logged-in user and the `plugdev` group can open the receiver without root, and blacklists the in-tree `msi2500` and `msi001` V4L2 modules (`linux/msi2500-blacklist.conf`). The library also detaches the kernel module automatically, so the blacklist mainly keeps it from creating a stray `/dev/swradio` device. `sudo linux/setup.sh --remove` undoes it. If the SoapyMiri module (`soapysdr-module-mirisdr`) is installed as well, SoapySDR applications list the receiver twice; pick the `msi2500` entry. Real-time scheduling needs `CAP_SYS_NICE`; without it the library continues at normal priority.
- **Bulk mode is not supported.** The device advertises a bulk alternate setting (3), but none of the units tested ever sent data on it, and on some hosts selecting it makes the receiver drop off the bus and re-enumerate. Since 1.0, `msi_set_transfer(dev, MSI_XFER_BULK)` returns `MSI_ERR_UNSUPPORTED`. Setting `MSI_EXPERIMENTAL_BULK=1` in the environment re-enables it for protocol research.
- **Windows.** Untested. libusb supports Windows, but the receiver first needs the WinUSB driver bound to it, for example with Zadig.
