---
title: "Waveglass Core: an open, clean-room driver and signal-processing stack for the Mirics MSi2500/MSi001 USB receiver, with measurements of a low-cost unit"
author: "Erik Thiart (ORCID [0009-0008-3562-5795](https://orcid.org/0009-0008-3562-5795))"
date: "3 December 2026"
documentclass: article
fontsize: 10pt
geometry: "margin=2.2cm"
mainfont: "TeX Gyre Termes"
monofont: "DejaVu Sans Mono"
monofontoptions: "Scale=0.85"
colorlinks: true
header-includes: |
  \usepackage{caption}
  \captionsetup[table]{font=small,labelformat=empty,justification=raggedright,singlelinecheck=false}
  \renewcommand{\arraystretch}{1.15}
keywords: [software-defined radio, SDR, Mirics MSi2500, MSi001, USB isochronous transfer, libusb, IQ imbalance correction, clock calibration, FM stereo pilot, tuner settling, RDS, ADS-B, transmitter fingerprinting, open-source driver, SoapySDR, speech recognition, voice activity detection]
abstract: |
  The Mirics MSi2500 USB bridge and MSi001 tuner are found in the SDRplay RSP1 and in many low-cost clones, but outside Linux the only full-featured host software for them has been closed or GPL-licensed and largely undocumented in behaviour. This paper describes Waveglass Core (libmsi2500), a new driver for this chipset written from published protocol facts without copying source code, released under the MIT licence, and a portable C signal-processing library built on it. It reports two days of measurements on a single clone receiver (USB ID 1df7:2500) on macOS (Apple M1) and Linux (x86_64). The driver streams at every supported rate up to 12 MS/s with zero sample loss in the hardware test suite on both systems. A 60-minute soak at 8 MS/s through a USB 3.0 hub lost 0.0079 % of samples in 142 single-transfer drops, and the same test with the receiver plugged straight into the host saw one loss event. Measurements cover the receiver's own 24 MHz reference harmonics (30–80 dB above the noise floor), a tone pair at ±9/32 of the sample rate at multiples of 2.048 MS/s, an untunable range between about 250 and 420 MHz caused by the tuner's VCO range, per-band LNA gain steps (24, 7 and about 5 dB), IF filter widths within 10 % of nominal, and synthesizer settling times of 0.07–0.50 ms on average. The tuner's low-IF modes did not move any signal on this board, so DC offset and IQ imbalance are corrected in software instead; blind correction raised image rejection from about 42 dB to about 55 dB and lowered DC offset by about 30 dB. The FM stereo pilot gives a crystal calibration repeatable to about ±0.3 ppm. A settle hold based on the device's sample counter removed every stale sample across 1,185 retunes and raised scanner throughput by a factor of about 1.6 over a fixed 20 ms wait. The signal-processing chain was ported from Swift to C and matched the original with a correlation of 1.000000 and a relative error below 10^−6^. The paper also reports a test with a handheld transmitter, a method for separating transmitters on one channel by carrier offset, and the design of an anonymous crowd-sourced spectrum-occupancy dataset. It also describes an always-on logger that records and transcribes radio calls on the same computer: with a voice detector as a gate in front of whisper.cpp, invented transcripts on 83 recordings without speech fell from 14 to none and CPU time by a factor of 18, with no rise in word error rate on speech at 0 dB speech-to-noise and above. All results come from one unit and an indoor whip antenna, and the limits that follow from that are stated.
---

# 1. Introduction

Low-cost software-defined radio (SDR) receivers have made wideband radio reception available to hobbyists, students and researchers. Most of that activity is built around one chip family, the Realtek RTL2832U with its open host library librtlsdr. A second family, based on the Mirics MSi2500 USB bridge and the MSi001 tuner, covers a wider tuning range (about 0.1 to 2000 MHz), samples at up to 12 MS/s with up to 14 bits, and is sold both as the SDRplay RSP1 and as unbranded clones.

Host software for the Mirics family is less open than for the RTL2832U. The vendor's API for the RSP1 is distributed as a binary. On Linux, the kernel carries V4L2 drivers for the MSi2500 and MSi001. libmirisdr and its descendants provide a userspace library under the GPL. None of these documents the measured behaviour of the hardware in detail, and none was written with macOS, permissive licensing and application-level signal processing in mind together.

This work set out to:

1. write a userspace driver for the MSi2500/MSi001 that runs on macOS and Linux, from protocol facts only, under the MIT licence;
2. measure the behaviour of a real unit: sample integrity, spurs, tuning range, gain, filters, clock error and retuning speed;
3. build the signal processing that applications need (spectrum, demodulation, detection, RDS, Mode S) into the same library, in portable C; and
4. record everything in a dated lab notebook, from which this paper is written.

The driver and library are called Waveglass Core; the library itself is `libmsi2500`. The project also contains a desktop application and an always-on logger (Waveglass Station), which are used here only where they produced a measurement.

Every number in this paper comes from the project's research log (`docs/research/log.md` in the source repository). Where a measurement is open or weak, the paper says so.

# 2. Background and related work

**The hardware.** The MSi2500 is a USB 2.0 high-speed bridge with an ADC, a fractional-N clock synthesizer for the ADC and an isochronous endpoint. The MSi001 is a zero-IF tuner with an LNA, mixers, a baseband gain stage, selectable IF filters and a VCO with band-dependent dividers. Both are configured through 24-bit register writes carried in USB vendor control requests. A 24 MHz crystal is the reference for both the tuner synthesizer and the ADC clock.

**Linux kernel drivers.** The Linux kernel includes the drivers `msi2500.c` (in `drivers/media/usb/msi2500/`) and `msi001.c` (in `drivers/media/tuners/`) by Antti Palosaari (2013–2014, GPL-2.0-or-later). They expose the receiver as a V4L2 SDR device. They were the main public source for the control requests, register initialisation order, ADC synthesizer and sample block layout.

**libmirisdr.** libmirisdr is a userspace library descended from work by M. Slugeň, L. Åsbrink (SM5BSZ) and E. Griffiths (F4EXB). The libmirisdr-5 fork (commit 6392af0, 2026-08-04) was read for the AFC register, the band plan, the front-end register 8 words, the 8-, 10+2- and 12-bit sample formats and the bulk alternate setting. It is GPL-2.0-or-later.

**librtlsdr and SoapySDR.** librtlsdr, the host library for RTL2832U receivers, is the model most hobby SDR software expects: open a device, set frequency, rate and gain, and receive a stream of samples through a callback. SoapySDR is a vendor-neutral C++ API with per-device modules; applications written against it can use any receiver that has a module. Waveglass Core follows the librtlsdr style for its C API and ships a SoapySDR module.

