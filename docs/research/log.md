# Research log

This is a dated lab notebook. Each entry records the setup, what was done, the raw results and what they mean. Protocol facts that come out of an entry go into `protocol.md`.

## Standing setup

| Item | Value |
|---|---|
| Host | Apple iMac, Apple M1, macOS 27.2.1 (build 26B131) |
| USB path | iMac USB-C → Fresco Logic USB 3.0 hub (1d5c:5500 / 5510) → receiver at 480 Mb/s |
| Receiver | MSi2500 + MSi001 based, USB 1df7:2500, no string descriptors (brand not yet confirmed: SDRplay RSP1 or generic clone) |
| Antenna | *to record* |
| libusb | 1.0.29 (Homebrew) |
| Compiler | Apple clang 21.0.0 |

---

## 2026-12-01: first contact, driver bring-up, first verified RF

**1. Device identification.** `system_profiler SPUSBDataType` and `ioreg -p IOUSB -l` show an unnamed device `1df7:2500` (bcdDevice 0x0200) on the Fresco Logic hub's USB 2.0 tree. No macOS driver binds it, and the IOKit entry carries only the DriverKit USB transport entitlement. So userspace libusb access needs no kernel extension or detach.

**2. Descriptor dump** (`tools/msi_info.c`). Interface 0 has alt settings 0–3: idle, 3×1024 isochronous, 1×1024 isochronous, and 512-byte bulk. Full table in `protocol.md` §1.

**3. Reference material.** We read the Linux kernel drivers `drivers/media/usb/msi2500/msi2500.c` and `drivers/media/tuners/msi001.c` (A. Palosaari, GPL-2.0+) and libmirisdr-5 (`github.com/ericek111/libmirisdr-5`, GPL-2.0+, commit 6392af0). These were used as sources of protocol facts only. No code was copied into this project. See `sources.md`.

**4. First stream.** With our own driver (`src/msi2500.c`) at 100 MHz, 2.048 MS/s, 14-bit format, isochronous transfers: 4,096,000 samples arrived in 2.016 s, all with correct block structure. That was the first successful run.

**5. Sequence-counter anomalies, diagnosed.** The first runs reported huge "lost sample" counts. Logging every block header (`MSI_DEBUG_SEQ=1`) showed three separate effects:
   - The first blocks after a restart carry the *previous* run's counter (for example `0x0729_57aa`). These are stale data left in the device FIFO.
   - Next comes a counter near zero (for example `0x000000fe`, `0x000001fa`), because START resets the count.
   - Within the next few blocks there is usually one forward jump of 3,900 to 19,680 samples, which is a start-up transient.

   Fixes: ignore all data until START has been issued; drop blocks until the counter is below 1,000,000; and treat a backward jump as a resync, not a loss. The stale blocks had also caused false 0 dBFS peaks when the previous run used another format.

**6. Bulk transfers (alt 3) give no data.** Alt 3 accepted, 32 × 16 KiB bulk reads submitted, START sent: no data in 3 s and two transfer errors. *Open question:* this may need a different enable sequence, or this unit may not support bulk.

**7. Isochronous buffering on macOS.** With 16 transfers × 8 microframes (16 ms of buffering), 6 MS/s lost 7.8 M of 48 M samples (16 %) in 140 gaps. With 32 transfers × 64 microframes (256 ms), the same test lost only the start-up transient. macOS needs far more queued isochronous time than the Linux kernel driver uses (8 URBs × 8 frames).

**8. Throughput by format** (10 s each, 95.8 MHz, gain 50, no file output):

| Rate | Format | Samples | Measured rate | Lost (all at start-up) | USB errors |
|---|---|---|---|---|---|
| 2.048 MS/s | 14-bit | 20 M | 2.044 MS/s | 3,609 (1 gap) | 0 |
| 6.0 MS/s | 14-bit | 60 M | 5.984 MS/s | 7,866 (1 gap) | 0 |
| 8.0 MS/s | 12-bit | 80 M | 7.984 MS/s | 0 | 0 |
| 9.0 MS/s | 10+2 bit | 90 M | 8.979 MS/s | 13,096 (1 gap) | 0 |
| 12.0 MS/s | 8-bit | 120 M | 11.975 MS/s | 0 | 0 |

The measured rate is slightly below nominal because the timer includes start-up and teardown.

**9. Spurs.** Narrow carriers appear at exact multiples of 4 MHz and 1 MHz (92.0, 96.0, 100.0, 104.0 MHz, and also 93.0, 99.5 and 103.0 MHz). The 96.000 MHz line reaches −17 dBFS at gain 50. Because they sit on round numbers tied to the 24 MHz reference, they are most likely clock harmonics from the receiver or the host, not broadcasts. *To do:* compare against the same spot with the antenna removed, and against a shielded USB cable or a different port.

**10. Image rejection.** In a 2.048 MS/s capture at 95.8 MHz, the 96.0 MHz spur (+200 kHz) is at −28 dBFS and its image at −200 kHz is at −68.7 dBFS, which is about 40 dB of IQ image rejection without any correction.

**11. First verified broadcast reception.** We scanned 88–108 MHz in 8 MHz windows and ranked 100 kHz channels by power. That showed elevated energy between 104.7 and 106.1 MHz. We then captured 10 s at 104.6 MHz centre, 2.4 MS/s, gain 60 (rms −29.8 dBFS), and demodulated it with `tools/msi_fm.c` (shift +300 kHz, 101-tap low-pass, decimate by 10 to 240 kHz, quadrature discriminator, 15 kHz low-pass, decimate by 5 to 48 kHz, 50 µs de-emphasis).
   - **Stereo pilot at 19 kHz: −32.0 dB, against −82.0 dB at 17.5 kHz and −87.4 dB at 20.5 kHz (more than 50 dB above the references).**
   - Conclusion: this is a real FM stereo broadcast at 104.9 MHz. That confirms the tuner programming, band switching, ADC clock, IQ unpacking (14-bit) and isochronous streaming end to end. The audio is in `captures/fm1049.wav` (not committed).

