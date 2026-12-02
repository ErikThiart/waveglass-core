# Waveglass Core

**Waveglass Core** (`libmsi2500`, this repository) is the open-source driver behind [Waveglass](https://erikthiart.com/waveglass/). It is an independent userspace driver for USB software-defined radio receivers built on the Mirics **MSi2500** USB bridge and **MSi001** tuner (USB ID `1df7:2500`). That covers the original SDRplay RSP1 and the many "MSI.SDR" clones. It uses libusb, so on macOS it needs no kernel extension.

**Status: 1.0.0, stable.** The API follows semantic versioning. Tested on real hardware on macOS and Linux with zero sample loss at every rate up to 12 MS/s, live FM stereo with RDS, and unplug and replug mid-stream. CI builds and tests on macOS (Apple Silicon and Intel) and Linux (x86_64 and arm64).

## Supported hardware

Anything that shows up as USB `1df7:2500`: the original SDRplay RSP1 and the "MSI.SDR" receivers sold under many names. Run `msi_info` with the receiver plugged in to check. Later SDRplay models (RSP1A, RSP2, RSPdx and newer) have different USB IDs and are not supported.

## Features

- Device discovery, open and close
- ADC sample rates from 1.3 to 12.096 MS/s, in 14-, 12-, 10+2- and 8-bit wire formats (picked automatically from the rate)
- MSi001 tuning from about 100 kHz to 2 GHz, with fine trim below 1 Hz
- IF filter bandwidth from 200 kHz to 8 MHz
- Gain from 0 to 102 dB (LNA, mixer and baseband gain reduction)
- Isochronous streaming with sample-gap detection, delivered as interleaved int16 I/Q
- Crystal (ppm) calibration of tuning and sample rate, measured from any FM stereo station
- Several receivers at once, addressed by USB port path
- Stall watchdog with automatic restart, unplug detection, and USB reset recovery
- Instant plug and unplug notification (`msi_monitor_start`)
- Fast retuning for scanners: samples are held back until the tuner has settled, measured from the device's sample counter
- All eight analogue IF filters (200 kHz to 8 MHz), measured, and tuner standby whenever the receiver is not streaming
- Thread-safe API, shared and static libraries, pkg-config, and universal macOS binaries
- Signal processing for applications (`msi2500_dsp.h`): spectrum, demodulators for wide FM, narrow FM, AM, USB and LSB with squelch, signal detection, RDS, and Mode S / ADS-B. Uses Accelerate on Apple and NEON on ARM; wide FM at 12 MS/s takes about 4% of one core

## Install

**macOS (Homebrew).** No kernel extension or driver install is needed.

```bash
brew install ErikThiart/sdr/msi2500-sdr
```

**Debian and Ubuntu.** Download the `.deb` files for your architecture from the [releases page](https://github.com/ErikThiart/waveglass-core/releases), then:

```bash
sudo apt install ./msi2500-sdr_*.deb ./soapysdr-module-msi2500_*.deb
```

The package includes a udev rule, so the receiver works without root, and keeps the kernel's own `msi2500` driver off it. Unplug and replug the receiver once after installing. To build the packages yourself, run `packaging/debian/build-deb.sh`.

**From source.** You need libusb and pkg-config (`brew install libusb pkg-config` on macOS, `apt install libusb-1.0-0-dev pkg-config` on Debian/Ubuntu). On Linux, also run `sudo linux/setup.sh` once for the udev rule and the kernel-driver blacklist.

```bash
make              # libraries and tools in build/
make test         # unit and API tests (no hardware needed)
make hwtest       # hardware integration tests (receiver attached)
sudo make install # headers, libraries, pkg-config file and tools under /usr/local
```

The full API guide is in [`docs/API.md`](docs/API.md), and the signal-processing guide is in [`docs/DSP.md`](docs/DSP.md).

Swift apps can depend on the repository directly with Swift Package Manager (product `MSI2500`, which needs libusb from Homebrew).

## Tools

| Tool | Purpose |
|---|---|
| `build/msi_info` | Dump the device's USB descriptors (read-only) |
| `build/msi_rx` | Capture I/Q to a file (raw complex int16) and report stream health |
| `build/msi_psd` | Averaged spectrum of a capture: peaks, an ASCII plot and CSV |
| `build/msi_fm` | Demodulate wideband FM from a 2.4 MS/s capture to WAV; also measures crystal error from the stereo pilot |
| `build/msi_glitch` | Check a capture for unpacking or sample-drop artifacts |
| `build/msi_monitor` | Print plug and unplug events as they happen |
| `build/msi_settle`, `build/msi_filters` | Measure retune settling and the IF filter shapes (research) |

Example: record and listen to an FM station at 104.9 MHz.

```bash
./build/msi_rx -f 104.6e6 -s 2.4e6 -g 60 -n 24e6 -o fm.cs16
./build/msi_fm -o 300e3 fm.cs16 fm.wav
```

## Library

```c
#include "msi2500.h"

static void on_iq(const int16_t *iq, size_t n, void *ctx) { /* n complex samples */ }

msi_dev *dev;
msi_open(&dev, 0);
msi_set_sample_rate(dev, 2048000);
msi_set_frequency(dev, 100000000);
msi_set_gain(dev, 50);
msi_start_rx(dev, on_iq, NULL);
/* ... */
msi_stop_rx(dev);
msi_close(dev);
```

## Waveglass Station: an always-on radio logger

`station/` is a ready-made application for Linux and the Raspberry Pi: leave a computer running with a receiver plugged in (this driver's MSi2500, or an RTL-SDR dongle), and it scans the bands around the clock, logs every transmission, records and transcribes the channels you star, sends alerts to your phone, learns when channels are busy, tells transmitters apart, reads FM station names and follows aircraft, all shown on a web dashboard you can open from your phone. One line installs it:

```bash
curl -fsSL https://erikthiart.com/waveglass/station/get.sh | sh
```

See [`station/README.md`](station/README.md), including what has and hasn't been tried on real hardware.

## Use it from SDR++, GQRX, CubicSDR or GNU Radio

The `soapy/` folder builds a [SoapySDR](https://github.com/pothosware/SoapySDR) module, so any SoapySDR application can use the receiver through this driver. The driver is compiled into the module, so nothing else needs installing.

```bash
cmake -S soapy -B build-soapy
cmake --build build-soapy
sudo cmake --install build-soapy
SoapySDRUtil --find="driver=msi2500"
```

Without CMake, `make soapy` builds the same module into `build/soapy/`. Point SoapySDR at it, or copy it into the folder `SoapySDRUtil --info` lists as its module path:

```bash
make soapy
SOAPY_SDR_PLUGIN_PATH=$PWD/build/soapy SoapySDRUtil --probe="driver=msi2500"
```

In the application, pick the device labelled "MSi2500 SDR". Automatic gain is the gain mode, and "DC offset correction" turns on the driver's DC and mirror-image correction. Avoid sample rates that are multiples of 2.048 MS/s, which carry a built-in tone pair; the module doesn't offer them in its list.

## Known limits

- One unit has been tested in depth. Clones vary, so spurs, crystal error and filter shapes may differ on yours. Reports are welcome.
- HF (below 50 MHz) and L-band (above 960 MHz) tune and lock, but have not yet been checked on real off-air signals.
- The MSi001 cannot tune 250–420 MHz; the driver returns `MSI_ERR_UNSUPPORTED` there.
- There is no bias-T and no external clock input on this hardware.
- Bulk USB transfers are not supported (they never delivered data); isochronous transfers are used.
- Windows is untested. libusb supports it, but the receiver needs the WinUSB driver bound to it first, for example with Zadig.

## Research

Protocol notes, the lab notebook and sources are in [`docs/research/`](docs/research/). The driver is an independent implementation. Existing open-source drivers were read for hardware facts only, and no code was copied (see [`docs/research/sources.md`](docs/research/sources.md)).

## License

MIT. See [`LICENSE`](LICENSE).

## Author

Erik Thiart, [ErikThiart.com](https://erikthiart.com)