**Clean-room approach.** The GPL sources above were read only for facts: register addresses, bit positions, constants and sequences. No source code, comments or structure were copied. The driver is an independent implementation, which is what allows it to carry the MIT licence. The repository keeps a source list (`docs/research/sources.md`) and a protocol description in which every fact is tagged with its origin: kernel, libmirisdr, or our own measurement.

# 3. System and test setup

## 3.1 Receiver and hosts

| Item | Value |
|---|---|
| Receiver | MSi2500 + MSi001, USB 1df7:2500, bcdDevice 0x0200, no string descriptors. An unbranded clone bought from Banggood, not a genuine SDRplay RSP1. |
| Antenna | The supplied whip, indoors |
| Host 1 | Apple iMac, Apple M1, macOS 27.2.1, libusb 1.0.29, Apple clang 21.0.0 |
| Host 2 | x86_64 laptop (Intel Core i7, 8 threads), Linux |
| USB path (host 1) | Through a Fresco Logic USB 3.0 hub (1d5c:5500/5510) at 480 Mb/s, and later directly through a passive USB-C to USB-A adapter |

The device descriptor shows one interface with four alternate settings: idle, a high-bandwidth isochronous endpoint of 3 × 1024 bytes per microframe (24.576 MB/s), a single 1024-byte isochronous endpoint (8.192 MB/s), and a 512-byte bulk endpoint. No macOS kernel driver binds the device, so libusb can claim it without detaching anything.

## 3.2 Software architecture

Waveglass Core has three layers:

- **A pure core** (`src/core.c`) with the synthesizer maths, the band plan, the gain mapping, the four sample unpackers, the automatic gain controller and the IQ estimator. It does no I/O and is unit tested with more than 6,800 checks under AddressSanitizer and UndefinedBehaviorSanitizer.
- **The USB layer** (`src/msi2500.c`, header `msi2500.h`) on libusb 1.0: device listing and opening, isochronous streaming on a dedicated thread, a state machine with an event callback, a stall watchdog with automatic restart, unplug detection and recovery, hotplug monitoring, and the settle hold described in section 5.6.
- **The signal-processing library** (`msi2500_dsp.h`, prefix `msid_`): spectrum, demodulation, detection, RDS and Mode S on interleaved float I/Q. It does not touch USB, so it works on recordings and on other receivers.

A SoapySDR module exposes the receiver to SoapySDR applications. The public API of both headers was frozen under semantic versioning at release 1.0.0.

## 3.3 Measurement tools

Each experiment used a small command-line tool in `tools/`: `msi_info` (descriptors), `msi_rx` (capture), `msi_psd` (spectra), `msi_fm` (FM demodulation with pilot and click metrics), `msi_glitch` (block-boundary integrity), `msi_settle` (retune transients), `msi_filters` (IF filter shapes), `msi_monitor` (plug events) and `msi_txtest` (a test transmitter). A hardware test suite (`make hwtest`) checks opening, streaming at every format, live parameter changes, start/stop cycles, the watchdog, a long soak and unplugging.

Two signal sources were available without extra equipment: off-air broadcasts, and the receiver's own 24 MHz reference harmonics, which leak into its front end (section 4.3). The harmonics are exact, stable markers every 24 MHz and turned out to be the most useful test signal in this work. A handheld transceiver was used once (section 6.4).

# 4. Driver results

## 4.1 Stream integrity

Each USB block carries a header with a 32-bit sample counter. Logging every header during bring-up showed three effects that a naive driver would report as sample loss:

- The first blocks after a restart carry the previous run's counter (for example `0x072957aa`): stale data in the device FIFO. These had also caused false 0 dBFS peaks when the previous run used another sample format.
- A counter near zero follows, because the start command resets the count.
- Within the next few blocks there is usually one forward jump of 3,900 to 19,680 samples, a start-up transient.

The driver ignores all data until start has been issued, drops blocks until the counter is below 1,000,000, and treats a backward jump as a resync rather than a loss. On macOS a second effect appears when one process stops and restarts a stream: after the first block or two, the counter jumps by almost exactly the queued isochronous time (about 200 ms with 256 ms queued, about 23 ms with 64 ms queued). The likely cause is that the libusb Darwin backend keeps the next scheduled frame number per pipe across cancellation. The driver now delivers samples only after 32 back-to-back blocks and restarts the count if a jump occurs during this warm-up. Back-to-back runs at 2.048, 6, 2.048 and 12 MS/s went from 0.3–2.5 million samples reported lost each to none, at the cost of a start up to about 200 ms later on a restart.

To check that unpacking is clean at block boundaries, `msi_glitch` folded the sample-to-sample step |x[n] − x[n−1]| by position within the 252-sample block over 24 million samples. The profile was flat: 678–690 LSB, a maximum-to-mean ratio of 1.008, and no step above five times the mean.

## 4.2 Throughput and loss

**Buffering on macOS.** With 16 transfers of 8 microframes each (16 ms queued), 6 MS/s lost 7.8 million of 48 million samples (16 %) in 140 gaps. With 32 transfers of 64 microframes (256 ms queued) only the start-up transient was lost. macOS needs much more queued isochronous time than the Linux kernel driver uses (8 URBs of 8 frames).

**Rates and formats.** Table 1 shows 10 s runs at each sample format with no file output.

: Table 1. Throughput by format, 10 s each, 95.8 MHz, macOS, receiver through the hub.

| Rate | Format | Samples | Measured rate | Lost (all at start-up) | USB errors |
|---|---|---|---|---|---|
| 2.048 MS/s | 14-bit | 20 M | 2.044 MS/s | 3,609 (1 gap) | 0 |
| 6.0 MS/s | 14-bit | 60 M | 5.984 MS/s | 7,866 (1 gap) | 0 |
| 8.0 MS/s | 12-bit | 80 M | 7.984 MS/s | 0 | 0 |
| 9.0 MS/s | 10+2-bit | 90 M | 8.979 MS/s | 13,096 (1 gap) | 0 |
| 12.0 MS/s | 8-bit | 120 M | 11.975 MS/s | 0 | 0 |

The measured rate is slightly below nominal because the timer includes start-up and teardown.

**Under host load.** When the macOS host was heavily loaded (load average 30–42), runs at 6–12 MS/s lost whole isochronous transfers with kernel status `0xE000400E` ("not sent"). The previous build failed the same way, so this was environmental. Table 2 shows the mitigation.

: Table 2. Transfers lost per 10 s at 12 MS/s under heavy host load (two runs each).

| USB thread scheduling | Transfer geometry | Transfers lost per 10 s |
|---|---|---|
| default | 64 × 8 ms, 32 queued | 5–10 |
| default | 16 × 2 ms, 128 queued | 5–6 |
| QoS user-interactive | 16 × 2 ms, 128 queued | 3–4 |
| Mach time-constraint (real-time) | 16 × 2 ms, 128 queued | 0–1 |

