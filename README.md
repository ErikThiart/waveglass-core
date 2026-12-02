# msi2500-sdr

An independent userspace driver for USB software-defined radio receivers built on the Mirics **MSi2500** USB bridge and **MSi001** tuner (USB ID `1df7:2500`). That covers the original SDRplay RSP1 and the many "MSI.SDR" clones. It uses libusb, so on macOS it needs no kernel extension.

**Status: 0.10.0, a release candidate for a stable 1.0 API.** It is tested on real hardware with zero sample loss at every rate up to 12 MS/s, automatic recovery from stalls and unplugs, and CI on macOS (Apple Silicon and Intel) and Linux.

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

## Build

You need libusb and pkg-config (`brew install libusb pkg-config` on macOS, `apt install libusb-1.0-0-dev pkg-config` on Debian/Ubuntu).

On Linux, run `sudo linux/setup.sh` once so the receiver works without root and the kernel's own driver leaves it alone.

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

## Research

Protocol notes, the lab notebook and sources are in [`docs/research/`](docs/research/). The driver is an independent implementation. Existing open-source drivers were read for hardware facts only, and no code was copied (see [`docs/research/sources.md`](docs/research/sources.md)).

## License

MIT. See [`LICENSE`](LICENSE).

## Author

Erik Thiart, [ErikThiart.com](https://erikthiart.com)
