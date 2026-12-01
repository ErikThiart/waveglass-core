# Sources

| # | Source | Licence | Used for |
|---|---|---|---|
| 1 | Linux kernel, `drivers/media/usb/msi2500/msi2500.c`, A. Palosaari (2013) | GPL-2.0-or-later | Control requests, register init order, ADC synthesizer, block layout |
| 2 | Linux kernel, `drivers/media/tuners/msi001.c`, A. Palosaari (2013–2014) | GPL-2.0-or-later | Tuner register map, band table, gain register |
| 3 | libmirisdr-5, `github.com/ericek111/libmirisdr-5` at commit 6392af0 (2026-08-04), descended from libmirisdr-2/3/4 by M. Slugeň, L. Åsbrink (SM5BSZ) and E. Griffiths (F4EXB) | GPL-2.0-or-later | AFC register, band plan and register 8 words, the other sample formats, bulk alt setting |

## Clean-room note

These sources were read to learn *facts* about the hardware: register addresses, bit positions, constants and sequences. Facts like these are not copyrightable. No source code, comments or structure was copied into this repository. The driver in `src/` is an independent implementation written for this project. This keeps the project free to choose its own licence.