The driver now runs the USB thread under the real-time policy with 2 ms transfers, so a lost transfer costs 2 ms rather than 8 ms. At load average 30, a 20 s run at 12 MS/s lost one 2 ms transfer (0.01 %).

**Packet fill.** At low load, the residual drops depended on the wire format, and not in the expected direction (Table 3).

: Table 3. Transfers dropped in 3 minutes against wire format, macOS, through the hub.

| Rate | Format | USB packet fill | Transfers dropped |
|---|---|---|---|
| 8 MS/s | 12-bit | about 3 blocks every microframe | 1 |
| 8 MS/s | 8-bit | about 2 blocks, varies | 90 |
| 6 MS/s | 14-bit | about 3 blocks | 3 |
| 6 MS/s | 12-bit | about 2.2 blocks, varies | 6 |
| 2.4 MS/s | 14-bit | about 1.2 blocks, varies | 1 |

The least loaded configuration, 8-bit at 8 MS/s, was by far the worst. Formats whose packet size varies from microframe to microframe drop more than formats that fill all three slots every microframe. The driver's automatic format choice already uses the deepest format for each rate and uses 8-bit only above 9.216 MS/s, where 8-bit packets are full again.

**Soak tests.** Table 4 compares two 60-minute runs at 8 MS/s (12-bit), one through the hub and one with the receiver connected directly.

: Table 4. 60-minute soak at 8 MS/s on macOS.

| | Through Fresco Logic hub | Direct to host |
|---|---|---|
| Samples delivered | 28,798,805,952 | 28,799,240,400 |
| Loss events | 142 | 1 |
| Nature of loss | each one 2 ms transfer (16,128 samples), all "not sent" | one gap of 1,063,108 samples (about 0.13 s) |
| Total loss | 0.0079 % | 0.0037 % |
| USB errors, stalls, restarts | stalls 0, restarts 0 | 0, 0, 0 |
| Resident memory | 8.7–9.4 MB, flat | 7.2–9.4 MB, flat after minute 1 |
| Host load average | about 7 falling to about 2 | 5 to 7.5 |

The steady trickle of single-transfer drops came from the hub. With a direct connection only one loss event remained in the hour, about 66 transfers in a row, consistent with the host scheduler stalling the USB thread briefly under load rather than a link fault. The project's recommendation is to connect directly or through a powered USB 2.0 hub with a transaction translator per port.

**Hardware suite.** On macOS the suite ran 81 checks, all passing: 30 open/close cycles with resident memory change within allocator noise (7,152 to 7,536 kB), 5 s at each of 2.048, 6, 8, 9 and 12 MS/s with 0 % loss, 200 live retune, gain and bandwidth changes at 2.8–6 ms each with no errors, and 25 start/stop cycles. On Linux the same receiver passed 92 of 92 checks with zero sample loss at every rate up to 12 MS/s, and retunes under 2 ms. Through the SoapySDR module the stream ran at full speed at 2.4, 8 and 12 MS/s on Linux, and at 2.39 MS/s (for 2.4) and 7.99 MS/s (for 8) on macOS with no overflows.

**Unplugging.** Pulling the cable mid-stream at 2.048 MS/s on macOS delivered 35.7 million samples with none lost up to the unplug, raised exactly one disconnect event, and left both the process and the device in a usable state. On Linux the unplug was reported once after about 66 million samples with none lost, and a fresh open after replugging streamed cleanly.

**Bulk mode.** The bulk alternate setting never delivered a sample. Each 16 KiB bulk read ended with a macOS transaction timeout (`0xE0004051`), and sweeping alternative values for initialisation registers 0x00, 0x02 and 0x05 did not help. Writing 0x00000d to register 5 wedged the control endpoint until the receiver was replugged, which led to the USB reset recovery now in the open call. Later, selecting bulk mode made the receiver re-enumerate on the test Mac. Release 1.0 refuses bulk mode by default. libmirisdr uses bulk only on Windows, so some firmware variants presumably support it; this unit does not with any sequence tried.

## 4.3 Spurs

**Reference harmonics.** Narrow lines appear at multiples of 24 MHz. Table 5 gives their level at three gains, with the receiver away from the computer.

: Table 5. Tone level at multiples of 24 MHz and some neighbours, 2.048 MS/s, ±600 Hz window, dBFS.

| Frequency | Gain 20 | Gain 50 | Gain 80 | Multiple of 24 MHz |
|---|---|---|---|---|
| 92 MHz | floor | −72.7 | −43.3 | no |
| 96 MHz | −47.6 | −18.5 | 0 (clips) | 4 |
| 100 MHz | floor | −76.6 | −46.6 | no |
| 104 MHz | −95.6 | −70.9 | −39.3 | no |
| 120 MHz | −55.7 | −25.7 | +0.5 (clips) | 5 |
| 144 MHz | −64.1 | −36.8 | −6.8 | 6 |
| 168 MHz | −68.2 | −40.4 | −10.3 | 7 |
| 192 MHz | −68.9 | −48.4 | −18.4 | 8 |
| 216 MHz | −69.8 | −43.0 | −12.9 | 9 |
| 240 MHz | −72.4 | −46.0 | −16.0 | 10 |
| 288 MHz | floor | floor | −65.1 | 12 |
| 336 MHz | floor | −90.2 | −60.6 | 14 |
| 480 MHz | −58.5 | −46.9 | −16.9 | 20 |
| 960 MHz | floor | −86.5 | −56.8 | 40 |

The harmonics are 30–80 dB above the floor and rise one for one with RF gain, so they enter at or before the LNA. The 96 MHz line had the same level next to the computer and away from it, so it is the receiver's own reference. A 104 MHz line that disappeared when the receiver was moved away from the iMac came from the computer. The driver exposes the expected lines through `msi_get_reference_spurs()` so applications can mark or notch them.

**A digital tone pair.** With the front end at gain 0, so that only digital artefacts remain, a tone pair appears at exactly ±9/32 of the sample rate, but only at rates that are multiples of 2.048 MS/s (Table 6). It does not change with gain or tuned frequency, which places it in the ADC clock path, most likely an idle tone of the MSi2500's fractional-N synthesizer. A first model, a beat between 12 times the sample rate and 24 MHz, predicted the 2.048 MS/s line but failed at 1.9, 2.1, 2.2 and 3.2 MS/s and was dropped.

: Table 6. Strongest line at gain 0, by sample rate.