**Next.** Measure tuning accuracy against a known carrier. Check the 8/10/12-bit decoders on a real signal, not just for stream integrity. Characterise noise floor against gain. Map the register 8 GPIO bits. Retry bulk mode. Record the antenna. Confirm the brand on the unit.

---

## 2026-12-01 (evening): static in FM audio — diagnosis

**Report.** Erik listened to the first 104.9 MHz clip and heard the station with static-like noise over it.

**1. Objective metrics added to `msi_fm`.** All are measured on the 240 kHz discriminator output.
- *Pilot-to-noise.* This compares the 19 kHz stereo pilot with the 16–18.5 kHz guard band. The broadcast MPX spectrum leaves that band empty, so anything in it is noise. The channel filter width doesn't affect it, so different settings can be compared fairly. (The first version measured noise at 70–95 kHz, which the channel filter itself attenuates, so that version was biased and has been replaced.)
- *Threshold clicks.* These are samples whose instantaneous deviation goes above 100 kHz. Bursts of them are the classic sign that an FM receiver is operating below threshold, and they are heard as crackle or "static".

**2. Baseline.** The click rate was 1,300–1,800 per second, and in the spectrum the carrier sits only about 11 dB above the noise floor. That is at or just below the usual ~12 dB FM threshold for this bandwidth, which by itself explains the static.

**3. Gain sweep** (104.9 MHz, 4 s each). The table uses the first version of the metric, which is still valid for comparisons within this sweep.

| Gain (dB) | rms (dBFS) | Pilot-to-noise (dB) | Clicks per second |
|---|---|---|---|
| 30 | −39.5 | 15.2 | 1626 |
| 40 | −30.5 | 17.2 | 1066 |
| 50 | −35.2 | 17.2 | 1082 |
| 60 | −27.7 | 17.6 | 929 |
| 70 | −23.8 | 17.3 | 1096 |
| 80 | −15.8 | 17.5 | 1089 |
| 90 | −6.6 (clipping) | 16.9 | 1273 |
| 102 | −2.4 (clipping) | 16.1 | 1372 |

SNR stays flat to within ±1 dB over 50 dB of gain. The noise therefore enters *together with* the signal, before the tuner's gain stages: it is antenna noise or local interference, not the receiver's own noise figure. More gain cannot fix it. Side observation: rms *drops* from gain 40 to 50, which is the point where the mixer's 19 dB reduction switches off. *Open:* check whether the polarity of the mixer gain-reduction bit is right on this board.

**4. Front-end GPIO sweep (register 8).** We tried 13 values (f380, f180, f580, f480, f780, ff80, f280, fa80, f680, f300, 6280, e380, 7380). Pilot-to-noise stayed at 15.7–16.8 dB and the noise floor at −69.7 to −70.1 dBFS/bin for all of them. On this unit register 8 does not switch anything that matters in the VHF band (either there are no switched filters, or they are wired differently). The env var `MSI_REG8` was added so this can be probed further.

**5. Other stations** (pilot present on all except 105.4):

| Station | Carrier offset | Pilot-to-noise (dB) | Clicks per second |
|---|---|---|---|
| 94.5 MHz | −462 Hz | 16.9 | 1494 |
| 104.9 MHz | −980 Hz | 16.7 | 1316 |
| 106.6 MHz | +195 Hz | 12.6 | 1766 |
| 107.5 MHz | −35 Hz | 7.9 | 6762 |

Carrier offsets are all within ±1 kHz, or ≤ 10 ppm at 100 MHz. That is plausible for the 24 MHz crystal and is a first measurement of tuning accuracy. Every station is weak, which again points at the antenna or environment, not the driver.

**6. Demodulator changes** (`tools/msi_fm.c`, all on the same 10 s capture, guard-band metric):
- The old single-stage 101-tap filter at 2.4 MS/s had a transition band of roughly 130 kHz, so the "100 kHz" channel filter really let through much more noise. We replaced it with two stages: /5 to 480 kHz, then a 151-tap channel filter and /2. That gives a transition band of about 20 kHz.

| Channel cutoff | Pilot-to-noise (dB) | Clicks per second |
|---|---|---|
| 120 kHz | 18.8 | 3789 |
| 100 kHz | 19.7 | 2604 |
| 90 kHz | 20.3 | 2078 |
| 80 kHz | 20.7 | 1664 |
| 70 kHz | 21.1 | 1283 |
| 60 kHz | 20.9 | 992 |
| 80 kHz + click suppression | **21.7** | 1664 (detected and held) |

- The new defaults are an 80 kHz cutoff (about 7 dB above the narrowest choice that still passes ±75 kHz deviation plus the main audio energy) and click suppression, which holds the last good discriminator sample through a click. Net result on this capture: **+2.9 dB and 56 % fewer clicks** than a wide filter.

**Conclusion.** The static comes mainly from a weak signal at the antenna: the carrier is about 11 dB above noise, right at FM threshold. Software can claw back a few dB and soften the clicks, but the real fix is RF: a better or higher antenna, and moving the receiver away from the iMac and hub with a USB extension cable. The strong clock spurs (entry 9 above) suggest local interference is part of the problem. *Next:* repeat these measurements with a USB extension cable and a better antenna to separate antenna gain from local interference.
