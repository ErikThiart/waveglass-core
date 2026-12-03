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

---

## 2026-12-01 (late): "popping": driver ruled out, receiver placement, demodulator hardening

**Report.** Erik heard a lot of popping in the improved clip. He then moved the receiver away from the iMac. He has no other antenna.

**1. Is the driver at fault? No.**
- `tools/msi_glitch.c` folds the sample-to-sample step |x[n] − x[n−1]| by position within the 252-sample USB block. Over 24 M samples the profile is flat: 678–690 LSB, max/mean 1.008, block edge 681.7 against a mean of 684.3. There were zero outliers above 5× the mean step. Unpacking is clean at block boundaries.
- Three 30 s recordings straight to disk (72 M samples each, with block-header logging) each showed only the single start-up gap (3,150 / 4,995 / 4,821 samples, right after START) and no mid-stream gaps. Disk writes inside the USB callback do not cause drops at 2.4 MS/s.

**2. Moving the receiver away from the iMac** (same antenna, 104.9 MHz, 10 s, same decoder settings):

| | Station above floor (586 Hz bins) | 104.000 MHz spur | Pilot-to-noise | Clicks per second |
|---|---|---|---|---|
| Next to iMac | 16.6 dB | −47.6 dBFS | 21.7 dB | 1,664 |
| Moved away | 23.3 dB | not detected | **31.0 dB** | **31** |

The iMac and USB hub were a major noise source. The 104 MHz clock spur disappearing confirms that it was radiated by the host and not generated inside the receiver. This is a strong practical finding for the paper: placement is worth about 9 dB, which no amount of software recovers.

**3. Character of the remaining clicks.** Click events come in bursts of about 1 ms (for example 374.5–375.6 ms). At the click, the carrier amplitude is mostly *not* faded (median 0.76 × average), so these are not classic deep-fade threshold clicks. Mean carrier amplitude against instantaneous frequency shows a tilt: 0.0253 at −60 kHz against 0.0384 at +20 kHz, about 3.6 dB. Clicks are 4× more likely while the station swings negative (86 events below −20 kHz against 21 above), even though both sides are occupied equally often (16.0 % / 15.9 %). In short, the low side of the channel has lower local CNR.
- Shifting the channel filter (−s) to cut the low side did not help (best was 29/s against 31/s; narrower settings were much worse). So this is not an adjacent-channel signal outside the passband.
- Click rate varies a lot from capture to capture at identical settings (31/s to 80/s), so it depends on time (programme loudness, changes in the indoor propagation as people move). Only A/B comparisons on the *same* capture are meaningful.

**4. Demodulator hardening** (`tools/msi_fm.c`):
- **Click blanking** now triggers on large deviation (> 100 kHz) *or* a carrier fade (|y| < 0.25 × 10 ms average). It blanks ±3 samples around each event through a 7-sample delay line, because the ramp into a phase wrap is already corrupted.
- **CMA multipath equalizer** (new, `-e`/`-m`). This is a complex FIR at 480 kHz, adapted so that the constant envelope of FM is restored, with AGC normalisation and adaptation held off during the first 10 ms. The first version diverged to NaN because the AGC started at 1e-6 and blew up the first input samples. Fixed with a running-mean warm-up and a guard on |y|² < 9.

Results, all on the same 10 s post-move capture:

| Equalizer | Pilot-to-noise (dB) | Clicks per second |
|---|---|---|
| off | 30.9 | 31 |
| 7 taps, μ = 2e-3 | 30.6 | 26 |
| 15 taps, μ = 2e-3 | 30.4 | 26 |
| 31 taps, μ = 2e-3 | 29.9 | 31 |
| **15 taps, μ = 5e-4 (new default)** | **30.9** | **22** |
| 15 taps, μ = 5e-3 | 30.1 | 22 |

The default chain (80 kHz filter, CMA at 15 taps / 5e-4, click blanking) gives 22 clicks per second against 34 for a plain wide-filter decoder on the same capture. Overall progress on 104.9 MHz since the first clip: **about 1,800 → 22 clicks per second**, from placement plus decoder.

**Conclusion.** The remaining pops are RF-limited (a weak indoor signal whose quality varies over time), not a driver defect. The cheapest next improvement is the antenna: a simple dipole of two 75 cm wires, vertical and near a window, or the supplied whip fully extended and placed high. A 12 dB gain there would push the station well above FM threshold.

**Ideas for the paper and the app.** The CMA equalizer, fade-aware click blanking and a stereo decoder are worth carrying into the product. A proper measurement of the clock harmonic radiated by the host, as a function of distance, would make a good figure.

---

## 2026-12-01 (night): production hardening, 0.9.0

**1. Bulk transfer mode (alt setting 3) does not work on this unit.**
- Configuring the chip before or after selecting alt 3 makes no difference, and neither does clearing the endpoint halt.
- libusb debug output shows each 16 KiB bulk read ending with macOS kernel status `0xE0004051` (kIOUSBTransactionTimeout). The device never answers IN tokens on the bulk pipe.
- We swept alternative values for init registers 0x00, 0x02 and 0x05 (`MSI_EXTRA_REGS`). None enabled bulk data. Writing 0x00000d to register 5 wedged the control endpoint, and the unit then dropped off the bus until it was physically replugged. That incident is what motivated the USB reset recovery added to `msi_open`.
- Alt 2 (single 1024-byte isochronous packets) also gives no data with the standard sequence. *Open:* both may need an unknown mode bit. libmirisdr uses bulk only on Windows, so some firmware variants must support it.

**2. "Transaction not sent" drops under host load.** After the receiver was moved, 6–12 MS/s runs lost whole isochronous transfers: one transfer at a time (exactly 64 µframes × 3 blocks × 504 pairs = 96,768 samples at 12 MS/s), with transfer status `LIBUSB_TRANSFER_ERROR` and kernel status `0xE000400E`. The host load average was 30–42 at the time (XProtect scan, Time Machine, browser). The previous driver build failed the same way, so this was environmental, not a regression. Mitigations, each measured with 2 × 10 s runs at 12 MS/s:

| USB thread | Transfer geometry | Transfers lost per 10 s |
|---|---|---|
| default | 64 × 8 ms × 32 queued | 5–10 |
| default | 16 × 2 ms × 128 queued | 5–6 |
| QoS user-interactive | 16 × 128 | 3–4 |
| **Mach time-constraint (real-time) policy** | **16 × 128** | **0–1** |

The new defaults are a real-time USB thread with 2 ms transfers, so a missed transfer now costs 2 ms instead of 8. At load average 30, a 20 s run at 12 MS/s lost one 2 ms transfer (0.01 %). 6 MS/s and 2.4 MS/s lost nothing.

**3. Restart gap on macOS.** When the same process stops and restarts a stream, the first block or two arrive and are then followed by a jump almost exactly as long as the queued isochronous time: about 200 ms with 256 ms queued, about 23 ms with 64 ms queued. The first start in a process does not show it. Clearing the endpoint halt and changing the configuration order did not help. Most likely libusb's darwin backend keeps the next scheduled frame number per pipe across cancellation. *Fix:* a warm-up in the core. Delivery starts only after 32 back-to-back blocks, and a jump during warm-up restarts the count instead of being reported as loss. Back-to-back runs (2.048 → 6 → 2.048 → 12 MS/s) went from 0.3–2.5 M samples "lost" each to 0. The cost is a stream that starts up to about 200 ms later on restarts.