| Rate (MS/s) | Strongest line |
|---|---|
| 2.048 | ±576 kHz, −48.9 dBFS (54 dB above floor) |
| 4.096 | ±1152 kHz, −70.5 dBFS |
| 6.144 | ±1728 kHz, −70.3 dBFS |
| 8.192 | ±2304 kHz, −79.0 dBFS |
| 1.536, 1.92, 2.0, 2.2, 2.304, 2.4, 2.56, 2.88, 3.072, 4.8, 5.76, 6.0 | −86 to −91 dBFS (11–16 dB above floor) |

As a result, the capture tool defaults to 2.4 MS/s rather than 2.048 MS/s, and the spur list includes the pair at affected rates.

## 4.4 Tuning range

The 24 MHz harmonics give a marker every 24 MHz. For each harmonic h up to 1992 MHz, the LO was set to h − 500 kHz (2.048 MS/s, gain 50, 0.5 s), and the strongest line within ±5 kHz of h was measured.

Every marker from 24 to 240 MHz and from 432 to 1992 MHz appeared at 0 Hz error (FFT bin 250 Hz) and 35–80 dB above the floor. Between 264 and 408 MHz no marker appeared. Forcing each band mode and LO divider in turn, and checking real tuning with a move test (shifting the LO by Δ must move the marker by Δ), located the cause in the VCO range. With the L-band ÷2 path, VCO frequencies of 1536, 1584 and 1632 MHz failed to lock and 1680 and 1728 MHz locked. At the top, band 3 ÷16 locked at 3840 MHz and failed at 4224 MHz, VHF ÷32 locked at 3840 MHz and failed at 4608 MHz, and L-band ÷2 locked at 3984 MHz. The VCO therefore locks from about 1.66 GHz to somewhere between 4.0 and 4.2 GHz. Band 3 (÷16) ends near 250 MHz and bands 4/5 (÷4) start near 420 MHz, and no ÷8 path exists.

One trap is worth recording. Forcing bands 4/5 with ÷8 arithmetic produced markers at 0 Hz error, but the move test showed the marker moving twice as far as the LO: the hardware was receiving 2f through ÷4, and the apparent match was a coincidence of the 24 MHz grid. A marker grid alone cannot validate tuning; a move test can.

Reception on the LO's third harmonic (tuning to f/3) does work, with markers at the predicted offset for two LO offsets, but they were only 1–21 dB above a floor raised by everything at the fundamental, against 35–60 dB in normal bands. It was not offered to users. The driver now refuses 250–420 MHz with `MSI_ERR_UNSUPPORTED` rather than delivering noise.

## 4.5 Gain

**LNA step by band.** Stepping the total gain at 600 MHz in 6 dB steps gave 6.0 ± 0.3 dB per step, except that the level fell 11 dB between 18 and 24 dB. The mapping had assumed the LNA reduction is worth 24 dB in every band. Measuring each stage separately (Table 7) showed otherwise.

: Table 7. Measured gain step per stage.

| Band | LNA step, internal markers | LNA step, external line | Mixer step |
|---|---|---|---|
| VHF (72–120 MHz) | 23.1–25.2 dB | | 19.1 dB |
| Band 3 (144–240 MHz) | 15.2–21.7 dB | | 19.3 dB |
| Bands 4/5 (432–936 MHz) | 4.9–8.1 dB | 8.5 / 8.8 dB (948 MHz line from the computer) | 18.5 dB |
| L (984–1992 MHz) | 0.7–4.8 dB | none found | 19.2–19.4 dB |
| AM path (below 50 MHz) | 7.8–19.8 dB (markers) | 0.6–30 dB (unstable HF comb) | 11.5–18.8 dB |

The external 948 MHz line enters through the antenna and agrees with the internal markers, so the small step in bands 4/5 is real and not an artefact of leakage after the LNA. The author recalls these values matching SDRplay's published per-band LNA reductions for the RSP1, but this was not checked against the document. The driver now uses 24, 24, 24, 7 and 5 dB for the five bands, re-splits the gain on band changes and reports the real total. After the fix, 600 MHz climbs 5.9–6.2 dB per step from 24 dB upward. L-band remains approximate (a measured 1.6 dB for the 18 to 24 dB step instead of 6), and the AM path is left at 24 dB until a clean HF signal is available.

**Automatic gain.** The driver measures average and peak level over each 250 ms of delivered samples. The first version read −33 dBFS on a quiet band regardless of gain, with the peak only 4 dB above the average: that was the receiver's DC offset. With the I and Q means removed, the floor at gain 0 reads −49 dBFS, the ADC's own noise. The control law drops 6 dB when the peak passes −3 dBFS, and otherwise moves by half the error, at most 6 dB per step, outside an 8 dB dead band. Raises stop short of pushing peaks past −6 dBFS. On hardware with a −30 dBFS target, it settled at 94.5 MHz (an FM station) at gain 64–68 within 1.5–3 s, at 446.1 MHz (quiet) at 81–87 within 1–4 s, and at 1090 MHz at 78 within about 1.5 s, with no samples lost. Settled gains approached from above and below differ by up to 6 dB because of the dead band. On a band with nothing transmitting it settles where the tuner's own noise reaches the target, which is maximum useful sensitivity.

## 4.6 IF filters

`msi_filters` averaged 600 spectra of the receiver's own noise at 460 MHz (gain 70) for each IF filter. The −3 dB widths were 220, 326 and 656 kHz, and 1.66, 4.84, 5.90 and 6.79 MHz, all within 10 % of nominal; the 8 MHz filter is wider than the 8.064 MS/s capture used. Outside the passband the noise drops to the ADC floor, 43–47 dB down for the narrow filters. In listening tests on three FM stations with automatic gain, the 300 kHz filter let the gain rise by only 2–3 dB compared with 1.536 MHz (63 to 66, 62 to 64 and 52 to 54 dB). With this indoor antenna no transmitter was close enough to overload the ADC, so the narrow filters are a tool for strong-signal environments and not a general improvement.

## 4.7 Retuning and the settle hold

`msi_settle` hops between pairs of frequencies while streaming at 2.048 MS/s, with a 24 MHz harmonic placed at a different offset on each side of the hop. Each 250 µs chunk is classified as old tone, new tone or neither, so the transient is read from the samples themselves without relying on host timing (Table 8, 30 to 80 hops per pair).

: Table 8. Synthesizer transient after a retune.

| Hop | Transient |
|---|---|
| 100 kHz, 900 kHz, 24 MHz within VHF | mean 0.07–0.15 ms, max 0.25 ms |
| 144.2 and 95.8 MHz, both ways (band 3 and VHF, LO divider 16 and 32) | mean 0.32–0.43 ms, max 0.75 ms |
| 432.2 and 143.8 MHz, both ways (bands 4/5 and band 3) | mean 0.39–0.50 ms, max 0.5 ms |

