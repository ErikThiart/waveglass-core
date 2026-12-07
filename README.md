# Waveglass Core

[![CI](https://github.com/ErikThiart/waveglass-core/actions/workflows/ci.yml/badge.svg)](https://github.com/ErikThiart/waveglass-core/actions/workflows/ci.yml)
[![DOI](https://zenodo.org/badge/DOI/10.5281/zenodo.24787758.svg)](https://doi.org/10.5281/zenodo.24787758)

Waveglass Core is a userspace driver for USB radio receivers built on the Mirics MSi2500 and MSi001 chips: the SDRplay RSP1 and the many "MSI.SDR" clones. It runs on macOS and Linux through libusb, with no kernel extension, and includes a signal-processing library, command-line tools and a SoapySDR module.

[API reference](docs/API.md) · [DSP guide](docs/DSP.md) · [Paper](https://doi.org/10.5281/zenodo.24787758) · [Research log](docs/research/log.md) · [Changelog](CHANGELOG.md)

## Install

macOS, with [Homebrew](https://brew.sh):

```bash
brew install ErikThiart/sdr/msi2500-sdr
```

`brew upgrade` brings it up to date when there is a new release.

Debian, Ubuntu and Raspberry Pi OS (64-bit), from the Waveglass apt repository, so that `apt upgrade` keeps it up to date:

```bash
curl -fsSL https://erikthiart.github.io/waveglass-core/apt/waveglass.gpg | sudo tee /usr/share/keyrings/waveglass.gpg >/dev/null
echo "deb [signed-by=/usr/share/keyrings/waveglass.gpg] https://erikthiart.github.io/waveglass-core/apt stable main" | sudo tee /etc/apt/sources.list.d/waveglass.list
sudo apt update
sudo apt install msi2500-sdr soapysdr-module-msi2500
```

The packages are also attached to every [release](https://github.com/ErikThiart/waveglass-core/releases/latest), for `sudo apt install ./msi2500-sdr_*.deb ./soapysdr-module-msi2500_*.deb`.

On Linux, unplug the receiver and plug it back in once after installing.

### Building from source

You need a C compiler, libusb and pkg-config:

```bash
brew install libusb pkg-config                                  # macOS
sudo apt install build-essential libusb-1.0-0-dev pkg-config    # Debian, Ubuntu
```

```bash
make                # libraries and tools, in build/
make test           # unit and API tests, no receiver needed
make hwtest         # tests against a plugged-in receiver
sudo make install   # into /usr/local
```

On Linux, run `sudo linux/setup.sh` once. It installs a udev rule so the receiver works without root, and keeps the kernel's own `msi2500` driver from claiming it. `--remove` undoes both. To build the Debian packages, run `packaging/debian/build-deb.sh`.

## Quick start

Check that the receiver is found:

```bash
msi_info
```

Record 10 seconds around an FM station and turn it into a WAV file. Tune 300 kHz below the station to keep it clear of the DC spike in the middle of the band, then tell the demodulator where it is:

```bash
msi_rx -f 104.6e6 -s 2.4e6 -g 60 -n 24e6 -o fm.cs16
msi_fm -o 300e3 fm.cs16 fm.wav
```

Replace 104.6e6 with 300 kHz below a station you can receive.

The receiver can't sample slower than 1.3 MS/s. For a narrower output, sample at a multiple of the rate you want and let `msi_rx` filter and decimate: `-s 2e6 -D 4` writes 500 kS/s.

### More than one receiver

Many clones report serial number 0, so the serial can't tell them apart, and the device index (`-d`) follows the order USB enumerates them, which is not always the order they were plugged in. Pick a receiver by its USB path instead. `msi_rx -l` lists the paths:

```
2 device(s)
  [0] path 1-2          bus 1 address 5  1df7:2500
  [1] path 1-1          bus 1 address 4  1df7:2500
```

A path names the bus and port chain, so it stays the same across reboots as long as each receiver stays in the same port. Use it with `-P`, for example `msi_rx -P 1-1 ...`. In code, the same path goes to `msi_open_path()`.

## Hardware

Any receiver that shows up as USB `1df7:2500` should work; `msi_info` says whether yours does. The later SDRplay models (RSP1A, RSP2, RSPdx and newer) use different chips and are not supported.

| | |
|---|---|
| Frequency | About 100 kHz to 2 GHz, with a gap from 250 to 420 MHz the MSi001 tuner can't reach |
| Sample rate | 1.3 to 12.096 MS/s, delivered as interleaved int16 I/Q; no lost samples up to 12 MS/s in testing |
| Gain | 0 to 102 dB, or automatic |
| IF filters | All eight, 200 kHz to 8 MHz, with measured shapes in the [API reference](docs/API.md) |
| Tested on | One unbranded clone, on macOS (Apple Silicon), Linux x86_64 and a Raspberry Pi 4 |
| Built and tested in CI | macOS Apple Silicon and Intel, Linux x86_64 and arm64 |

The driver also corrects the crystal error (measured from any FM stereo station), survives the receiver being unplugged mid-stream, holds back samples after a retune until the tuner has settled, and opens several receivers at once by USB port.

Known limits:

- Clones vary. Spurs, crystal error and filter shapes on yours may differ from the unit measured here. Reports are welcome.
- Below 50 MHz and above 960 MHz the tuner locks, but reception there hasn't been checked against real signals.
- Tuning between 250 and 420 MHz returns `MSI_ERR_UNSUPPORTED` rather than noise.
- No bias-T and no external clock input on this hardware.
- Isochronous USB only. Bulk transfers never delivered data on this chip.
- Windows is untested. libusb works there, but the receiver needs the WinUSB driver bound to it first (for example with Zadig).

## Using it

### From C

```c
#include <msi2500.h>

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

Compile with `pkg-config --cflags --libs libmsi2500`. The API is thread-safe and follows semantic versioning: nothing in `msi2500.h` or `msi2500_dsp.h` will break before 2.0.

`msi2500_dsp.h` adds spectra, demodulators (wide FM with stereo, narrow FM, AM, USB and LSB, with squelch), signal detection, RDS and Mode S / ADS-B decoding. See the [DSP guide](docs/DSP.md).

### From Swift

Add this repository as a Swift Package Manager dependency and use the `MSI2500` product. It needs libusb from Homebrew.

### From SDR++, GQRX, CubicSDR or GNU Radio

The SoapySDR module is included in the `.deb` packages. To build it yourself:

```bash
cmake -S soapy -B build-soapy
cmake --build build-soapy
sudo cmake --install build-soapy
SoapySDRUtil --find="driver=msi2500"
```

The driver is compiled into the module, so nothing else needs installing. In the application, pick "MSi2500 SDR". Its automatic gain mode is the driver's AGC, and "DC offset correction" turns on the driver's DC and image correction. Sample rates that are multiples of 2.048 MS/s carry a pair of internal tones, so the module leaves them out of its list.

Without CMake, `make soapy` builds the same module into `build/soapy/`; point `SOAPY_SDR_PLUGIN_PATH` at that folder.

### Command-line tools

| Tool | |
|---|---|
| `msi_info` | Show the receiver's USB details (read-only) |
| `msi_rx` | Record I/Q to a file (complex int16) and report stream health |
| `msi_psd` | Averaged spectrum of a recording: peaks, a text plot and CSV |
| `msi_fm` | Demodulate wide FM from a 2.4 MS/s recording to WAV, and measure the crystal error from the stereo pilot |
| `msi_glitch` | Check a recording for unpacking errors and dropped samples |
| `msi_monitor` | Print plug and unplug events |
| `msi_settle`, `msi_filters` | Measure retune settling and IF filter shapes |

`msi_glitch`, `msi_settle` and `msi_filters` are research tools: they are built in `build/` but not installed.


## How it was made

The driver was written from published facts about the hardware. Other open-source drivers were read for those facts only, and no code was copied; [docs/research/sources.md](docs/research/sources.md) lists what was used. Every measurement behind the numbers above is in the [research log](docs/research/log.md), and the write-up is in [docs/paper/](docs/paper/).

## Citing

If you use the driver or its measurements, please cite the paper. [CITATION.cff](CITATION.cff) has the details, and GitHub's "Cite this repository" button formats them.

> Thiart, E. (2026). *Waveglass Core: an open, clean-room driver and signal-processing stack for the Mirics MSi2500/MSi001 USB receiver, with measurements of a low-cost unit.* Zenodo. https://doi.org/10.5281/zenodo.24787758

## Related projects

Waveglass Core is the open-source base of [Waveglass](https://erikthiart.com/waveglass/).

- [Waveglass Station](https://github.com/ErikThiart/waveglass-station) is an always-on radio logger for Linux and the Raspberry Pi, built on this library.
- [Waveglass for Mac](https://erikthiart.com/waveglass/) is a desktop app for listening and scanning, built on this driver.
- [Waveglass Atlas](https://erikthiart.com/waveglass/atlas/) is a public map of band activity, fed by the app and by Station.

## Contributing

Bug reports and measurements from other receivers are welcome as [issues](https://github.com/ErikThiart/waveglass-core/issues). Please include the output of `msi_info`. Report security problems privately, as described in [SECURITY.md](SECURITY.md).

## Licence

MIT. Copyright 2026 Erik Thiart. See [LICENSE](LICENSE).