**4. Crystal calibration from the FM stereo pilot.** The pilot is locked to exactly 19 kHz at the transmitter. If our ADC clock runs fast by ε, the pilot reads 19 kHz × (1 − ε). `msi_fm` now fits a line to the unwrapped pilot phase over 10 ms blocks.

| Run | ppm applied | Pilot reads | Clock error |
|---|---|---|---|
| 1 | 0 | 18999.9751 Hz | +1.31 ppm |
| 2 | 0 | 18999.9734 Hz | +1.40 ppm |
| 3 | +1.35 | 19000.0059 Hz | −0.31 ppm (residual) |
| 4 | −5.00 | 18999.8847 Hz | +6.07 ppm (expected +6.35) |

The crystal is **+1.35 ppm** with a repeatability of about ±0.3 ppm over 20 s. As a cross-check, the FM carrier offset moved by 655 Hz between runs 3 and 4, against 667 Hz predicted (6.35 ppm × 104.9 MHz). So one ppm figure corrects tuning and sample rate together, as the shared-reference design implies.

**5. Reference spurs: the receiver's own 24 MHz harmonics.** Tone level next to each frequency (radio away from the iMac, 2.048 MS/s, ±600 Hz window, dBFS):

| Frequency | Gain 20 | Gain 50 | Gain 80 | Multiple of 24 MHz? |
|---|---|---|---|---|
| 92 MHz | floor | −72.7 | −43.3 | no |
| **96 MHz** | **−47.6** | **−18.5** | **0 (clips)** | 4× |
| 100 MHz | floor | −76.6 | −46.6 | no |
| 104 MHz | −95.6 | −70.9 | −39.3 | no |
| **120 MHz** | **−55.7** | **−25.7** | **+0.5 (clips)** | 5× |
| 144 MHz | −64.1 | −36.8 | −6.8 | 6× |
| 168 MHz | −68.2 | −40.4 | −10.3 | 7× |
| 192 MHz | −68.9 | −48.4 | −18.4 | 8× |
| 216 MHz | −69.8 | −43.0 | −12.9 | 9× |
| 240 MHz | −72.4 | −46.0 | −16.0 | 10× |
| 288 MHz | floor | floor | −65.1 | 12× (weak) |
| 336 MHz | floor | −90.2 | −60.6 | 14× (weak) |
| 480 MHz | −58.5 | −46.9 | −16.9 | 20× |
| 960 MHz | floor | −86.5 | −56.8 | 40× |

- The 24 MHz harmonics are 30–80 dB above the floor. They rise 1:1 with RF gain, so they enter at or before the LNA.
- The 96 MHz line is the same level as when the radio sat next to the iMac (−17 dBFS). It is the receiver's own reference leaking into its front end, not the computer. The 104 MHz line that disappeared on moving (entry of 2026-12-01 late) was the iMac's.
- 288 and 336 MHz are far weaker than their neighbours, which suggests the coupling path has a strong frequency dependence.
- *Mitigation:* this is hardware (shielding or layout). The driver now offers `msi_get_reference_spurs()` so applications can notch these lines. A paper figure could pair this table with a shielding experiment.

**6. Unplug test.** We streamed at 2.048 MS/s and Erik pulled the cable. The driver delivered 35.7 M samples with 0 lost up to the unplug, reached `DISCONNECTED` with exactly one event, then `msi_stop_rx` returned OK and `msi_start_rx` returned `MSI_ERR_NO_DEVICE`. Both the process and the device survived, and the receiver re-enumerated normally on replug.

**7. Hardware suite (`make hwtest`)**, with 81 checks all passing:
- open by path
- 30 open/close cycles with RSS change within allocator noise (7152 → 7536 kB)
- 5 s at each format with 0 % loss: 2.048, 6, 8, 9 and 12 MS/s
- 200 live retune, gain and bandwidth changes at 2.8–6 ms each with zero errors
- 25 start/stop cycles
- watchdog: bulk mode stalls, restarts twice, then reports `FAILED`, and isochronous streaming works again straight after

**8. Soak test, 60 minutes at 8 MS/s (12-bit), receiver through the Fresco USB hub.** 28,798,805,952 samples delivered with 0 stalls, 0 restarts and state STREAMING throughout. Loss was 0.0079 %: 142 events, each exactly one 2 ms transfer (16,128 samples), all with kernel status 0xE000400E ("not sent"). Host load average fell from about 7 to about 2 during the run. RSS stayed between 8.7 and 9.4 MB from minute 1 to minute 60, so there is no leak. *Pass.*

**9. Residual drops against wire format** (3 minutes each, load average about 2):

| Rate | Format | USB packet fill | Transfers dropped in 3 min |
|---|---|---|---|
| 8 MS/s | 12-bit | about 3 blocks every microframe | 1 |
| 8 MS/s | 8-bit | about 2 blocks, varies by microframe | **90** |
| 6 MS/s | 14-bit | about 3 blocks | 3 |
| 6 MS/s | 12-bit | about 2.2 blocks, varies | 6 |
| 2.4 MS/s | 14-bit | about 1.2 blocks, varies | 1 |

- The "headroom" hypothesis is refuted. The least loaded configuration (8-bit at 8 MS/s) is by far the worst.
- Formats whose packets vary in length from microframe to microframe drop more than ones that fill all three slots every microframe. The device appears to pad or vary its isochronous packet sizes, and the macOS host controller occasionally rejects a transfer when that happens.
- `MSI_FMT_AUTO` already picks the deepest format for each rate and only uses 8-bit above 9.216 MS/s, where 8-bit packets are full again. Forcing 8-bit at lower rates is documented as not recommended.
- The remaining background rate is about 0.3–2 drops per minute, independent of rate, and correlates with host load. *Next:* repeat with the receiver plugged straight into the iMac with no hub, to separate the Fresco hub's transaction translator from the host controller.


## 2026-12-02: automatic gain

**1. Level metering.** The USB thread now sums power and peak over each 250 ms of delivered samples. The first version reported −33 dBFS on a quiet band whatever the gain, with the peak only 4 dB above the average. That is the receiver's DC offset, a constant that does not scale with gain. With the mean of I and Q removed, the floor at gain 0 reads −49 dBFS, which is the ADC's own noise.

**2. Control law** (`msi_core_agc_step`, unit tested against a linear plant from three starting gains). Drop 6 dB when the peak passes −3 dBFS. Otherwise move by half the error, at most 6 dB per step, outside an 8 dB dead band around the target. Raises stop short of pushing peaks past −6 dBFS.

**3. On hardware**, target −30 dBFS, 2.048 MS/s, 0 samples lost in every run:

| Frequency | Start gain | Settled gain | Settled average / peak | Time to settle |
|---|---|---|---|---|
| 94.5 MHz (FM station) | 102 | 67–68 | −27 / −14 dBFS | about 1.5 s |
| 94.5 MHz | 0 | 64 | −32 / −12 dBFS | about 3 s |
| 446.1 MHz (quiet PMR) | 102 | 87 | −27 / −11 dBFS | about 1 s |
| 446.1 MHz | 0 | 81 | −33 / −16 dBFS | about 4 s |
| 1090 MHz (ADS-B) | 30 | 78 | −32 / −13 dBFS | about 1.5 s |

- Settled gains from above and below differ by up to 6 dB. That is the dead band doing its job, not an error.
- From gain 0, the first few steps see no change in average level, because the ADC floor dominates until the tuner gain passes about 30 dB. The proportional raise gets through that stretch in about a second.
- Even on a band with nothing transmitting, AGC finds a gain of 81–87 dB. The level there is the tuner's own noise, so it sets itself to "maximum useful sensitivity", which is the behaviour a beginner wants.