The synthesizer settles 20 to 100 times faster than the 8 ms and 60 ms waits the scanner had used. The real problem is different: after the frequency call returns, the callback still receives 1.0–2.2 ms of samples from the old frequency that were already captured and in flight over USB. A fixed sleep cannot tell those from new ones.

The settle hold uses the device's own sample counter. Device time is count divided by rate. The host time at which a block was captured is device time plus an offset, estimated as the lower envelope of (transfer completion time − device time) and allowed to rise 50 µs per second for clock drift. That envelope can only overestimate capture time, by the smallest USB latency seen. During a retune, blocks are dropped; after it, blocks are dropped until their capture time passes the end of the call plus a margin. The call also waits for any delivery already in progress, so no sample from before the call reaches the callback after it returns.

Margins of 0.5 ms within a band and 2 ms across bands let old samples through on 4 of about 770 hops, because the envelope can sit up to about 2 ms late on macOS. With 2.5 ms within a band and 3 ms across bands, 1,185 hops in five runs had no old or unsettled sample after the call. Each hop costs about 5 ms of samples including those in flight. In the desktop application, a 25 s scan of the same six bands completed 46 sweeps with the hold against 28 with a fixed 20 ms hold, a factor of about 1.6, and found the same signals.

A retune within a band previously rewrote all nine registers. Skipping the front-end switches, the tuner mode/filter word and the gain when unchanged leaves two strobes and three synthesizer words, and the mean call time fell from 1.12 ms to 0.73 ms over 80 hops with correct tuning on every hop.

## 4.8 Idle power and plug events

The tuner is now put in standby whenever a handle is not streaming. Over 25 start/stop cycles, first samples arrived 227 ms after start with standby and 228 ms without, so waking costs nothing measurable. The current saved is unknown: it needs a USB power meter, and the operating system reports only the declared 500 mA. A hotplug monitor built on libusb (with a polling fallback) reported a manual unplug and replug ten seconds apart as they happened, with the new USB address.

# 5. Signal-processing results

## 5.1 Low-IF modes: a negative result

The MSi001 selects its IF in tuner register 0 bits 13:12: zero IF (used by the driver), 450 kHz, 1.62 MHz or 2.048 MHz. Low-IF operation would move the DC offset and IQ image away from the wanted signal. 94.5 MHz was captured at 6 MS/s in each mode (Table 9).

: Table 9. IF mode against spur position, image and DC offset.

| IF mode | 96 MHz reference line | Its mirror at 93 MHz | Floor (dBFS/bin) | DC offset I / Q (full scale) |
|---|---|---|---|---|
| zero IF | +1500 kHz, −25.9 dBFS | −57.5 dBFS | −83.9 | −0.003 / −0.003 |
| 450 kHz | +1500 kHz, −26.1 | −56.3 | −83.9 | +0.005 / −0.012 |
| 1.62 MHz | +1500 kHz, −30.5 | −58.3 | −84.1 | +0.020 / −0.038 |
| 2.048 MHz | +1500 kHz, −39.5 | −58.2 | −84.4 | +0.015 / −0.055 |

No signal moved, so the MSi2500 is not mixing an IF down on this board; the low-IF settings only tilt the IF filter, cutting the upper part of the band by up to 15 dB. The DC offset grew ten- to twentyfold. Low-IF would need ADC-side configuration that was not found. The driver instead uses zero IF with software correction and offset tuning.

## 5.2 Blind DC and IQ-imbalance correction

In every IF mode the 96 MHz line has a mirror at the opposite offset 31.6 dB down, and an earlier capture showed about 40 dB of image rejection at another offset. A strong FM station can therefore leave a ghost that a scanner would log as a real signal.

The correction (`msi_set_iq_correction`) accumulates the means and powers of I and Q and their cross-correlation over windows of 262,144 samples. From these it derives a DC offset and an orthogonalisation of Q against I, smooths the estimate with weight 0.8 on the previous value, and applies it to every sample before delivery. In a unit test with a tone in noise, a 6 % gain error, a 4° phase error and DC, image rejection rose from below 32 dB to above 55 dB. On hardware (Table 10, 6 MS/s, gain 50, 2 s captures), the 96 MHz line was measured against its mirror at 2·LO − 96 MHz.

: Table 10. Image rejection on hardware.

| LO | Offset of line | Rejection, raw | Rejection, corrected |
|---|---|---|---|
| 94.9 MHz | +1.1 MHz | 41.6 dB | 55.1 dB |
| 95.3 MHz | +0.7 MHz | 41.7 dB | 55.6 dB |
| 94.5 MHz | +1.5 MHz | 32.8 dB | 35.9 dB |

Where the measurement is clean the gain is about 14 dB. The 94.5 MHz case is unresolved: the mirror bin at 93.0 MHz drifts between runs (−57.5 to −60.5 dBFS raw), so a weak real signal there probably masks the image, and frequency-dependent imbalance near the filter edge, which a single-tap correction cannot remove, may also play a part. The DC offset fell from about 0.008 to 0.0002 of full scale, about 30 dB. NEON implementations of the statistics and correction run 4 and 2.3 times faster than the scalar code on Apple Silicon.

## 5.3 Clock calibration from the FM stereo pilot

The 19 kHz stereo pilot is locked to an accurate reference at a well-run transmitter. If the ADC clock is fast by ε, the pilot reads 19 kHz × (1 − ε). `msi_fm` fits a line to the unwrapped pilot phase over 10 ms blocks (Table 11).

: Table 11. Pilot-based clock measurement, 104.9 MHz.

| Run | Correction applied | Pilot reads | Clock error |
|---|---|---|---|
| 1 | 0 | 18,999.9751 Hz | +1.31 ppm |
| 2 | 0 | 18,999.9734 Hz | +1.40 ppm |
| 3 | +1.35 ppm | 19,000.0059 Hz | −0.31 ppm (residual) |
| 4 | −5.00 ppm | 18,999.8847 Hz | +6.07 ppm (expected +6.35) |

The crystal was +1.35 ppm, repeatable to about ±0.3 ppm over 20 s. The FM carrier offset moved by 655 Hz between runs 3 and 4, against 667 Hz predicted from 6.35 ppm at 104.9 MHz, confirming that one ppm figure corrects both tuning and sample rate, as the shared 24 MHz reference implies.

The desktop application implements the same method while the user listens to wide FM and applies the result after 15 s. On the next day, with the station 300 kHz off the LO, it agreed with `msi_fm` within the method's ±0.3 ppm; after applying its own result of +0.88 ppm the residual was +0.04 ppm. The crystal read about +0.9 to +1.05 ppm that day against +1.35 ppm the day before, and 1.8 ppm on the Linux laptop later, a spread consistent with crystal temperature and transmitter tolerance.

