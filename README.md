# Waveglass Core

A driver for the cheap USB radio receivers built on the Mirics MSi2500 chip: the original SDRplay RSP1 and the many "MSI.SDR" clones (USB ID `1df7:2500`). It runs in userspace on top of libusb, so macOS needs no kernel extension, and it ships with a signal-processing library, command-line tools and a SoapySDR module.

Version 1.0.1. MIT licence. It is part of [Waveglass](https://erikthiart.com/waveglass/).

Waveglass is four pieces, and two of them are open source:

- **Waveglass Core**, the driver and signal-processing library: everything below.
- **[Waveglass Station](https://github.com/ErikThiart/waveglass-station)**, the always-on logger for Linux and the Raspberry Pi, in its own repository. Its page on the website is [erikthiart.com/waveglass/station](https://erikthiart.com/waveglass/station/).
- **[Waveglass for Mac](https://erikthiart.com/waveglass/)**, the desktop app, built on this driver. It isn't open source; download it from the website.
- **[Waveglass Atlas](https://erikthiart.com/waveglass/atlas/)**, a community map of how busy the radio bands are, fed by the app and by Station, with an open dataset.

The research behind the driver is written up as a paper, published on Zenodo as [doi:10.5281/zenodo.24787758](https://doi.org/10.5281/zenodo.24787758) (source in [`docs/paper/`](docs/paper/)) and drawn from the lab notebook in [`docs/research/log.md`](docs/research/log.md). If you use the driver or its measurements in your own work, please cite the paper; [CITATION.cff](CITATION.cff) has the details.

## Quick start

```bash
# macOS
brew install ErikThiart/sdr/msi2500-sdr

# Debian, Ubuntu, Raspberry Pi OS: download the .deb files for your machine
# from https://github.com/ErikThiart/waveglass-core/releases, then
sudo apt install ./msi2500-sdr_*.deb ./soapysdr-module-msi2500_*.deb
```

Plug the receiver in (on Linux, unplug and replug it once after installing) and check that it's found:

```bash
msi_info
```

Then record 10 seconds of an FM station and turn it into a WAV file. This one is at 104.9 MHz; the receiver is tuned 300 kHz below it to keep the station clear of the centre spike:

```bash
msi_rx -f 104.6e6 -s 2.4e6 -g 60 -n 24e6 -o fm.cs16
msi_fm -o 300e3 fm.cs16 fm.wav
```

To use the receiver in SDR++, GQRX, CubicSDR or GNU Radio, see [SoapySDR](#use-it-from-sdr-gqrx-cubicsdr-or-gnu-radio) below.

## Which receivers work

Anything that shows up as USB `1df7:2500`. `msi_info` tells you. The later SDRplay models (RSP1A, RSP2, RSPdx and newer) have different chips and USB IDs and are not supported.

All the testing so far was done on one unbranded clone, on macOS (Apple Silicon) and Linux (x86_64). CI also builds and tests on macOS Intel and Linux arm64.

## What the driver does

- Tunes from about 100 kHz to 2 GHz, except 250–420 MHz, which the MSi001 tuner can't reach.
- Sample rates from 1.3 to 12.096 MS/s, delivered as interleaved int16 I/Q. The USB wire format (14, 12, 10+2 or 8 bit) is picked from the rate.
- No lost samples at any rate up to 12 MS/s in testing, and it tells you when one is lost.
- Gain from 0 to 102 dB, or automatic. All eight IF filters (200 kHz to 8 MHz), with their measured shapes in the API guide.
- Crystal calibration in ppm, measured from any FM stereo station.
- Survives the receiver being unplugged and plugged back in mid-stream, restarts a stalled stream, and reports plug events as they happen.
- Fast retuning for scanners: it holds back samples until the tuner has settled, timed from the device's own sample counter.
- Several receivers at once, addressed by USB port.
- Thread-safe C API, shared and static libraries, pkg-config, and universal macOS binaries.

The signal-processing library (`msi2500_dsp.h`) adds spectra, demodulators (wide FM with stereo, narrow FM, AM, USB, LSB, all with squelch), signal detection, RDS and Mode S / ADS-B. Wide FM at 12 MS/s uses about 4% of one core.

## Install from source

You need libusb and pkg-config: `brew install libusb pkg-config` on macOS, or `sudo apt install build-essential libusb-1.0-0-dev pkg-config` on Debian and Ubuntu. On Linux, also run `sudo linux/setup.sh` once. It adds a udev rule so you don't need root, and stops the kernel's own `msi2500` driver from taking the receiver (`--remove` undoes it).

```bash
make              # libraries and tools in build/
make test         # unit and API tests, no receiver needed
make hwtest       # tests against a plugged-in receiver
sudo make install # headers, libraries, pkg-config file and tools under /usr/local
```

To build the Debian packages yourself, run `packaging/debian/build-deb.sh`.

## Use it from your own code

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

Link with `pkg-config --cflags --libs libmsi2500`. The full reference is [`docs/API.md`](docs/API.md), and the signal-processing guide is [`docs/DSP.md`](docs/DSP.md). Swift apps can add this repository as a Swift Package Manager dependency (product `MSI2500`; it needs libusb from Homebrew).

The API follows semantic versioning: nothing in `msi2500.h` or `msi2500_dsp.h` breaks before 2.0.

## Command-line tools

| Tool | What it does |
|---|---|
| `msi_info` | Shows the receiver's USB details. Read-only. |
| `msi_rx` | Records I/Q to a file (raw complex int16) and reports stream health. |
| `msi_psd` | Averaged spectrum of a recording: peaks, a text plot and CSV. |
| `msi_fm` | Demodulates wide FM from a 2.4 MS/s recording to WAV, and measures the crystal error from the stereo pilot. |
| `msi_glitch` | Checks a recording for unpacking errors and dropped samples. |
| `msi_monitor` | Prints plug and unplug events as they happen. |
| `msi_settle`, `msi_filters` | Measure retune settling and the IF filter shapes. Used for the research. |

Built from source, they are in `build/`.

## Use it from SDR++, GQRX, CubicSDR or GNU Radio

The `soapy/` folder builds a [SoapySDR](https://github.com/pothosware/SoapySDR) module, which any SoapySDR application can use. The driver is built into the module, so nothing else needs installing. The `.deb` above already includes it.

```bash
cmake -S soapy -B build-soapy
cmake --build build-soapy
sudo cmake --install build-soapy
SoapySDRUtil --find="driver=msi2500"
```

Without CMake, `make soapy` builds the same module into `build/soapy/`. Point SoapySDR at it, or copy it into the module folder that `SoapySDRUtil --info` lists:

```bash
make soapy
SOAPY_SDR_PLUGIN_PATH=$PWD/build/soapy SoapySDRUtil --probe="driver=msi2500"
```

In the application, choose "MSi2500 SDR". The gain mode is automatic gain, and "DC offset correction" turns on the driver's DC and mirror-image correction. Sample rates that are multiples of 2.048 MS/s carry a built-in pair of tones, so the module leaves them out of its list.

## Waveglass Station

[Waveglass Station](https://github.com/ErikThiart/waveglass-station) is an always-on radio logger for Linux and the Raspberry Pi, built on this library. Leave a computer running with a receiver plugged in, either this driver's MSi2500 or an RTL-SDR dongle. It scans the bands around the clock, logs each transmission, records and transcribes the channels you choose, and shows it all on a web page you can open on your phone. Its README says what has and hasn't been tried on real hardware. To install it on a Raspberry Pi or Linux machine, follow [the Station page](https://erikthiart.com/waveglass/station/); it's one line.

## Known limits

- Only one receiver has been tested in depth. Clones vary, so yours may have different spurs, crystal error and filter shapes. Reports are welcome.
- HF (below 50 MHz) and L-band (above 960 MHz) tune and lock, but haven't been checked against real off-air signals yet.
- No tuning from 250 to 420 MHz. The driver returns `MSI_ERR_UNSUPPORTED` there instead of handing you noise.
- The hardware has no bias-T and no external clock input.
- Isochronous USB only. Bulk transfers never delivered data on this chip.
- Windows is untested. libusb works there, but the receiver first needs the WinUSB driver bound to it, for example with Zadig.

## How it was made

The driver was written from published facts about the hardware. Other open-source drivers were read for those facts only, and no code was copied. [`docs/research/sources.md`](docs/research/sources.md) lists what was used. The lab notebook ([`docs/research/log.md`](docs/research/log.md)) has every measurement behind the numbers above, and [`docs/paper/`](docs/paper/) has the write-up.

## Contributing and security

Bug reports and measurements from other receivers are very welcome as GitHub issues. Please include `msi_info` output. Report security problems privately, as described in [SECURITY.md](SECURITY.md).

## Licence

MIT, copyright 2026 Erik Thiart. See [LICENSE](LICENSE).

Made by [Erik Thiart](https://erikthiart.com).
