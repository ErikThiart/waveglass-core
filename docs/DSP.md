# libmsi2500 DSP reference

`include/msi2500_dsp.h` is the signal processing that turns raw I/Q into something useful. It is part of the same library (`libmsi2500`), written in portable C. On Apple platforms it uses Accelerate (vDSP) for the FFT, the FIR filters and the magnitudes, and on ARM it uses NEON for the filter dot products. Nothing in it touches USB, so it works on I/Q from any source: a live msi2500 stream, a recording, or another SDR.

| Object | What it does |
|---|---|
| `msid_spectrum` | Smoothed or averaged power spectrum in dBFS, DC in the middle, plus an envelope measure for telling modulations apart |
| `msid_demod` | Tunes, filters and demodulates one channel to 48 kHz audio (wide FM, narrow FM, AM, USB, LSB), with squelch and the FM multiplex for RDS |
| `msid_detect` | Finds signals in a spectrum: local noise floor, runs above it, −10 dB bandwidth, sub-bin centre frequency and SNR |
| `msid_rds` | RDS from FM broadcasts: station name, radio text, programme type |
| `msid_modes` | Mode S / ADS-B replies at 1090 MHz, with CRC and single-bit repair |

## Conventions

- **Samples** are interleaved float, `I0 Q0 I1 Q1 …`, with full scale ±1.0 (the CF32 convention). The driver delivers int16, so divide by 32768.
- **Levels** are dBFS relative to that full scale. A full-scale complex tone reads 0 dB in the spectrum and as channel power.
- **Threads.** Every object is single-threaded. Use one per thread, or put a lock around it. The objects share no global state, apart from read-only tables built on first use.
- **Memory.** Objects grow their scratch buffers on the first calls and then stop allocating. `msid_detect` allocates a little per call.

## Listening

```c
#include <msi2500.h>
#include <msi2500_dsp.h>

#define RATE 2400000.0

static msid_demod *demod;
static float iq[2 * 65536], audio[4096];

static void on_iq(const int16_t *s, size_t n, void *ctx)
{
    (void)ctx;
    for (size_t k = 0; k < 2 * n; k++) iq[k] = s[k] / 32768.0f;   /* n <= 65536 here */
    size_t got = msid_demod_process(demod, iq, n, audio, 4096);
    /* play `got` samples of 48 kHz mono audio */
}

int main(void)
{
    msi_dev *dev;
    msi_open(&dev, 0);
    msi_set_sample_rate(dev, RATE);
    msi_set_frequency(dev, 104600000);       /* centre */
    msi_set_agc(dev, 1, -30);               /* automatic gain, -30 dBFS average */

    demod = msid_demod_new(RATE);            /* any multiple of 480 kHz */
    msid_demod_set_mode(demod, MSID_WFM, 0); /* 0 = default bandwidth for the mode */
    msid_demod_set_offset(demod, 300000);    /* station at 104.9 MHz */
    msi_start_rx(dev, on_iq, NULL);
    /* ... */
}
```

The chain inside `msid_demod`:

1. Slow DC removal (a tracking mean with a time constant of about 100k samples; `msid_demod_set_dc_removal` turns it off).
2. A numerically controlled oscillator shifts the channel to 0 Hz. It uses a 4096-step rotation table and keeps the phase in double precision, so it stays exact over hours.
3. Decimate to 480 kHz (an 8·D+1 tap low-pass at 200 kHz), then by 2 to 240 kHz (151 taps). For wide FM the second filter is the channel filter (cutoff bandwidth/2), and for the other modes it is a 90 kHz anti-alias filter.
4. Then, by mode:
   - **WFM**: quadrature discriminator at 240 kHz (±1 = ±120 kHz deviation, kept as the MPX for `msid_demod_mpx`), then a 15 kHz low-pass decimating by 5 to 48 kHz, 50 µs de-emphasis (75 µs for the Americas: `msid_demod_set_deemphasis`), and a gain of 1.6 so 75 kHz deviation is near full scale.
   - **NFM**: channel filter (241 taps, bandwidth/2), decimate by 5 to 48 kHz, discriminator scaled so 5 kHz deviation is ±1, and 300 µs de-emphasis.
   - **AM**: channel filter, then the envelope |z|, a DC block (pole 0.995) and AGC.
   - **USB/LSB**: shift the sideband so it straddles 0 Hz, filter ±bandwidth/2, decimate, shift back, and take the real part. Then AGC.
5. Channel power (dBFS) is measured on the filtered channel. When it is below the squelch level the audio is silence. Otherwise it is scaled by the volume and clipped to ±1.

Bandwidth ranges (Hz): WFM 120k–220k (default 180k), NFM 5k–25k (12.5k), AM 3k–20k (10k), SSB 1.5k–4k (2.8k).

### RDS

```c
msid_rds *rds = msid_rds_new();
/* after each msid_demod_process in WFM mode: */
size_t n;
const float *mpx = msid_demod_mpx(demod, &n);
msid_rds_process(rds, mpx, n);

msid_rds_info_t info;
msid_rds_info(rds, &info);
if (info.has_station_name) printf("%s  %s\n", info.station_name, info.has_radio_text ? info.radio_text : "");
```