Not every pilot can be trusted. The station on 94.5 MHz has a strong pilot (24–26 dB above its neighbours) but reads +36 to +37 ppm with both tools, and its phase wanders 0.9–1.5 rad from a straight line, against 0.07–0.09 rad for 104.9 MHz. Its stereo encoder is evidently not locked to an accurate reference. The application therefore rejects fits with an rms phase residual above 0.6 rad and pilots less than 15 dB above their neighbours, ignores changes below 0.3 ppm, and applies a change over 3 ppm only when a second station agrees within 1 ppm. Measuring with the station on the LO gave −132 ppm, because the carrier sits on the DC spike; the LO must be offset.

## 5.4 FM reception: placement against software

The first FM recordings had audible static. With the carrier about 11 dB above the noise, near the usual FM threshold, the receiver produced 1,300–1,800 threshold clicks per second (instantaneous deviation above 100 kHz). Two metrics were used: pilot-to-noise, which compares the 19 kHz pilot with the empty 16–18.5 kHz guard band, and the click rate.

A gain sweep from 30 to 102 dB left pilot-to-noise flat within about ±1 dB (15.2–17.6 dB), so the noise enters with the signal, before the gain stages, and more gain cannot remove it. A sweep of 13 values of the front-end register 8 changed nothing that mattered at VHF.

The demodulator was improved on a fixed capture: a two-stage decimator with a 151-tap channel filter (transition band about 20 kHz instead of about 130 kHz), an 80 kHz channel cutoff, and click suppression. Together these gave +2.9 dB pilot-to-noise and 56 % fewer clicks than a wide filter. Moving the receiver away from the iMac and its hub had a larger effect (Table 12).

: Table 12. Effect of receiver placement, 104.9 MHz, same antenna and decoder.

| | Station above floor | 104.000 MHz spur | Pilot-to-noise | Clicks per second |
|---|---|---|---|---|
| Next to the iMac | 16.6 dB | −47.6 dBFS | 21.7 dB | 1,664 |
| Moved away | 23.3 dB | not detected | 31.0 dB | 31 |

Placement was worth about 9 dB, which no software change recovered. A further decoder step added fade-aware click blanking (on large deviation or on carrier amplitude below a quarter of its 10 ms average, ±3 samples around each event) and a constant-modulus (CMA) equaliser at 480 kHz. A 15-tap equaliser with step size 5 × 10^−4^ kept pilot-to-noise at 30.9 dB and lowered clicks from 31 to 22 per second on the same capture, against 34 per second for a plain wide-filter decoder. From the first clip to this point the click rate fell from about 1,800 to 22 per second.

Click rate on identical settings varied from 31 to 80 per second between captures, so only comparisons on the same capture are meaningful. Clicks were four times more likely while the station swung to the low side of the channel, where the carrier amplitude was about 3.6 dB lower, but shifting the channel filter did not help, so the cause was not an adjacent signal.

## 5.5 Porting the chain from Swift to C

The desktop application originally carried its own Swift signal chain. It was moved into the driver library as portable C (`msi2500_dsp.h`) so that every program built on the driver gets it. Accelerate handles the FFT, FIR decimation and magnitudes on Apple platforms; elsewhere a radix-2 FFT and a NEON or four-accumulator dot product are used. Each object keeps its own state, so processing in blocks of any size gives the same output as one block.

Three 10 s FM captures (104.6 MHz centre, 2.4 MS/s, station at +300 kHz) were run through both chains and the 48 kHz audio compared sample by sample (Table 13).

: Table 13. Swift chain against C chain.

| Capture | Correlation | Relative error | RDS (both chains identical) |
|---|---|---|---|
| fm1049 | 1.000000 | 7.4 × 10^−7^ | 1 group, 37 block errors |
| fm2 | 1.000000 | 7.5 × 10^−7^ | 26 groups, 195 errors, PI A4A9 |
| moved | 1.000000 | 1.5 × 10^−7^ | 112 groups, 8 errors, PS "HEART FM" |

The differences are float rounding, and RDS matched group for group. Writing unit tests for the port exposed two faults in the original detector. A signal around 100 bins wide filled most of a 128-bin noise-floor sub-band, so the 30th percentile landed on the signal, which then sat only 8–10 dB above its own floor and split into two overlapping detections. A related fault took the peak from the run rather than the −10 dB extent, reporting it 46 bins off and 1.8 dB low. The C version merges overlapping extents and re-measures the extent around the true peak. Narrow signals, the majority of scanner hits, are unaffected.

Measured cost on one core of the M1, as a fraction of real time: wide FM 1.1 % at 2.4 MS/s and 4.1 % at 12 MS/s, narrow FM 3.6 % at 12 MS/s, AM or SSB 2.3 % at 7.2 MS/s. A 4,096-point spectrum frame takes 20 µs, and detection over 16,384 bins 0.56 ms. The test suite has 76 checks under AddressSanitizer and UBSan, including an RDS round trip (groups built, modulated as differential biphase BPSK on 57 kHz and decoded back to PI, station name and programme type) and Mode S CRC, repair and rejection.

**Mode S / ADS-B status.** The Mode S finder passes its 12 checks on published messages and 40 synthetic replies in noise. No aircraft reply was received off air in any of the logged attempts (5 s at three gains on macOS, 20 s on Linux) with the indoor antenna, so off-air ADS-B performance is not claimed here.

# 6. Applications

## 6.1 Off-air verification

The first verified reception was a stereo FM broadcast at 104.9 MHz: in a 10 s capture at 2.4 MS/s, the 19 kHz pilot stood at −32.0 dB against −82.0 dB at 17.5 kHz and −87.4 dB at 20.5 kHz, confirming tuner programming, band switching, ADC clock, 14-bit unpacking and isochronous streaming end to end. Carrier offsets of four stations were within ±1 kHz (≤ 10 ppm at 100 MHz). On Linux, a station at 93.0 MHz played in stereo with RDS decoded, and the scanner found eight stations between 88 and 96 MHz. Below 30 MHz, with the indoor whip, only an interference comb on 100 kHz multiples and clock-like lines at 14.336, 18.432 and 22.528 MHz were visible over a floor of −62 to −72 dBFS/bin; the AM path tunes correctly, but HF needs an outdoor antenna.

## 6.2 Telling transmitters apart by carrier offset

Many radios share a voice channel. Their crystals differ by a few hundred hertz, so the carrier offset from channel centre acts as an identifier that a scanner can measure without demodulating. The scanner (7.2 MS/s, 8,192-point FFT, 879 Hz bins, 16 averages, about 18 ms per frequency) takes the power-weighted centroid over each signal's −10 dB extent, which resolves the centre to a fraction of a bin. Each measurement joins the nearest known transmitter on that channel within max(220 Hz, 1.5 σ) of its offset. Level is used only to separate radios whose offsets agree, and only against an established steady station (σ below 3 dB over at least 10 samples), because a handheld's level swings 15–20 dB between calls. Statistics are exponentially weighted over about 40 samples to follow crystal drift. A level spread below 3 dB marks a fixed station, above 5.5 dB a mobile one.

