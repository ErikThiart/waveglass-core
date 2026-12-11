# Changelog

This project uses [semantic versioning](https://semver.org). The public API is the contents of `include/msi2500.h` and `include/msi2500_dsp.h`.

## 1.0.4 (2026-12-11)

### Fixed
- `msi_rx` without `-D` lost several times more samples in 1.0.3 than in 1.0.2. The receive callback took a lock and woke the writer thread on every USB transfer, and without `-D` the writer is nearly always asleep, so every transfer paid for a wake-up. The callback and the writer now share the buffer without a lock (one writes, the other reads), and the writer checks for new samples every 5 ms instead of being woken. Reported with measurements by Marcinio Stabile (PP5RCA) in [#2](https://github.com/ErikThiart/waveglass-core/issues/2).

## 1.0.3 (2026-12-08)

### Fixed
- `msi_rx` no longer filters or writes on the library's USB thread. With `-D`, the filter ran inside the receive callback and delayed the USB transfers, so two receivers at 2 MS/s with `-D 4` lost more than ten times as many samples as without it. The callback now only copies samples into a one-second buffer, and a separate thread filters and writes them. Writing to a slow pipe no longer holds up the USB thread either. If the output falls a whole second behind, `msi_rx` drops samples and reports how many. Reported with measurements by Marcinio Stabile (PP5RCA) in [#2](https://github.com/ErikThiart/waveglass-core/issues/2).

## 1.0.2 (2026-12-07)

### Added
- `msi_rx -D <factor>` low-pass filters and decimates by a whole number before writing, for output rates below the receiver's 1.3 MS/s minimum. Suggested in [#2](https://github.com/ErikThiart/waveglass-core/issues/2).
- README: how to tell several receivers apart when they all report serial 0 (`msi_rx -l`, then `-P <path>`).

## 1.0.1 (2026-12-03)

### Changed
- The driver is now published as **Waveglass Core**, the open-source part of Waveglass. The library (`libmsi2500`), headers, C API, pkg-config name and SoapySDR driver key (`driver=msi2500`) are unchanged, so nothing that builds against 1.0 needs to change.
- Waveglass Station moved to its own repository, [waveglass-station](https://github.com/ErikThiart/waveglass-station), with its history. It builds against this library checked out next to it.

### Fixed
- Narrow FM audio now passes through a 300 Hz high-pass (4th-order Butterworth). Before, a transmitter off frequency left a constant level in the audio (a handheld 2 kHz off gave −0.29 of full scale), and CTCSS sub-tones came through. Found with a test transmitter; see `docs/research/log.md`.

### Added, in Waveglass Station (now in its own repository)
- Waveglass Station's dashboard now follows the Waveglass app and website: a sidebar with live subtitles, a status bar, and settings laid out as grouped rows that save as you change them. The location section explains grid squares in plain words, shows what each pair of characters means and how big an area it is, and draws the square. Because browsers only share a location with secure pages, a station opened over the local network hands off to `erikthiart.com/waveglass/locate/`, which works out the square on the phone or computer and sends only the square back; a position pasted from a maps app also works.
- Waveglass Station (`station/`), an always-on logger with a web dashboard, built on the library: scanning, an activity log, busy hours, transmitter fingerprints, FM names and aircraft; recordings of starred channels with whisper.cpp transcripts and search; phone alerts (ntfy, Telegram); a weekly Waveglass Atlas summary; RTL-SDR dongles through librtlsdr; a built-in simulated receiver; light scanning for the Raspberry Pi; a first-run setup page; and a one-line installer (`station/get.sh`). CI builds it on x86_64 and arm64 and runs it against the simulator (`station/tests/smoke.sh`).
- Station recordings: a squelch that ends calls on hiss, labels for digital voice and data channels (steady level) instead of recording them, the Silero voice detector and a radio-vocabulary prompt for whisper.cpp, a voice-band filter and level control before transcribing, and recordings with no speech deleted. Measurements in `docs/research/log.md`.
- Station: Waveglass Atlas sharing on by default, explained in the first-run setup with an off switch; the grid square is sent to 6 characters (about 5 km), or 8 (under 1 km) if the station opts in; uploads retry with a growing wait; a station that ran the simulator never uploads. Recordings pause when the disk is nearly full. The dashboard follows the Waveglass site's design.
- Station off the grid: weekly Atlas summaries go into an outbox and are sent oldest first when there is internet, retried every 5 minutes to 6 hours and at once when a network comes up; summaries say whether the clock was set from the internet; the history is saved every 5 minutes in light scanning, to spare SD cards.

## 1.0.0 (2026-12-02)

The first stable release. From here the API in `msi2500.h` and `msi2500_dsp.h` follows semantic versioning: no breaking changes before 2.0.

Tested on macOS (Apple Silicon) and Linux (x86_64 laptop) with the same receiver: zero sample loss at every rate up to 12 MS/s, live FM stereo with RDS, unplug and replug mid-stream, and the SoapySDR module at full speed. CI builds and tests on macOS Apple Silicon, macOS Intel, Linux x86_64 and Linux arm64.

### Added
- Linux setup: `linux/setup.sh` installs a udev rule for access without root and blacklists the kernel's own `msi2500`/`msi001` drivers (`--remove` undoes it).
- Packaging: a Homebrew formula (`packaging/homebrew/`) and a Debian package script (`packaging/debian/`).
- The SoapySDR module reports its version to `SoapySDRUtil --info`.
- Settle hold for fast retuning: `msi_set_settle_hold`, `msi_get_retune_stats`. When it is on, no sample from before a retune or from the tuner settling reaches the callback after `msi_set_frequency` returns. Settle times were measured on hardware (0.1–0.75 ms). The held window is 2.5 ms within a band and 3 ms across bands, measured from the end of the call.
- Plug and unplug monitor: `msi_monitor_start`, `msi_monitor_stop`, using libusb hotplug events with a polling fallback.
- `msi_list_bandwidths`, and measured shapes of all eight IF filters (`docs/API.md`).
- Tools: `msi_settle` (retune behaviour), `msi_filters` (filter shapes), `msi_monitor` (plug events).
- Signal-processing library, `include/msi2500_dsp.h` (guide: `docs/DSP.md`), built into libmsi2500:
  - `msid_spectrum`: smoothed or averaged power spectrum, DC removal, and an envelope-variation measure for telling modulations apart;
  - `msid_demod`: channel tuning, filtering and demodulation to 48 kHz audio for WFM, NFM, AM, USB and LSB, with squelch, channel power and the FM multiplex;
  - `msid_detect`: signal detection with a local noise floor, clutter guard, −10 dB extent, sub-bin centre and channel SNR;
  - `msid_rds`: RDS station name, radio text, PI and programme type;
  - `msid_modes_*`: Mode S / ADS-B reply finder with CRC and single-bit repair.

  Accelerate is used on Apple platforms and NEON on ARM. Tested in `tests/test_dsp.c`, and `make bench` reports throughput. Linking on macOS now needs `-framework Accelerate`.
- NEON paths for the IQ statistics and correction (4× and 2.3× faster on Apple Silicon).
- `msi_frequency_supported`.
- Automatic gain: `msi_set_agc`, `msi_get_agc`. The library measures the ADC level every 250 ms (DC offset removed) and steers the total gain to a target average without clipping.
- DC and IQ-imbalance correction: `msi_set_iq_correction`. Learned blindly from the signal; mirror images measured 14 dB lower on hardware, DC offset about 30 dB lower.
- `msi_rx -I` (IQ correction) and `-A` (automatic gain).
- Research hooks `MSI_IF_MODE` and `MSI_IF_BW`. Low-IF modes were tested and do not help on this hardware (research log 2026-12-02).
- `msi_get_level` reports the average and peak input level in dBFS, with or without AGC.

### Changed
- The tuner is put in standby whenever a handle is not streaming: after open and after `msi_stop_rx`, as well as at close.
- A retune within a band writes only the synthesizer registers, 5 control transfers instead of 9, and takes 0.73 ms instead of 1.12 ms.
- The SoapySDR module takes its bandwidth list from `msi_list_bandwidths`.
- Gain mapping uses each band's measured LNA step (24 dB up to band 3, 7 dB in bands 4/5, 5 dB in L-band) instead of 24 dB everywhere. At 600 MHz the old mapping made the signal drop 11 dB when the gain went up from 18 to 24. `msi_get_gain` reports the true total, and the gain is re-split on band changes.
- `msi_set_frequency` returns `MSI_ERR_UNSUPPORTED` for 250–420 MHz, which the MSi001 cannot tune (VCO range against LO dividers, measured). Earlier versions accepted it and delivered noise.
- `msi_get_reference_spurs` also lists the digital tone pair at ±9/32 × rate for sample rates that are multiples of 2.048 MS/s.
- `msi_rx` defaults to 2.4 MS/s (2.048 MS/s carries that tone pair at −49 dBFS).
- Bulk transfer mode is refused: `msi_set_transfer(dev, MSI_XFER_BULK)` returns `MSI_ERR_UNSUPPORTED`. It never delivered data on any unit tested, and on some hosts selecting it makes the receiver drop off the bus. The enum value stays for source compatibility, and `MSI_EXPERIMENTAL_BULK=1` re-enables it for research. `msi_rx -B` is no longer documented.
- Linux: the hardware tests build there (memory use is read from `/proc`).

### Known limits
- One physical unit has been tested in depth. Clones of this design vary, so other units may differ in spurs, crystal error and filter shapes.
- HF (the AM path below 50 MHz) and L-band (above 960 MHz) tune and lock, checked with the receiver's own 24 MHz markers, but have not yet been checked on real off-air signals: HF needs an outdoor antenna, and no ADS-B was received indoors. The gain steps in those two paths are approximate.
- 250–420 MHz cannot be tuned by the MSi001 (`MSI_ERR_UNSUPPORTED`).
- This board has no bias-T and no external clock input, so the driver offers neither.
- Windows is untested. libusb supports it, but the receiver needs a WinUSB driver bound with a tool such as Zadig.
- On macOS, the host controller can drop about 0.3–2 isochronous transfers (2 ms each) per minute under heavy load. Every drop is detected and counted in the stats.

## 0.9.0 (2026-12-01)

The first versioned release, and a release candidate for a stable 1.0 API.

### Added
- Pure core (`src/core.c`) holding the synthesizer maths, band plan, gain mapping and all four sample unpackers. It is unit tested with 6,800+ checks under AddressSanitizer and UBSan.
- `msi_list_devices`, `msi_open_path` and `msi_get_device_info`, so several receivers can be told apart by their USB topology path.
- `msi_set_ppm` corrects both tuning and sample rate for crystal error. `msi_get_actual_frequency` and `msi_get_actual_sample_rate` report what the hardware really produces.
- State machine (`msi_get_state`), event callback and stall watchdog with automatic stream restart (`msi_set_watchdog`).
- Unplug detection: `MSI_STATE_DISCONNECTED`, `MSI_EVENT_DISCONNECTED` and `MSI_ERR_NO_DEVICE`.
- USB reset recovery when the control endpoint is wedged at open.
- `msi_get_reference_spurs` lists the receiver's own 24 MHz harmonics inside the passband.
- `msi_version`, version macros, symbol visibility, shared and static libraries, pkg-config file, `make install` and `make dist`, and universal (arm64 + x86_64) macOS builds.
- CI on macOS Apple Silicon, macOS Intel, Linux x86_64 and Linux arm64, plus a universal macOS package on tags.
- Hardware integration suite (`make hwtest`), including soak and unplug modes.
- Error codes `MSI_ERR_NO_DEVICE`, `MSI_ERR_ACCESS` and `MSI_ERR_UNSUPPORTED`.

### Changed
- Statistics are now per run, reset by `msi_start_rx`, with new `stale_blocks`, `startup_blocks`, `stalls` and `restarts` fields.
- Delivery waits until the device's sample counter runs contiguously, so streams never start with a discontinuity.
- The USB thread requests real-time scheduling, and isochronous transfers are now 2 ms (128 queued). Together these cut drops under heavy host load about fourfold.
- The chip is configured while the interface is idle, before the streaming alternate setting is selected.
- `msi_stop_rx` can be called in any state and returns `MSI_OK` when not streaming.
- `msi_get_frequency` returns the requested frequency. The synthesized value moved to `msi_get_actual_frequency`.

### Verified
- 60-minute soak at 8 MS/s: 28.8 billion samples, 0.0079 % loss (isolated 2 ms host-side drops), no stalls, flat memory.
- Unplug during streaming: detected, clean shutdown, `MSI_ERR_NO_DEVICE` on restart, normal re-enumeration.

### Known issues
- Bulk transfer mode delivers no data on the units tested. Isochronous transfers (the default) are unaffected.
- On macOS, about 0.3–2 isochronous transfers per minute (2 ms each) can be dropped by the host controller under load. Each drop is detected and reported in the stats. Forcing 8-bit format below 9.2 MS/s makes this much worse.

## 0.1.0 (2026-12-01)
- First working driver: tuning, gain, all sample formats, isochronous streaming, and capture and analysis tools.
