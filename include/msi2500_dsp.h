/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * msi2500 DSP: the signal processing that turns raw I/Q from the receiver into
 * something useful, in portable C with SIMD where it pays (Accelerate on Apple,
 * NEON on ARM, plain C elsewhere). Nothing here touches USB, so it works on I/Q
 * from any source: a live msi2500 stream, a recording, or another SDR.
 *
 *   msid_spectrum  averaged power spectrum (dBFS per bin, DC in the middle)
 *   msid_demod     tune, filter and demodulate one channel to 48 kHz audio
 *                  (wide FM, narrow FM, AM, USB, LSB) with squelch
 *   msid_detect    find signals in a spectrum: noise floor, runs above it,
 *                  bandwidth, fine centre frequency, SNR
 *   msid_rds       RDS (station name, radio text, programme type) from FM
 *   msid_modes_*   Mode S / ADS-B (1090 MHz) message finder and CRC
 *
 * All objects are single-threaded: use one per thread, or lock around them.
 * I/Q input is interleaved float (I0 Q0 I1 Q1 ...) with full scale +/-1.0, the
 * usual CF32 convention (divide the driver's int16 samples by 32768). Levels are
 * reported in dBFS relative to that.
 */
#ifndef MSI2500_DSP_H
#define MSI2500_DSP_H

#include <stddef.h>
#include <stdint.h>

#include "msi2500.h"   /* MSI_API */

#ifdef __cplusplus
extern "C" {
#endif

/* ---- spectrum ------------------------------------------------------------ */

typedef struct msid_spectrum msid_spectrum;

/* size: FFT length, a power of two from 64 to 65536. */
MSI_API msid_spectrum *msid_spectrum_new(unsigned size);
MSI_API void           msid_spectrum_free(msid_spectrum *s);
MSI_API unsigned       msid_spectrum_size(const msid_spectrum *s);
/* 0 = each frame stands alone, 0.9 = heavy smoothing (exponential, in dB). */
MSI_API void           msid_spectrum_set_averaging(msid_spectrum *s, float a);
MSI_API void           msid_spectrum_reset(msid_spectrum *s);
/*
 * One frame from `size` complex samples. Hann window; a full-scale tone reads
 * 0 dB. Writes `size` values to out_db (fftshifted: bin 0 is -rate/2) and
 * returns them smoothed with the previous frames.
 */
MSI_API void           msid_spectrum_process(msid_spectrum *s, const float *iq, float *out_db);
/*
 * Unsmoothed power of `frames` consecutive frames, averaged in linear power
 * (what a scanner wants: noise averages down, signals stay). iq must hold
 * frames * size complex samples. DC (the mean) is removed per frame.
 */
MSI_API void           msid_spectrum_average(msid_spectrum *s, const float *iq, unsigned frames, float *out_db);
/* Remove each frame's mean before msid_spectrum_process (hides the DC spike). */
MSI_API void           msid_spectrum_set_dc_removal(msid_spectrum *s, int on);
/*
 * How much the amplitude of the signal in bins lo..hi (fftshifted) varies over the
 * last frame: standard deviation over mean of its envelope, from an inverse
 * transform of just those bins. Near 0 for FM and plain carriers, higher for AM
 * and SSB voice. 1 when there is no frame yet.
 */
MSI_API float          msid_spectrum_envelope_cv(msid_spectrum *s, int lo_bin, int hi_bin);

/* ---- demodulator ----------------------------------------------------------- */

typedef enum { MSID_WFM = 0, MSID_NFM, MSID_AM, MSID_USB, MSID_LSB } msid_mode_t;

typedef struct msid_demod msid_demod;

#define MSID_AUDIO_RATE 48000.0
#define MSID_MPX_RATE   240000.0

/* input_rate: complex sample rate, a multiple of 480 kHz (e.g. 2.4, 5.76, 7.68, 12 MS/s). */
MSI_API msid_demod *msid_demod_new(double input_rate);
MSI_API void        msid_demod_free(msid_demod *d);
MSI_API void        msid_demod_reset(msid_demod *d);
/* Channel to listen to, relative to the centre of the I/Q (Hz). */
MSI_API void        msid_demod_set_offset(msid_demod *d, double hz);
/* Mode and channel bandwidth in Hz (0 = the mode's default; clamped to its range). */
MSI_API void        msid_demod_set_mode(msid_demod *d, msid_mode_t mode, double bandwidth);
MSI_API msid_mode_t msid_demod_mode(const msid_demod *d);
MSI_API double      msid_demod_bandwidth(const msid_demod *d);
MSI_API void        msid_demod_set_volume(msid_demod *d, float volume);       /* default 0.7 */
MSI_API void        msid_demod_set_squelch(msid_demod *d, float dbfs);        /* -150 = always open */
MSI_API void        msid_demod_set_deemphasis(msid_demod *d, double seconds); /* WFM: 50e-6 or 75e-6 */
/* Remove the I/Q mean with a slow tracking average (default on). */
MSI_API void        msid_demod_set_dc_removal(msid_demod *d, int on);
/*
 * Demodulate n complex samples. Writes 48 kHz mono audio (-1..1) to audio,
 * at most max_audio values (n * 48000 / input_rate + 64 is always enough), and
 * returns how many. In WFM mode the FM baseband (MPX: mono, pilot, stereo,
 * RDS) at 240 kHz is kept for msid_demod_mpx.
 */
MSI_API size_t      msid_demod_process(msid_demod *d, const float *iq, size_t n, float *audio, size_t max_audio);
/* Channel power of the last call, dBFS (signal meter, squelch). */
MSI_API float       msid_demod_channel_power(const msid_demod *d);
MSI_API int         msid_demod_squelch_open(const msid_demod *d);
/* WFM only: the MPX samples produced by the last call (+/-1 = +/-120 kHz deviation). */
MSI_API const float *msid_demod_mpx(const msid_demod *d, size_t *n);

/* ---- signal detection --------------------------------------------------------- */

typedef struct {
    int    lo_bin, hi_bin;       /* -10 dB extent around the peak */
    int    peak_bin;
    double centre_bin;           /* power-weighted centre, fractional (sub-bin) */
    double bandwidth_hz;         /* -10 dB width */
    float  peak_db;
    float  snr_db;               /* peak over the local noise floor */
    float  channel_snr_db;       /* summed power over summed floor across the extent */
} msid_signal_t;

typedef struct {
    double bin_hz;               /* sample rate / bins */
    int    lo_bin, hi_bin;       /* search [lo, hi): skip the filter roll-off at the edges */
    int    dc_guard_bins;        /* ignore this many bins either side of the centre */
    float  threshold_db;         /* above the local floor */
    int    subbands;             /* floor estimate: 30th percentile per sub-band (default 64) */
    float  clutter_extra_db;     /* added to the threshold when a frame has over 12 runs (default 6) */
} msid_detect_params_t;

/*
 * Find signals in an fftshifted dB spectrum of n bins. Writes the local noise
 * floor per bin to floor_db (n values, may be NULL) and up to max signals to
 * out. Returns the number found.
 */
MSI_API int msid_detect(const float *db, int n, const msid_detect_params_t *p,
                        float *floor_db, msid_signal_t *out, int max);

/* ---- RDS ------------------------------------------------------------------------- */

typedef struct msid_rds msid_rds;

typedef struct {
    int      has_pi;
    uint16_t pi;                     /* programme identification */
    int      has_station_name;
    char     station_name[20];       /* PS, up to 8 characters, UTF-8 */
    int      has_radio_text;
    char     radio_text[132];        /* RT, up to 64 characters, UTF-8: usually artist and song */
    int      pty;                    /* programme type code, -1 = not yet known */
    int      traffic_program;
    unsigned groups;                 /* good groups decoded */
    unsigned errors;                 /* blocks that failed their check */
} msid_rds_info_t;

/* Decodes RDS from the FM multiplex at 240 kHz (msid_demod_mpx). */
MSI_API msid_rds   *msid_rds_new(void);
MSI_API void        msid_rds_free(msid_rds *r);
/* Start over (new station). */
MSI_API void        msid_rds_reset(msid_rds *r);
MSI_API void        msid_rds_process(msid_rds *r, const float *mpx, size_t n);
MSI_API void        msid_rds_info(const msid_rds *r, msid_rds_info_t *info);
/* English name of a programme type code (RDS, Europe), NULL if out of range. */
MSI_API const char *msid_rds_pty_name(int pty);
/* The 10-bit check of 16 data bits (g(x) = x^10+x^8+x^7+x^5+x^4+x^3+1). */
MSI_API uint16_t    msid_rds_checkword(uint16_t data);

/* ---- Mode S / ADS-B ----------------------------------------------------------- */

/* CRC-24 remainder over a 56- or 112-bit message, parity included: 0 = intact. */
MSI_API uint32_t msid_modes_crc(const uint8_t *msg, int bytes);
/* Check a 112-bit extended squitter (DF17/18), repairing one bad bit. 1 = good. */
MSI_API int      msid_modes_check_extended(uint8_t msg[14]);

typedef struct msid_modes msid_modes;
/* Message callback: 14 bytes, and the preamble's mean pulse level. */
typedef void (*msid_modes_cb)(const uint8_t msg[14], float level, void *ctx);
/* Finds replies in |IQ| at 6 MS/s. */
MSI_API msid_modes *msid_modes_new(msid_modes_cb cb, void *ctx);
MSI_API void        msid_modes_free(msid_modes *m);
/* Feed n complex samples at 6 MS/s (interleaved float). */
MSI_API void        msid_modes_process_iq(msid_modes *m, const float *iq, size_t n);
/* Or feed |IQ| magnitudes at 6 MS/s directly. */
MSI_API void        msid_modes_process_mag(msid_modes *m, const float *mag, size_t n);
MSI_API void        msid_modes_stats(const msid_modes *m, uint64_t *preambles, uint64_t *good);

/* ---- helpers ---------------------------------------------------------------- */

/* Windowed-sinc (Blackman) low-pass, unity DC gain. */
MSI_API void msid_lowpass(float *taps, int n, double cutoff, double rate);

#ifdef __cplusplus
}
#endif
#endif