In a synthetic three-week test (a base at +320 Hz, a handheld at −450 Hz with 7 dB level spread, and a one-off at +1,200 Hz, with 90 Hz measurement noise) both regulars were found with offsets within 15 Hz, types and call counts (84 and 42) were exact, and the one-off was kept apart. An earlier version used a joint offset-and-level distance and split the handheld into four transmitters, which is why level is secondary. On air, the logger separated five transmitters on one VHF channel by offset (−3,156 to +2,496 Hz) and level within ten minutes; there was no ground truth for that channel.

The method has clear limits. The receiver's own error shifts all offsets on a channel equally, so offsets are comparable only within one channel and one receiver. Two radios whose crystals agree within about 200 Hz at similar strength cannot be separated. FM voice moves the centroid, with a spread of roughly 80–100 Hz on short hops.

## 6.3 Always-on logging and voice transcription

Waveglass Station is a Linux logger built on the C library: the scanner, an activity log, transmitter fingerprints, RDS names, ADS-B in time slots and a web dashboard. On the laptop it swept six bands (19 hops) in 0.8 s with no lost samples, using about 60 % of one core, and named five FM stations from RDS within ten minutes. It also supports RTL2832U dongles, so far tested only against a simulated receiver built into the program.

The station records calls on chosen channels and transcribes them on the same computer with whisper.cpp. The first real recording was a minute of hiss with a data burst in it, so most of the work went into deciding what should reach the transcriber at all. The chain is: a squelch on the demodulated audio, a steady-level test, a voice-band filter and level, the Silero voice detector, then whisper.cpp (base.en) with a short radio-vocabulary prompt. Recordings with no words are deleted.

- **Squelch.** Channel power could not end a call on this receiver: when the carrier drops, the FM channel's power barely changes, but the demodulated audio turns to loud hiss (−16 to −11 dBFS, against −19 dBFS and below for speech and quiet carriers). A 20 ms frame counts as hiss when its smoothed level is above −17 dBFS. A call starts after 100 ms of signal and ends after 2 s of hiss.
- **Steady-level test.** Speech rises and falls with the syllables, while data, digital voice and idle carriers demodulate to a steady level. The standard deviation of the level of 60 ms blocks was 7 dB for speech and 0.25 dB for a data burst. Under 1.5 dB the channel is labelled digital voice or data and the recording is dropped.
- **Voice band and level.** A 250 Hz–3.4 kHz band-pass (two fourth-order Butterworth sections) removes CTCSS tones and hiss above the voice band, and the loud part of the recording is brought to −20 dBFS, at most +30 dB.
- **Voice detector as a gate.** Silero (v6.2.0, as built into whisper.cpp) decides whether a recording has speech. If it does, whisper hears the whole recording, not the detector's pieces.

**False alarms.** For 30 minutes after 01:46 local time the station recorded every voice-channel call it heard on the air, marine, PMR446, VHF and UHF business and both amateur bands, and kept everything: 83 recordings, 1,315 s of audio. The squelch dropped 61 of the 78 with logged decisions as hiss, labelled 6 as steady, and passed 11. Nobody was talking at that hour. All 17 that were not plain hiss were checked by spectrogram and by a three-times-larger model (small.en, no detector, no prompt), which wrote out a reference count mixed into hiss at 0 dB and nothing for any of the 17: ten were idle carriers at the edge of the receiver's threshold, one was hiss, six were carriers or data. Every recording was then run through variants of the chain on the laptop (i7-6700HQ, 4 threads; Table 14).

: Table 14. Transcripts produced from 83 recordings with no speech.

| Variant | Recordings with text | CPU time for 1,315 s of audio |
|---|---|---|
| Full chain (detector on) | **0 / 83** | 56 s |
| Detector off | 14 / 83 | 991 s |
| RNNoise on | 3 / 83 | 250 s |
| No prompt | 0 / 83 | 74 s |
| No band-pass or levelling | 0 / 83 | 75 s |
| tiny.en model | 0 / 83 | 69 s |

Without the detector, whisper invented a short phrase in about one recording in six ("Get out. Get out.") and spent 18 times the CPU doing it. Most invented phrases echoed the prompt ("Out", "Roger", "Go ahead"): on hiss, whisper repeats its context. RNNoise, a recurrent noise suppressor trained on wideband microphone speech, produced fewer but more plausible phrases ("Affirmative."), which are worse than obvious nonsense.

**Missed speech.** An 8 s clip of the handheld transmitter (section 6.4) counting from one to ten was mixed into five real hiss-only recordings at four speech-to-noise ratios and scored by word error rate (Table 15).

: Table 15. Word error rate, 5 recordings per ratio.

| Variant | +10 dB | +5 dB | 0 dB | −5 dB |
|---|---|---|---|---|
| Detector off | 0.00 | 0.02 | 0.30 | 0.70 |
| Detector cuts the audio | 0.20 | 0.30 | 0.86 | 1.00 |
| Same, threshold 0.25, 500 ms padding | 0.00 | 0.02 | 0.50 | 0.86 |
| **Detector as a gate** | **0.00** | **0.02** | **0.30** | 0.94 |
| RNNoise on | 0.76 | 0.78 | 0.90 | 1.00 |
| tiny.en | 0.18 | 0.48 | 0.92 | 0.98 |
| No band-pass or levelling | 0.18 | 0.56 | 0.96 | 1.00 |

Cutting the audio to the detector's speech segments dropped the quieter numbers. As a gate, the detector matched the accuracy of no detector at 0 dB and above, and still let none of the 83 night recordings through. At −5 dB it rejected 4 of 5 recordings, where whisper gets only the first few words even without it. The band-pass and levelling matter in noise (0.02 against 0.56 at +5 dB), and RNNoise removed words in every arrangement tried, so it is off. The gate costs a second whisper pass on recordings that contain speech.

**Raspberry Pi.** On a Raspberry Pi 4 (4 GB), tiny.en transcribed a 65 s recording in 21 s on 3 cores, 0.32 times real time. With 4 threads the Pi restarted every time, at 49 °C and with no undervoltage flag, so the cause is not settled; a supply dip too short to flag is the likeliest. The station uses tiny.en and 3 threads on a Pi.

These results have clear limits: one speaker, one handheld and one phrase, mixed in rather than received through real fading, and a false-alarm corpus from one half-hour at night.