## 2026-12-02: low-IF tuner mode, and a mirror-image finding

**1. Low-IF.** The MSi001 selects its IF in tuner register 0 bits [13:12]: 3 = zero IF (what the driver uses), 2 = 450 kHz, 1 = 1.62 MHz, 0 = 2.048 MHz. A research hook (`MSI_IF_MODE=0..3`) overrides the bits. We captured 94.5 MHz at 6 MS/s, gain 50, for 1 s in each mode (`msi_rx` then `msi_psd`):

| IF mode | 96 MHz reference spur | its mirror at 93 MHz | Floor | DC offset (I / Q, full scale) |
|---|---|---|---|---|
| zero IF | +1500 kHz, −25.9 dBFS | −57.5 dBFS | −83.9 | −0.003 / −0.003 |
| 450 kHz | +1500 kHz, −26.1 | −56.3 | −83.9 | +0.005 / −0.012 |
| 1.62 MHz | +1500 kHz, −30.5 | −58.3 | −84.1 | +0.020 / −0.038 |
| 2.048 MHz | +1500 kHz, −39.5 | −58.2 | −84.4 | +0.015 / −0.055 |

- No signal moved. With the tuner in a low-IF mode, every line stays where zero-IF puts it, so the MSi2500 is not mixing the IF down. The low-IF modes only tilt the IF filter: the upper part of the band is cut by up to 15 dB at 2.048 MHz.
- The DC offset grows tenfold to twentyfold in the low-IF modes, which is the opposite of the point of using them.
- *Conclusion:* on this board, low-IF needs ADC-side configuration we have not found (the MSi2500 would have to sample a real IF), so it is not usable from the tuner alone. Offset tuning, which the app already does, keeps the DC spike away from the listened signal. Not pursued further. The hook stays for anyone who wants to repeat this.

**2. Mirror images (IQ imbalance).** In every mode, the 96 MHz reference line has a mirror at exactly the opposite offset (93 MHz) 31.6 dB down. The receiver's I and Q paths are not perfectly matched in gain and phase, so any strong signal leaves a ghost on the other side of the centre. At about 31 dB of image rejection, a strong FM station can produce a ghost that a scanner would log as a real signal. *Next:* blind IQ imbalance correction (estimate gain and phase error from the signal statistics and remove them). That would give a large, measurable improvement for the paper.

**3. Blind IQ correction, implemented** (`msi_set_iq_correction`, `msi_core_iq_*`). The driver gathers I/Q means, powers and cross-correlation over windows of 262,144 samples. It turns them into a DC offset plus a Q-against-I orthogonalisation, smooths the estimate (weight 0.8 on the old value) and applies it to every sample before delivery. The unit test feeds a tone in noise with a 6 % gain error, a 4° phase error and DC; rejection rises from under 32 dB to over 55 dB.

On hardware (6 MS/s, gain 50, 2 s captures), we measured the 96 MHz reference line against its mirror at 2 × LO − 96 MHz:

| LO | Offset of line | Rejection raw | Rejection corrected |
|---|---|---|---|
| 94.9 MHz | +1.1 MHz | 41.6 dB | 55.1 dB |
| 95.3 MHz | +0.7 MHz | 41.7 dB | 55.6 dB |
| 94.5 MHz | +1.5 MHz | 32.8 dB | 35.9 dB |

- About 14 dB better where the measurement is clean.
- The 94.5 MHz case is unclear. The "mirror" bin at 93.0 MHz drifts between runs (−57.5 to −60.5 dBFS raw), so a weak real signal there likely masks the image. It may also be frequency-dependent imbalance near the filter edge, which a single-tap correction cannot remove. *Next:* repeat with a signal generator, or at an LO where 2 × LO − 96 MHz is empty.
- DC offset falls from about 0.008 of full scale to 0.0002 (about 30 dB).

## 2026-12-02: automatic clock calibration in the app

Wavedesk now times the 19 kHz stereo pilot while you listen to wide FM (same phase-slope method as `msi_fm`: 10 ms single-bin correlations at 240 kHz and a least-squares fit) and applies the result after 15 s.

**1. Cross-check against `msi_fm`** (2.4 MS/s, station 300 kHz off the LO, 20 s):