Text is UTF-8. A station-name or radio-text segment is only taken once it has arrived twice with the same content: on a weak station, error correction sometimes "fixes" a block wrongly. Call `msid_rds_reset` when you change station.

## Looking at the band

```c
msid_spectrum *s = msid_spectrum_new(4096);
msid_spectrum_set_averaging(s, 0.6f);   /* exponential smoothing in dB, 0..0.99 */
msid_spectrum_set_dc_removal(s, 1);     /* hide the DC spike */
float db[4096];
msid_spectrum_process(s, iq, db);       /* iq holds 4096 complex samples */
```

`msid_spectrum_average` is the scanner's version: it averages several frames in linear power, with no smoothing between calls. Noise averages down and signals stay.

## Finding signals

```c
float db[8192], floor_db[8192];
msid_spectrum_average(s, frames, 16, db);   /* 16 frames of 8192 */

msid_detect_params_t p = {
    .bin_hz = 7.2e6 / 8192,
    .lo_bin = 900, .hi_bin = 8192 - 900,     /* skip the filter roll-off */
    .dc_guard_bins = 23,                     /* ±20 kHz around the centre */
    .threshold_db = 12,
};
msid_signal_t sig[64];
int n = msid_detect(db, 8192, &p, floor_db, sig, 64);
for (int i = 0; i < n; i++) {
    double f = centre + (sig[i].centre_bin - 4096) * p.bin_hz;
    printf("%.4f MHz  %.0f Hz wide  SNR %.1f dB\n", f / 1e6, sig[i].bandwidth_hz, sig[i].snr_db);
}
```

How it works:

- **Noise floor**: the spectrum is split into 64 sub-bands, the 30th percentile of each is taken, and the values are interpolated between sub-band centres. This follows the receiver's filter shape and slow tilts, and ignores signals that fill less than 70% of a sub-band.
- **Clutter guard**: when one spectrum holds more than 12 separate runs above the threshold, it is a noisy patch (often the computer's own interference), and the threshold is raised by 6 dB (`clutter_extra_db`).
- **Detection**: runs of bins above floor + threshold, allowing gaps of up to 3 bins. For each run, the extent is the −10 dB region around its peak. If that region contains a higher bin than the run did, the peak moves there and the extent is measured again. Overlapping detections are merged, keeping the stronger. Without this, one wide signal that lifts its own floor estimate is reported twice.
- **Centre**: the power-weighted centroid over the extent, in fractional bins. It is good to about a tenth of a bin, which is enough to see a radio's crystal error.
- **Channel SNR**: summed signal power over summed floor across the extent. It is steadier than the peak SNR for voice.

`msid_spectrum_envelope_cv(s, lo, hi)` measures how much the amplitude of the signal in bins lo..hi varied over the last frame: the standard deviation over the mean of its envelope, taken from an inverse transform of just those bins. FM and plain carriers give about 0. AM and SSB voice give more. The Waveglass app combines it with the spectral shape to guess the mode.

## Aircraft (Mode S / ADS-B)

```c
static void on_msg(const uint8_t msg[14], float level, void *ctx) { /* a checked DF17/18 message */ }

msid_modes *m = msid_modes_new(on_msg, NULL);
msi_set_frequency(dev, 1090000000);
msi_set_sample_rate(dev, 6000000);           /* 6 samples per microsecond */
/* for each block: */
msid_modes_process_iq(m, iq, n);
```

The finder looks for the 8 µs preamble (pulses at 0, 1, 3.5 and 4.5 µs that beat every quiet slot) and then reads 112 pulse-position bits. Only extended squitters (DF17/18) whose CRC checks are passed on, with at most one bit repaired, and never in the downlink format. `msid_modes_crc` and `msid_modes_check_extended` are exported for decoders that want them. Decoding the fields (callsign, CPR position, velocity) is left to the application.

## Performance

`make bench` on an Apple M-series iMac, one core, real-time load:

| Job | Cost |
|---|---|
| WFM demodulation, 2.4 MS/s | 4.7 ns/sample, 1.1% of a core |
| WFM demodulation, 12 MS/s | 3.4 ns/sample, 4.1% of a core |
| NFM, 12 MS/s | 3.0 ns/sample, 3.6% of a core |
| AM or SSB, 7.2 MS/s | 3.2 ns/sample, 2.3% of a core |
| 4096-point spectrum frame | 20 µs |
| 16384-point frame / 8-frame average / detection | 70 µs / 446 µs / 562 µs |

## Tests

`make test` runs `tests/test_dsp.c` under AddressSanitizer and UBSan:

- the filter design;
- spectrum levels, bins, averaging, DC removal and the envelope measure;
- every demodulator mode, recovering a 1 kHz tone at the right level;
- squelch, and identical output whether the input arrives in one block or in odd-sized chunks;
- detection on a synthetic tilted spectrum (centres to 0.2 bin, extents, the clutter guard);
- Mode S CRC, repair and rejection, and a synthesised reply decoded from I/Q and from magnitudes;
- RDS groups built, modulated and decoded back to the station name, PI and programme type.
