# msi2500-sdr

An independent userspace driver for USB software-defined radio receivers built on the Mirics **MSi2500** USB bridge and **MSi001** tuner (USB ID `1df7:2500`). That covers the original SDRplay RSP1 and the many "MSI.SDR" clones. It uses libusb, so on macOS it needs no kernel extension.

**Status: early development.** Streaming, tuning and gain all work on real hardware, and FM broadcast reception has been verified.

## What works

- Device discovery, open and close
- ADC sample rates from 1.3 to 12.096 MS/s, in 14-, 12-, 10+2- and 8-bit wire formats (picked automatically from the rate)
- MSi001 tuning from about 100 kHz to 2 GHz, with fine trim below 1 Hz
- IF filter bandwidth from 200 kHz to 8 MHz
- Gain from 0 to 102 dB (LNA, mixer and baseband gain reduction)
- Isochronous streaming with sample-gap detection, delivered as interleaved int16 I/Q

## Build

You need libusb and pkg-config (`brew install libusb pkg-config`).

```bash
make
```

## Tools

| Tool | Purpose |
|---|---|
| `build/msi_info` | Dump the device's USB descriptors (read-only) |
| `build/msi_rx` | Capture I/Q to a file (raw complex int16) and report stream health |
| `build/msi_psd` | Averaged spectrum of a capture: peaks, an ASCII plot and CSV |
| `build/msi_fm` | Demodulate wideband FM from a 2.4 MS/s capture to WAV |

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

## Research

Protocol notes, the lab notebook and sources are in [`docs/research/`](docs/research/). The driver is an independent implementation. Existing open-source drivers were read for hardware facts only, and no code was copied (see [`docs/research/sources.md`](docs/research/sources.md)).

## License

MIT. See [`LICENSE`](LICENSE).

## Author

Erik Thiart, [ErikThiart.com](https://erikthiart.com)