## 6.4 A known test transmitter

A handheld UHF/VHF transceiver at 1 W, 2–3 m from the receiver, was keyed on one UHF and one VHF channel. The test tool listened at 2.4 MS/s, 200 kHz above the channel, at fixed gain 20.

- The detector found the carrier in every 100 ms block while keyed: −2,024 ± 2 Hz from the UHF channel (SNR 52–54 dB, width 586 Hz unmodulated) and −368 ± 3 Hz from the VHF channel, or −4.5 and −2.7 ppm. The two disagree, so most of the error is the handheld's own.
- A squelch 10 dB above the −90 dBFS channel noise opened within one block of each key-up and closed within one block after.
- The narrow-FM audio carried the 2 kHz offset as a constant level of −0.285 of full scale. This led to a 300 Hz fourth-order Butterworth high-pass in the narrow-FM chain, which also removes CTCSS tones.
- On UHF, gain requests from 18 to 60 dB raised the carrier 43.5 dB for 42 dB requested, in steps of 5.2–7.2 dB; the two largest steps fall where the mapping switches stages. Requests of 0–12 dB gave 17 dB, the lowest gain reachable in that band. On VHF the response did not follow the requested gain at all, because 1 W at 2 m overloads the VHF front end; this is a limit of the setup, not a result about the mapping.

## 6.5 Design of a crowd-sourced occupancy dataset

The logger can export an anonymous summary intended for a shared spectrum-occupancy map (Waveglass Atlas) and a research dataset. The schema (`wavedesk.spectrum-summary/1` in release 1.0) holds, for a contributor and a grid-square locator:

- per band, the seconds observed and the seconds busy in each of the 168 UTC hours of the week;
- per channel heard at least three times, its frequency, mode, on-air seconds per UTC hour of the week and transmission count;
- per established transmitter on that channel, its offset rounded to 50 Hz, level, fixed or mobile type, days heard, on-air seconds and transmissions;
- FM stations by frequency and SNR, the observation period and scanned seconds, and the receiver hardware and antenna.

The tabular form has one row per channel per UTC hour of the week: contributor, grid, band, frequency, mode, hour of week, observed seconds and on-air seconds. No timestamps of individual transmissions, recordings or decoded names are included, and channels heard fewer than three times are left out. No data has been collected or published under this design yet; it is described here so that future data can be cited against it.

# 7. Limitations

- **One unit.** All measurements come from one receiver, an unbranded clone bought from Banggood. Clones of this design vary, and spur levels, crystal error, filter shapes and LNA steps may differ on other units.
- **Antenna and environment.** Only the supplied whip was used, indoors. FM results were limited by signal strength. HF, L-band and ADS-B were not verified on real off-air signals, and the LNA steps for the AM path and L-band are approximate.
- **No laboratory instruments.** There was no signal generator, spectrum analyser or power meter. Tests relied on the receiver's own harmonics, broadcast signals and one handheld transmitter. The 94.5 MHz image-rejection case and the idle current saving remain open for that reason.
- **Few hosts.** macOS on Apple M1 and Linux on one x86_64 laptop, with the logger also on a Raspberry Pi 4. Windows is untested.
- **Short campaign.** The measurements span three days. Long-term crystal drift, temperature dependence and long-running logger behaviour have not been characterised.
- **Bulk mode** could not be made to work, and the reason is unknown.

# 8. Future work

- Validate HF, L-band and ADS-B with an outdoor antenna, and refine the LNA tables for the AM path and L-band with clean external signals.
- Repeat the image-rejection and filter measurements with a signal generator, and consider a multi-tap IQ correction for frequency-dependent imbalance.
- Measure further units, including a genuine SDRplay RSP1, to separate design properties from unit properties.
- Measure the computer's radiated interference against distance, and the effect of shielding on the reference harmonics.
- Validate transmitter fingerprinting against stations of known identity, for example a coast station against vessel traffic on the same marine channel.
- Collect and publish occupancy data under the dataset design in section 6.5.
- Test the logger's RTL2832U support on a real dongle, and measure how many ADS-B frames it catches against real noise.
- Measure missed speech on real weak signals instead of mixed-in clips, with more speakers and radios.

# 9. Conclusion

A clean-room, permissively licensed driver for the MSi2500/MSi001 runs at full rate on macOS and Linux with sample loss measured and explained down to individual USB transfers. Two days of measurement on one unit produced several results that are useful to anyone using this chipset: the receiver's own 24 MHz harmonics as free calibration markers, the 9/32-rate tone at multiples of 2.048 MS/s, the 250–420 MHz gap and its cause, the per-band LNA steps, sub-millisecond synthesizer settling, the failure of low-IF modes on this board, and the size of the gains from software IQ correction and from receiver placement. The signal-processing library makes these results usable in applications, and the research log from which this paper is drawn is kept with the source so that each figure can be traced and repeated.

# Software and data availability

- Waveglass Core (libmsi2500) release 1.0.1, MIT licence, copyright Erik Thiart. Source repository: https://github.com/ErikThiart/waveglass-core.
- Waveglass Station, the logger in section 6.3, MIT licence: https://github.com/ErikThiart/waveglass-station.
- This paper: https://doi.org/10.5281/zenodo.24787758.
- The research log, protocol notes and source list are in `docs/research/` of the repository. Raw captures are not published with this version.

# References

1. A. Palosaari, Linux kernel `drivers/media/usb/msi2500/msi2500.c`, Mirics MSi2500 V4L2 SDR driver, 2013. GPL-2.0-or-later.
2. A. Palosaari, Linux kernel `drivers/media/tuners/msi001.c`, Mirics MSi001 tuner driver, 2013–2014. GPL-2.0-or-later.
3. libmirisdr-5, https://github.com/ericek111/libmirisdr-5, commit 6392af0 (2026-08-04), derived from libmirisdr by M. Slugeň, L. Åsbrink (SM5BSZ) and E. Griffiths (F4EXB). GPL-2.0-or-later.
4. Osmocom, librtlsdr (rtl-sdr), host library for RTL2832U-based receivers.
5. Pothosware, SoapySDR, vendor-neutral SDR support library.
6. libusb project, libusb 1.0, cross-platform USB user-space library.
7. E. Thiart, Waveglass Core research log, `docs/research/log.md`, entries of 1–3 December 2026.
8. G. Gerganov et al., whisper.cpp, C/C++ port of OpenAI's Whisper speech recognition model, https://github.com/ggml-org/whisper.cpp.
9. Silero Team, Silero VAD, pre-trained voice activity detector, https://github.com/snakers4/silero-vad.
10. J.-M. Valin, "A hybrid DSP/deep learning approach to real-time full-band speech enhancement" (RNNoise), IEEE MMSP, 2018.