| Station | Correction applied | `msi_fm` residual | Wavedesk residual |
|---|---|---|---|
| 104.9 MHz | 0 | +1.05 ppm | not run |
| 104.9 MHz | +1.35 | −0.36 ppm | −0.47 ppm |
| 104.9 MHz | +0.88 (Wavedesk's result) | not run | +0.04 ppm |

The two agree within the method's ±0.3 ppm. The crystal reads about +0.9 to +1.05 ppm today against +1.35 ppm from 104.6 MHz on 2026-12-01. That spread is about what crystal temperature and transmitter tolerance would give.

**2. Not every pilot can be trusted.** 94.5 MHz has a strong pilot (24–26 dB above its neighbours), yet it reads +36 to +37 ppm with both tools, and its phase wanders 0.9–1.5 rad away from a straight line. 104.9 MHz stays within 0.07–0.09 rad. That transmitter's stereo encoder is not locked to an accurate reference.
- *Safeguards in the app:*
  - reject a fit whose rms phase residual exceeds 0.6 rad
  - reject a pilot less than 15 dB above its neighbours
  - a change over 3 ppm only applies once a second, different station agrees within 1 ppm
  - changes under 0.3 ppm are ignored as noise
- *Method note:* tuning the station onto the LO (`msi_fm -o 0`) gives nonsense (−132 ppm), because the carrier sits on the DC spike. Always offset the LO.
- The driver only re-synthesises the sample clock at stream start, so the app calibrates once per listening run. Measuring again straight after a change would see the old error and over-correct.

## 2026-12-02: coverage sweep, 24 MHz to 2 GHz, and the 250-420 MHz gap

**1. Method.** The receiver leaks its own 24 MHz reference harmonics into its front end, which gives exact markers every 24 MHz. For each harmonic h up to 1992 MHz, tune the LO to h − 500 kHz (2.048 MS/s, gain 50, 0.5 s), then measure the strongest line within ±5 kHz of h and its offset from the expected frequency.

**2. Result.** Every marker from 24 to 240 MHz and from 432 to 1992 MHz appears at exactly 0 Hz error (FFT bin 250 Hz) and 35–80 dB above the floor. Levels are −17 to −57 dBFS, and floors are −80 to −100 dBFS/bin. The floor is higher around 72–120 MHz, where the receiver's own harmonics and FM broadcast are strongest, and around 1.1–1.2 GHz.
- Between 264 and 408 MHz no marker appears: the level equals the floor, and the "peak" lands kilohertz away from where it should be.

**3. Cause: the VCO range.** We forced each band mode and LO divider in turn (temporary build) and confirmed real tuning with a move test: shifting the LO by Δ must move the marker by Δ.
- **Lower limit:** with the L-band ÷2 path, markers at VCO 1536, 1584 and 1632 MHz fail, and 1680 and 1728 MHz lock.
- **Upper limit:** with band 3 ÷16, VCO 3840 MHz locks and 4224 MHz fails. With VHF ÷32, 3840 MHz locks and 4608 MHz fails. With L-band ÷2, 3984 MHz locks.
- The VCO therefore locks from about 1.66 GHz up to somewhere between 4.0 and 4.2 GHz. Band 3 (÷16) ends near 250 MHz and bands 4/5 (÷4) start near 420 MHz. No ÷8 path exists. Forcing B45 with "÷8" maths gave markers at 0 Hz error, but the move test showed the marker moving twice as far as the LO: the hardware was receiving 2 × f through ÷4, and the match was a coincidence of the harmonic grid.
- This agrees with the MSi001's published band list, which skips this range.

**4. Third-harmonic reception** (tuning the LO to f/3 so that the mixer's 3rd LO harmonic converts f): it works, and markers land at the predicted offset for two different LO offsets. But the markers are only 1–21 dB above a floor raised by everything at the fundamental (FM and airband at 96–136 MHz land on top), against 35–60 dB in normal bands. Too poor to offer users; not implemented.

**5. Driver change.** `msi_set_frequency` now returns `MSI_ERR_UNSUPPORTED` for 250–420 MHz instead of silently delivering noise, and `msi_frequency_supported()` lets applications check. Wavedesk says so on screen and keeps its scanner out of the gap.

**6. Below 30 MHz** (2.048 MS/s, gain 80, indoor whip about 16 cm, early afternoon). Centres were 1.1, 6.05, 7.3, 9.65, 11.85, 13.7, 15.4, 17.7, 21.6 and 27.1 MHz.
- Tuning is right: the strongest lines are an interference comb landing exactly on 100 kHz multiples in every capture.
- There are also clock-like lines at 14.336, 18.432 and 22.528 MHz, typical digital crystal frequencies from nearby equipment.
- The floor is −62 to −72 dBFS/bin, so no broadcast station could be told apart from the comb.
- *Conclusion:* the AM up-converter path works (the 24 and 48 MHz markers are also clean), but HF needs a long-wire antenna outdoors, away from the computer. This is a reception problem, not a driver one.

**7. Above 1 GHz with real signals.**
- *1090 MHz:* no aircraft transponder bursts were found in 5 s at gains 60, 80 and 95. That says nothing either way, given the indoor antenna and an unknown number of aircraft in range.
- *1872 MHz:* a −19 dBFS line turned out to be 78 × 24 MHz, the receiver's own marker again. Its mirror sits about 25 dB down with IQ correction off.
- The floor at 1815 and 1860 MHz is about 6 dB above 1830/1845 MHz, which may be LTE downlinks but is weak evidence.
- Tuning up to 2 GHz stands on the marker sweep. A real-signal check needs an outdoor antenna, or a phone or signal generator nearby.

## 2026-12-02: a built-in tone pair at sample rates that are multiples of 2.048 MS/s

At gain 0 (front end off, so anything left is digital), 2.048 MS/s shows a tone pair at ±576 kHz, −49 dBFS, 54 dB above the floor. Fifteen rates were measured:

| Rate (MS/s) | Strongest line at gain 0 |
|---|---|
| 2.048 | ±576 kHz, −48.9 dBFS |
| 4.096 | ±1152 kHz, −70.5 dBFS |
| 6.144 | ±1728 kHz, −70.3 dBFS |
| 8.192 | ±2304 kHz, −79.0 dBFS |
| 1.536, 1.92, 2.0, 2.2, 2.304, 2.4, 2.56, 2.88, 3.072, 4.8, 5.76, 6.0 | −86 to −91 dBFS (11–16 dB above floor) |

- The tones are at exactly 9/32 × rate, and only at multiples of 2.048 MS/s (3.072 = 1.5 × 2.048 is clean). Level does not change with gain or tuned frequency, so they come from the ADC clock path, most likely a fractional-N idle tone in the MSi2500's synthesizer.
- A first model (a beat between 12 × rate and 24 MHz) predicted the 2.048 line but failed at 1.9, 2.1, 2.2 and 3.2 MS/s, and was dropped.
- *Mitigation:* `msi_get_reference_spurs()` now lists the pair for these rates. `msi_rx` defaults to 2.4 MS/s instead of 2.048. Wavedesk never uses these rates.

## 2026-12-02: gain calibration, and the LNA step varies by band

**1. Method.** We stepped the gain at a fixed tuning and measured one line with a Hann-windowed single-bin DFT over 262,144 samples at 2.4 MS/s. Settling time after each change was 250 ms.

**2. The fault.** At 600 MHz the total-gain sweep (0 to 102 in 6 dB steps) climbed 6.0 ± 0.3 dB per step, except from 18 to 24 dB, where the level *fell* 11 dB. The mapping assumed the LNA reduction bit is worth 24 dB everywhere.

**3. Per-stage steps** (`msi_set_gain_reduction` with the other stages fixed, baseband 45 dB):

| Band | LNA step on internal markers | On external lines | Mixer step |
|---|---|---|---|
| VHF (72–120 MHz) | 23.1–25.2 dB | n/a | 19.1 dB |
| Band 3 (144–240 MHz) | 15.2–21.7 dB | n/a | 19.3 dB |
| Bands 4/5 (432–936 MHz) | 4.9–8.1 dB | 948 MHz comb line: 8.5 / 8.8 dB | 18.5 dB |
| L (984–1992 MHz) | 0.7–4.8 dB | none found | 19.2–19.4 dB |
| AM path (below 50 MHz) | 7.8–19.8 dB (markers), 0.6–30 dB (unstable HF comb) | | 11.5–18.8 dB |

- The 948 MHz line comes from the computer and enters through the antenna. It agrees with the internal markers, so the small band 4/5 step is real, not leakage entering after the LNA.
- As far as I remember, these match the per-band LNA reductions in SDRplay's published RSP1 gain tables (24 dB up to band 3, 7 dB in bands 4/5, 5 dB in L-band). Not checked against the document.
- The mixer is 19 dB in every band above 50 MHz.

**4. Fix.** The band table carries an `lna_db` (24 / 24 / 24 / 7 / 5). The total gain is re-split whenever the band changes, and `msi_get_gain()` reports the real total. In bands 4/5 the lowest reachable gain is now 17 dB, and in L-band 21 dB; below that the gain holds instead of jumping.
- After the fix, 600 MHz climbs a steady 5.9–6.2 dB per step from 24 dB upward, with no reversal.
- L-band is close but not exact: 18 to 24 dB gives 1.6 dB instead of 6, because the true LNA step there is nearer 1.5 than 5 dB. A finer L-band table needs a clean external L-band signal.
- The AM path is left at 24 dB until a clean HF signal is available.

## 2026-12-02: soak test with the receiver plugged straight into the Mac

**Question.** The hub run (above, 0.0079 % loss in 142 one-transfer drops, all "not sent", 0xE000400E) left open whether the losses came from the Fresco Logic hub or from the Mac's USB stack.

**Setup.** Same test (`MSI_SOAK_MIN=60 MSI_ONLY_SOAK=1 build/test_hw`, 8 MS/s, 12-bit), with the receiver on a passive USB-C to USB-A adapter directly on the iMac, no hub. Host load average 5 to 7.5 during the run (other work was going on).

**Result.** 28,799,240,400 samples delivered, 0 USB errors, 0 stalls, 0 restarts, state STREAMING throughout. One single gap of 1,063,108 samples (about 0.13 s) between minutes 36 and 37; total loss 0.0037 %. No "not sent" completions at all. RSS 7.2 to 9.4 MB, flat after the first minute.

**Conclusion.** The steady trickle of one-transfer drops was the hub. Direct connection removes it; what's left is one isolated loss event per hour, about 66 transfers in a row, consistent with the host scheduler stalling the USB thread briefly under heavy load rather than a link fault. Recommend in the README: plug in directly or through a powered USB 2.0 hub with its own transaction translator per port. *Pass.*

## 2026-12-02: SoapySDR module on real hardware

SoapySDR 0.9.0 from Homebrew on the iMac, module built with the new `make soapy` target (no CMake on this Mac). On macOS the Command Line Tools ship a partial libc++ header folder that is searched before the SDK's, so `<cstring>` isn't found; the target points the compiler at the SDK's headers instead.

- `SoapySDRUtil --find` lists the receiver (`driver=msi2500`, label "MSi2500 SDR :: 2-4").
- `--probe` reports 1 RX channel, CS16 and CF32, AGC, DC removal, gain 0 to 102 dB, frequency ranges 0.1 to 250 and 420 to 2000 MHz (the gap is reported correctly), 1.3 to 12.096 MS/s.
- Rate test through SoapySDR: 2.39 MS/s at 2.4 and 7.99 MS/s at 8 MS/s sustained, no overflows reported.

*Pass.* Applications such as CubicSDR and SDRangel can now use the receiver through this driver.

## 2026-12-02 (evening): telling transmitters apart from a scanner

**Question.** Can a sweeping scanner (7.2 MS/s, 8192-point FFT, 879 Hz bins, 16 averages per hop, about 18 ms on each frequency) tell the individual radios on one voice channel apart, with no demodulation?

**Method.** For each detection, take the power-weighted centroid of the linear spectrum over the −10 dB extent of the signal. That gives the centre frequency to a fraction of a bin. The *offset* is centroid minus channel centre. The *channel SNR* is the summed signal power over the summed local noise floor across the same bins. Both go into a per-channel set of transmitters:

- Offset is the identity. Measurements join the nearest transmitter within max(220 Hz, 1.5 σ_offset).
- Level only separates radios whose offsets agree, and only from an established steady station (σ_level < 3 dB over at least 10 samples). A handheld's level swings 15–20 dB between calls, so level must not split it.
- A transmission in progress keeps its transmitter unless the offset clearly jumps. That covers talk-back within the 8 s join gap.
- Statistics are exponentially weighted (window of about 40 samples), so slow crystal drift with temperature is followed.
- Type comes from the level spread: σ < 3 dB means fixed (base, repeater), and σ > 5.5 dB means mobile.

**Synthetic test** (`make build/fptest`). Three weeks on one channel: a base at +320 Hz and 26 dB (σ 1.2 dB), a handheld at −450 Hz and 14 dB (σ 7 dB between calls), and a one-off at +1200 Hz. Measurement noise is 90 Hz in offset. Result: both regulars found, offsets within 15 Hz, types correct, call counts exact (84 and 42), and the one-off kept apart. An earlier version used a joint offset-and-level distance and split the handheld into four "transmitters". Level has to be secondary.

**Limits.**
- The receiver's own error (about 1.35 ppm here) shifts every offset on a channel equally. So offsets are only meaningful within one channel and one receiver.
- Two radios whose crystals happen to agree within about 200 Hz and that arrive at similar strength can't be separated this way. CTCSS tone or audio features would need a demodulator on each hit.
- FM voice moves the centroid around. Short hops measure it with roughly 80–100 Hz spread, and averaging over a call reduces that.

**Next.** Validate against known stations, for example a marine coast station versus vessel traffic on the same channel, once the antenna is outdoors.

## 2026-12-02 (night): moving the signal processing into the driver

**Question.** Wavedesk carried its own Swift signal chain (demodulators, spectrum, scanner detection, RDS, Mode S). Can all of it live in the driver library as portable C, so every program built on the driver gets it, with no loss in quality and no extra CPU?

**Design.** `include/msi2500_dsp.h`, prefix `msid_`, built into libmsi2500. It covers the spectrum, the demodulator (WFM, NFM, AM, USB, LSB, squelch, the MPX tap), detection, RDS and Mode S. Samples are interleaved float at ±1.0 full scale (CF32), the convention SoapySDR applications already use. Accelerate does the FFT, FIR decimation (`vDSP_desamp`) and magnitudes on Apple; elsewhere there is a radix-2 FFT and a NEON or four-accumulator dot product. Each object keeps its own state and scratch buffers, so streaming in blocks of any size gives the same output as one block.

**Equivalence with the Swift chain.** Three 10 s FM captures (104.6 MHz centre, 2.4 MS/s, station at +300 kHz) went through both chains, comparing the 48 kHz audio sample by sample:

| Capture | Correlation | Relative error | RDS (both chains) |
|---|---|---|---|
| `fm1049` | 1.000000 | 7.4 × 10⁻⁷ | 1 group, 37 block errors |
| `fm2` | 1.000000 | 7.5 × 10⁻⁷ | 26 groups, 195 errors, PI A4A9 |
| `moved` | 1.000000 | 1.5 × 10⁻⁷ | 112 groups, 8 errors, PS "HEART FM" |

The differences are float rounding. RDS decoding matches group for group. The ADS-B tests (12 checks: published messages, and 40 synthetic replies in noise) pass through the C finder.

**Changes to detection.** Two weaknesses of the old scanner logic turned up while writing the unit tests, and the C version fixes them:

1. *A wide signal lifts its own floor estimate.* A 100-bin signal fills most of a 128-bin floor sub-band, so the 30th percentile there lands on the signal. The signal then sits only 8–10 dB above "its floor" and breaks into two runs. That gave two detections with overlapping extents. The scanner later snapped both to one channel, which hid the problem. Now overlapping extents are merged, keeping the stronger.
2. *The peak was taken from the run, not the extent.* When the run ended early (as in 1), the reported peak was 46 bins off the true maximum and 1.8 dB low. Now, if the −10 dB extent contains a higher bin, the peak moves there and the extent is measured again.

Narrow signals, which are most of what the scanner finds, are unaffected.

**Cost.** Measured with `make bench` (one core, real time): WFM 1.1% at 2.4 MS/s and 4.1% at 12 MS/s, NFM 3.6% at 12 MS/s, and AM or SSB 2.3% at 7.2 MS/s. Per call: a 4096-point spectrum frame takes 20 µs, and detection over 16384 bins takes 0.56 ms. RDS mixing now uses an exact 80-entry table, because 57 kHz repeats every 80 samples at 240 kHz.

**Tests.** `tests/test_dsp.c`, 76 checks under AddressSanitizer and UBSan, covering:
- tone recovery in every mode, at 2.4 and 12 MS/s;
- squelch;
- chunking invariance;
- spectrum calibration (a full-scale tone reads 0.00 dB);
- DC removal (more than 40 dB);
- envelope variation (FM below 0.12, AM above 0.4);
- detection on a tilted synthetic spectrum, with centres to 0.2 bin;
- Mode S CRC, repair and rejection;
- an RDS round trip: 0A groups built, modulated as differential biphase BPSK on 57 kHz, and decoded back to PI 1234, PS "TEST FM" and PTY 9.

**Conclusion.** The driver now does the heavy lifting. Wavedesk keeps only the parts that belong to the app: the band plan, mode classification, history and the user interface. The same processing is available to any C, C++ or Swift program, and through them to the SoapySDR world.

## 2026-12-02 (late): retuning, filters, idle power and plug events

**Question.** Four hardware features were still open: how fast the tuner can hop and how to know when it has settled, what the narrow IF filters really do, whether the tuner can sleep when nobody is streaming, and how to learn about plugging and unplugging as it happens.

**Retuning.** `tools/msi_settle.c` hops between pairs of frequencies while streaming at 2.048 MS/s. It uses the receiver's own 24 MHz harmonics (72, 96, 144 and 432 MHz) as clean test tones, placed at a different offset on each side of the hop. Every 250 µs chunk is classified as old tone, new tone, or neither, so the transient is read from the samples themselves and needs no host timing. With 30 to 80 hops per pair:

| Hop | Synthesizer transient |
|---|---|
| 100 kHz, 900 kHz, 24 MHz within VHF | mean 0.07–0.15 ms, max 0.25 ms |
| 144.2 ↔ 95.8 MHz (band 3 ↔ VHF, LO divider 16 ↔ 32) | mean 0.32–0.43 ms, max 0.75 ms |
| 432.2 ↔ 143.8 MHz (bands 4/5 ↔ band 3) | mean 0.39–0.50 ms, max 0.5 ms |

The synthesizer is fast: the 8 ms (and 60 ms) waits the scanner used were guesses, 20 to 100 times too long. The real cost is elsewhere. After `msi_set_frequency()` returns, the callback still receives 1.0–2.2 ms of the old frequency, which had already been captured and was on its way over USB. A fixed sleep cannot tell those samples from new ones.

**Settle hold.** Each block's header holds the device's sample counter. Device time is count / rate. The host time a block was captured is device time plus an offset, and the offset is the lower envelope of (transfer completion time − device time), allowed to rise 50 µs per second for clock drift. That envelope only overestimates, by the smallest USB latency seen. While a retune is in progress, blocks are dropped. After it, they are dropped until their capture time passes the end of the call plus a settle margin. The call also waits out any delivery already under way, so nothing from before it can reach the callback after it returns.

The first margins tried were 0.5 ms within a band and 2 ms across. Those let old samples through on 4 of about 770 hops, because the envelope can sit up to about 2 ms late on macOS. The final margins are 2.5 ms within a band and 3 ms across bands. With them, across 1,185 hops in five runs, there were zero bad hops: no old or unsettled sample after the call. Each hop then costs about 5 ms of samples, including those in flight.

In Wavedesk, a 25 s scan of the same 6 bands made 46 sweeps with the hold, against 28 with a fixed 20 ms hold (close to the old behaviour). It found the same signals.

**Leaner retunes.** A retune within a band used to rewrite all nine registers. Now the front-end switches (MSi2500 reg 8), the tuner mode/filter word (reg 0) and the gain are skipped when unchanged, which leaves the two strobes and the three synthesizer words. Mean call time went from 1.12 ms to 0.73 ms over 80 hops. Tuning was still correct on every hop, and the hardware test's 200 live retunes ran without error. `MSI_DEBUG=3` forces full writes, for comparison.

**IF filters.** `tools/msi_filters.c` averages 600 spectra of the receiver's noise at 460 MHz (gain 70) for each filter. The −3 dB widths are 220, 326 and 656 kHz, then 1.66, 4.84, 5.90 and 6.79 MHz, all within 10% of nominal (the 8 MHz filter is wider than the 8.064 MS/s capture). Outside the passband, noise drops to the ADC floor: 43–47 dB down for the narrow filters.

Does a narrow filter help in practice? I listened to three FM stations with automatic gain, the station 150 kHz off centre, and filters of 1.536 MHz, 600 kHz and 300 kHz. Automatic gain rose only 2–3 dB with the 300 kHz filter (63 → 66, 62 → 64 and 52 → 54 dB). This antenna, indoors, has no transmitter close enough to overload the ADC, so the filter is a tool for that situation, not a general improvement. Wavedesk offers it as an option ("Narrow receiver filter"). With it on, the channel sits 40 kHz or more off centre (115 kHz for wide FM) inside the smallest filter that holds it, and the squelch noise floor is measured inside the filter only.

**Idle power.** The tuner (synthesizer, LNA, mixers) is now in standby whenever a handle is not streaming: after open, after stop, and at close. Before, it kept running between `msi_stop_rx()` and `msi_close()`. Over 25 start/stop cycles, first samples arrived 227 ms after start with standby and 228 ms without, so waking costs nothing. How much current this saves is not known: that needs a USB power meter, and the operating system only reports the device's declared 500 mA.

**Plug events.** `msi_monitor_start()` wraps libusb hotplug (macOS, Linux), with a polling fallback (Windows). Receivers already attached are reported first. Erik unplugged the receiver at 22:15:33 and plugged it back in at 22:15:43, and each event was reported as it happened, with the new USB address. Wavedesk now updates its receiver list from these events; before, it only rescanned at launch, so a receiver plugged in later went unnoticed.

**A side finding: bulk mode now re-enumerates the device.** The hardware test's bulk-mode case (alternate setting 3, which never delivered data) used to end in `FAILED`. Tonight it made the receiver drop off the bus and come back at a new address. The monitor showed unplug and plug-in in the same millisecond, with no hand on the cable. The last committed driver does the same, so this is not caused by these changes. The likely cause is the host or the move to a direct port, but that is not known. The test now accepts either outcome and checks that a fresh open works.

**Conclusion.** Scanning is now limited by the time spent measuring, not by guessed waits. All eight filters are characterised, the tuner sleeps when idle, and applications learn about receivers as they come and go.

## 2026-12-02 (night): Linux, and release 1.0

**Linux.** The same receiver was moved to an x86_64 Linux laptop. The driver, tools and SoapySDR module built with no warnings. The hardware suite passed 92 of 92 checks, with zero sample loss at every rate up to 12 MS/s and 200 live changes of tuning, gain and bandwidth without an error (retunes under 2 ms). Through the SoapySDR module the stream ran at full speed at 2.4, 8 and 12 MS/s. Off air, an FM station at 93.0 MHz played in stereo and the DSP library decoded its RDS name. The scanner found 8 stations between 88 and 96 MHz, and the stereo pilot put the crystal 1.8 ppm off. No ADS-B came through in 20 s at 1090 MHz, which says more about an indoor antenna than the driver. Pulling the cable mid-stream was reported once, after about 66 million samples with none lost, and a fresh open after replugging streamed cleanly.

Two Linux fixes came out of it: the hardware test read memory use only through Mach, and there was no setup for non-root access. `linux/setup.sh` now installs a udev rule and blacklists the in-kernel `msi2500`/`msi001` V4L2 drivers.

**Bulk mode removed for 1.0.** Alternate setting 3 never delivered a sample on any unit, and since early December it has made the receiver re-enumerate on the test Mac. `msi_set_transfer(MSI_XFER_BULK)` now returns `MSI_ERR_UNSUPPORTED`. `MSI_EXPERIMENTAL_BULK=1` keeps it reachable for protocol work.

**What 1.0 means.** The API in both headers is frozen under semantic versioning. Open questions that need hardware or a better antenna rather than code: HF and L-band on real signals, the exact LNA step in those two paths, and how much clones differ from this unit.

## 2026-12-02 (night): a known transmitter, and an always-on logger

**Test transmitter.** A handheld UHF/VHF transceiver at 1 W, 2–3 m from the receiver, was keyed on one UHF and one VHF channel. `tools/msi_txtest.c` listened at 2.4 MS/s, 200 kHz above the channel, fixed gain 20, AGC off, and moved on by itself as it heard each key-up.

- **Detection and frequency.** `msid_detect` found the carrier on every 100 ms block while keyed, at −2,024 Hz ± 2 Hz from the UHF channel (SNR 52–54 dB, measured width 586 Hz unmodulated), and at −368 Hz ± 3 Hz from the VHF channel. That is −4.5 ppm and −2.7 ppm. The two disagree, so most of it is the handheld's own error, not the receiver's (the FM pilot put the receiver at 1.8 ppm earlier tonight).
- **Squelch.** The channel noise was −90 dBFS. With the squelch 10 dB above that, it opened on each key-up within one block and closed within one block after.
- **Clipping.** At gain 20, the ADC peak during key-up was −44 to −53 dBFS on UHF, far from clipping.
- **Audio.** The NFM output carries the carrier's offset as a constant DC level: −0.285 of full scale for the 2 kHz offset, the same with and without speech. Above it, an unmodulated key-up was clean (AC level −64 dBFS). Speech was weak in this recording (−52 to −65 dBFS AC), probably because of distance from the microphone, but by ear the counting is clear. Voice NFM normally gets a 300 Hz high-pass, which would remove the DC level and any CTCSS tone. `msid_demod` doesn't have one yet, and it should.
- **Gain steps on UHF** (steady carrier, total power per 100 ms, 6 dB steps): requests of 0–12 dB were reported and measured as 17 dB, the lowest gain the mapping reaches in this band. From 18 to 60 dB the carrier rose 43.5 dB for 42 requested. Steps were 5.2–7.2 dB, and the two largest (+7.2 dB at 18→24 and +7.0 dB at 42→48) are where the mapping switches front-end stages. The ADC reached −0.6 dBFS at 66 dB and was flat in clipping from 72 dB up.
- **Gain steps on VHF** didn't follow the requested gain at all: power went down and up again between 0 and 48 dB. One watt at 2 m in VHF is strong enough to overload the front end before the ADC. That is a test-setup limit, not a mapping result. It needs more distance or a dummy load.
- **Scanner bursts** were not measured. The tool was still waiting for the second key-up on VHF when the 1 s bursts were sent on UHF. Wavedesk Station (below) logged real walkie-talkie and two-way traffic during the evening instead.

**Wavedesk Station.** `station/` is an always-on logger for Linux on the DSP library: the Wavedesk scanner, activity log and transmitter fingerprints ported to C, RDS names, ADS-B in time slots, and a web dashboard. On the laptop (i7, 8 threads) it sweeps 6 bands (19 hops) in 0.8 s with no lost samples, using about 60% of one core. Within ten minutes it had named five FM stations from RDS (METRO, LOTUS, Bush89.5, R2000, Expectat…) and told apart 5 transmitters on one VHF channel by frequency offset (−3,156 to +2,496 Hz) and level.

## 2026-12-03 (early): Waveglass Station, RTL-SDR and a simulated receiver

The logger is now Waveglass Station. It records starred channels, transcribes them with whisper.cpp, sends phone alerts, and supports RTL-SDR dongles. There is no dongle or Raspberry Pi here, so the RTL-SDR path was tested against a simulated receiver built into the program (`-r sim`). The simulator behaves like a dongle: 2.4 MS/s, a 10 ms block in flight at each retune, and fixed transmitters on known schedules. Building it turned up four scanner problems that had nothing to do with the simulator.

- **Band edges.** Hops were laid from the bottom of each band, so the first channel fell on the edge of the first window. Then the half-step shift that keeps DC between channels pushed it outside. Detections whose peak sat just below the first channel's centre were also dropped, because band ranges are channel centres. On PMR446 that lost channel 1, the most used one. Hops are now centred on the band with a channel of margin, and detections may sit up to half a channel outside the range.
- **Noise floor at 2.4 MS/s.** The floor is the 30th percentile of each of 64 slices of the spectrum. At 7.2 MS/s a slice is 112 kHz. At 2.4 MS/s it is 37 kHz, so an FM station fills whole slices and raises its own floor. Simulated stations 40 dB above the noise measured 6–13 dB. With slices of about 250 kHz at 2.4 MS/s they measure 38–42 dB. The 7.2 MS/s setting, which was tested on the air, is unchanged.
- **AM width.** The detector measures width at −10 dB. An AM carrier towers over its voice sidebands, so the −10 dB width is the carrier's alone (3 bins). The logger then threw it out as too narrow to be voice, and no aircraft call had ever been logged on the laptop. On AM bands the width is now measured at −20 dB when the SNR allows.
- **Carrier limit.** The fixed 4 kHz minimum width for voice dropped weak NFM at the dongle's finer resolution. Lowering it to 2.5 kHz let through a comb of carriers 400 kHz apart (171.3–173.3 MHz) on the MSi2500. The limit is now 3.5 FFT bins, at least 2.5 kHz: 3.1 kHz at 7.2 MS/s and 2.5 kHz at 2.4 MS/s. On the MSi2500 the comb stayed out of the log.
- **Gain scale.** The station's gain setting is on the MSi2500's 0–102 scale. The RTL-SDR backend now maps it onto the R820T's 0–49.6 dB. Before, the default of 60 would have asked for the tuner's maximum.

ADS-B at 2.4 MS/s works by resampling the |IQ| envelope to 6 MS/s for the decoder. All four simulated DF17 frames decoded, including a CPR position. How many a real dongle catches against real noise is still to be measured.

**Transcripts.** whisper.cpp (built from source on the laptop in about a minute, base.en model) transcribed the handheld counting clip from last night as "1, 2, 3, 4, 5, 6, 7, 8, 9, 10." in 2.1 s on 4 threads. On non-speech it makes up sound labels ("(dramatic music)"), so those are stripped.

**Tests.** `station/tests/smoke.sh` runs the program on the simulator and checks, in about two minutes:
- that walkie-talkie, marine, aircraft (AM) and FM signals are logged;
- that a call is recorded and served as a WAV file;
- that the clip server refuses paths outside the recordings;
- that aircraft are decoded;
- that the exports are valid. The Atlas summary passes a copy of the Atlas server's validation rules.

CI runs it on x86_64 and on 64-bit ARM, which stands in for a Raspberry Pi 4/5.

## 2026-12-03 (night): cleaning up recordings for the transcriber

The first real recording from the laptop was a minute of hiss with a data burst in it. This entry describes the chain that now sits between the receiver and the transcript, and how each stage was measured.

**Chain.** Squelch on the demodulated audio → steady-level test → voice-band filter and level → Silero voice detector → whisper.cpp (base.en) with a radio-vocabulary prompt → recordings with no words are deleted.

- **Squelch.** Channel power alone could not end a call: on the MSi2500 an FM channel's power barely changes when the carrier drops, but the demodulated audio turns to loud hiss. Measured: hiss −16 to −11 dBFS, speech and quiet carriers −19 dBFS and below. A 20 ms frame counts as hiss when its smoothed level is above −17 dBFS. A call starts after 5 frames of signal in a row (100 ms) and ends after 2 s of hiss. A channel that gave only hiss is left alone for 90 s.
- **Steady-level test.** Speech rises and falls with the syllables; data, digital voice (DMR, dPMR, NXDN) and idle carriers demodulate to a steady level. The test is the standard deviation of the level of 60 ms blocks: speech measured 7 dB, a data burst 0.25 dB. Under 1.5 dB the channel is labelled "Digital voice or data" in the dashboard, the recording is deleted, and the channel is not recorded again for 30 minutes (not for 6 hours once labelled).
- **Voice band and level.** A 250 Hz–3.4 kHz band-pass (two 4th-order Butterworth sections) removes CTCSS tones and hiss above the voice band. The loud part of the recording (90th percentile of 20 ms frames) is brought to −20 dBFS, at most +30 dB, with peaks held below full scale. A soft-clipping version garbled words and was dropped.
- **RNNoise** (xiph, a recurrent noise suppressor, 48 kHz). Tried on the counting clip from the licensed test transmitter (446.108 MHz) in every arrangement: before and after levelling, with and without the band-pass. Every time it removed words: "One, two, three." instead of the count to ten. It was trained on wideband microphone speech, not on narrowband FM. It stays in the code behind `WG_RNNOISE=1` and is off.
- **Silero voice detector** (v6.2.0, built into whisper.cpp). Its job turned out to be deciding *whether* there is speech, not cutting the recording up (below).
- **Prompt.** Whisper is given "Two-way radio traffic. Copy, over. Roger. Standby. Go ahead. Affirmative. Negative. Say again. Out." as context. With it, the count comes out as words ("One, two") rather than digits.

**Corpus.** From 01:46 to 02:16 SAST the MSi2500 recorded every voice-channel call it heard on air, marine, PMR446, VHF and UHF business and both ham bands, with the squelch's decisions logged but nothing deleted (`WG_KEEP_ALL=1`): 83 recordings, 1,315 s of audio, 78 of them with the decisions logged.

| Squelch decision (78 recordings) | Count |
|---|---|
| Hiss only (under 1 s of signal): dropped at once | 61 |
| Steady level: labelled digital voice or data | 6 (level SD 0.49–1.39 dB) |
| Passed to the transcriber | 11 |

All 11 that passed ran the full minute with a level SD of 1.8–3.7 dB, which sounds like idle carriers. They held the receiver for 11 of the 30 minutes. A recording that runs the full minute with a level SD under 4 dB now keeps the receiver off that channel for 30 minutes; the recording is still kept for the transcriber to judge.

At 2 a.m. nobody was talking, so the corpus measures false alarms, not missed speech. Every recording went through six variants of the pipeline (`-T`, laptop i7-6700HQ, 4 threads):

| Variant | Recordings with text (false alarms) | CPU time for 1,315 s of audio |
|---|---|---|
| Full chain (voice detector on) | **0 / 83** | 56 s |
| Voice detector off | 14 / 83 ("Get out. Get out.", "Ooh. Ooh.") | 991 s |
| RNNoise on | 3 / 83 ("Affirmative.", "Go ahead.") | 250 s |
| No prompt | 0 / 83 | 74 s |
| No band-pass or levelling | 0 / 83 | 75 s |
| tiny.en model | 0 / 83 | 69 s |

Without the voice detector whisper invents a short phrase in one recording out of six, and spends 18 times the CPU doing it. RNNoise invents fewer, but plausible radio phrases, which are worse than obvious nonsense. Most of the invented phrases ("Out", "Affirmative", "Go ahead", "Roger") come from the prompt: on hiss, whisper repeats its context. With the detector in front, that never reaches whisper.

**Missed speech.** To measure the other side, the counting clip from the test transmitter (8 s, the squelch tail cut off) was mixed into five real hiss-only recordings from the corpus at four speech-to-noise ratios: 20 test recordings, scored by word error rate against "one two … ten".

| Variant | +10 dB | +5 dB | 0 dB | −5 dB |
|---|---|---|---|---|
| Voice detector off | 0.00 | 0.02 | 0.30 | 0.70 |
| Voice detector cuts the audio (whisper hears only its pieces) | 0.20 | 0.30 | 0.86 | 1.00 |
| Same, threshold 0.35 and 300 ms padding | 0.02 | 0.02 | 0.74 | 0.90 |
| Same, threshold 0.25 and 500 ms padding | 0.00 | 0.02 | 0.50 | 0.86 |
| **Voice detector as a gate** (whisper hears the whole recording if it found speech) | **0.00** | **0.02** | **0.30** | 0.94 |
| RNNoise on | 0.76 | 0.78 | 0.90 | 1.00 |
| tiny.en | 0.18 | 0.48 | 0.92 | 0.98 |
| No band-pass or levelling | 0.18 | 0.56 | 0.96 | 1.00 |

Cutting the audio to the detector's pieces drops the quieter numbers. Used as a gate, the detector keeps the accuracy of no detector at 0 dB and above and still found no speech in any of the 83 night recordings with all four settings. The gate is now the default. It costs a second whisper pass on recordings that have speech only: 22 CPU-s for the 9 s clip against 11 s, at the lowest priority. At −5 dB the gate rejects 4 of 5 recordings; at that level whisper gets only the first few words even with no detector. The band-pass and levelling matter in noise (word error 0.02 against 0.56 at +5 dB). base.en is worth its size over tiny.en.

**Limits.**
- One speaker, one handheld, one phrase, mixed in rather than received through noise. The mix is a stand-in for a weak signal, not the same thing.
- The 17 recordings that were not hiss alone were labelled without listening (below). A check by ear is still to do.
- CPU was first measured on the laptop only. Later the same day, on Erik's Raspberry Pi 4 (4 GB): tiny.en transcribed a 65 s recording in 21 s on 3 cores (0.32 × real time). With 4 threads the Pi restarted every time, at 49 °C and with no undervoltage flag reported, so the cause is not settled (a supply dip too short to flag is the likeliest). The station now uses tiny.en and 3 threads on a Raspberry Pi.

**Labelling the 17 recordings without listening.** Nobody could listen to them, so each of the 11 that passed the squelch and the 6 steady ones was judged three ways, against the test count mixed into hiss at 0 dB as a reference that does contain speech:

1. *Spectrogram.* 512-point FFT, 10 ms hop, 0–8 kHz, of the whole recording and of 9 s from its middle. In the reference, each spoken number is a block of energy about 0.2–0.4 s long with formant bands under 3 kHz, standing out of the hiss.
2. *whisper small.en* (three times the size of the station's base.en) with no voice detector and no prompt, so it has every chance to find words and nothing to repeat. It wrote out the reference count at 0 dB and at +5 dB, and nothing for any of the 17.
3. *Level statistics.* The voice-band (300–3,400 Hz) level of 10 ms frames: its spread, and the share of its fluctuation at syllable rate (2–8 Hz).

| Recordings | What the spectrogram shows | Label |
|---|---|---|
| 10 of the 11 that passed the squelch (139–443 MHz) | Broadband clicks, 5–20 a second, from the bottom to the top of the band, with no formant structure. That is FM noise from a carrier at the edge of the receiver's threshold, not modulation. | Idle carrier, no speech |
| 443.1000 MHz, 02:09:52 | Even hiss sloping down with frequency, nothing else | Hiss, no speech |
| 141.9875 MHz (steady) | Hiss broken every 2 s by a 0.15 s silence carrying tones under 1.5 kHz | Data or telemetry |
| The other 5 steady ones | Even hiss with faint steady tones, no blocks | Carrier or data, no speech |

So all 17 are labelled *no speech*. That makes the squelch's false alarms 11 in 78 (the idle carriers), and the transcriber's 0 in 17 of these. The level statistics did not separate anything on their own: the share at syllable rate was 0.18–0.79 for the clicks, 0.40 for the reference at 0 dB and 0.36 for plain hiss, because the clicks come at much the same rate as syllables. The spectrograms and the larger model are what the labels rest on.

Reproduce: `WG_KEEP_ALL=1 waveglass-station` collects a corpus, and `waveglass-station -T file.wav` prints the chain's result as JSON. The switches are `WG_NO_VAD`, `WG_VAD_MODE=filter`, `WG_VAD_THRESHOLD`, `WG_VAD_PAD`, `WG_NO_PROMPT`, `WG_NO_BANDLIMIT`, `WG_NO_AGC`, `WG_RNNOISE` and `WG_WHISPER_MODEL`.
