// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * Signal processing for msi2500 I/Q: spectrum, demodulation, signal detection
 * and Mode S. Portable C; Accelerate (vDSP) on Apple platforms and NEON on ARM
 * where they make a difference. See include/msi2500_dsp.h.
 */
#include "msi2500_dsp.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#if defined(__APPLE__) && !defined(MSID_NO_ACCELERATE)
#include <Accelerate/Accelerate.h>
#define MSID_VDSP 1
#endif
#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

/* ------------------------------------------------------------------------- */
/* small helpers                                                              */

static int grow(float **p, size_t *cap, size_t need)
{
    if (need <= *cap) return 1;
    size_t c = *cap ? *cap : 1024;
    while (c < need) c *= 2;
    float *q = realloc(*p, c * sizeof(float));
    if (!q) return 0;
    *p = q; *cap = c;
    return 1;
}

void msid_lowpass(float *h, int n, double cutoff, double rate)
{
    if (!h || n < 3) return;
    double fc = cutoff / rate, sum = 0;
    for (int i = 0; i < n; i++) {
        double m = i - (n - 1) / 2.0;
        double sinc = m == 0 ? 2 * fc : sin(2 * M_PI * fc * m) / (M_PI * m);
        double t = (double)i / (n - 1);
        double w = 0.42 - 0.5 * cos(2 * M_PI * t) + 0.08 * cos(4 * M_PI * t);
        h[i] = (float)(sinc * w);
        sum += h[i];
    }
    for (int i = 0; i < n; i++) h[i] = (float)(h[i] / sum);
}

#if !defined(MSID_VDSP)
static float dot(const float *x, const float *h, int n)
{
#if defined(__ARM_NEON)
    float32x4_t a0 = vdupq_n_f32(0), a1 = a0, a2 = a0, a3 = a0;
    int k = 0;
    for (; k + 16 <= n; k += 16) {
        a0 = vfmaq_f32(a0, vld1q_f32(x + k),      vld1q_f32(h + k));
        a1 = vfmaq_f32(a1, vld1q_f32(x + k + 4),  vld1q_f32(h + k + 4));
        a2 = vfmaq_f32(a2, vld1q_f32(x + k + 8),  vld1q_f32(h + k + 8));
        a3 = vfmaq_f32(a3, vld1q_f32(x + k + 12), vld1q_f32(h + k + 12));
    }
    float s = vaddvq_f32(vaddq_f32(vaddq_f32(a0, a1), vaddq_f32(a2, a3)));
    for (; k < n; k++) s += x[k] * h[k];
    return s;
#else
    float s0 = 0, s1 = 0, s2 = 0, s3 = 0;
    int k = 0;
    for (; k + 4 <= n; k += 4) { s0 += x[k] * h[k]; s1 += x[k+1] * h[k+1]; s2 += x[k+2] * h[k+2]; s3 += x[k+3] * h[k+3]; }
    for (; k < n; k++) s0 += x[k] * h[k];
    return (s0 + s1) + (s2 + s3);
#endif
}
#endif

/* ------------------------------------------------------------------------- */
/* FIR decimator (real), keeping history across calls                        */

typedef struct {
    float  *taps;
    int     ntaps, factor;
    float  *buf;
    size_t  len, cap;      /* len = history + pending input */
} decim_t;

static int decim_init(decim_t *d, int ntaps, double cutoff, double rate, int factor)
{
    memset(d, 0, sizeof *d);
    d->taps = malloc((size_t)ntaps * sizeof(float));
    if (!d->taps) return 0;
    msid_lowpass(d->taps, ntaps, cutoff, rate);
    d->ntaps = ntaps; d->factor = factor;
    if (!grow(&d->buf, &d->cap, (size_t)ntaps * 2)) return 0;
    memset(d->buf, 0, (size_t)(ntaps - 1) * sizeof(float));
    d->len = (size_t)ntaps - 1;
    return 1;
}

static void decim_free(decim_t *d) { free(d->taps); free(d->buf); memset(d, 0, sizeof *d); }

static void decim_reset(decim_t *d)
{
    memset(d->buf, 0, (size_t)(d->ntaps - 1) * sizeof(float));
    d->len = (size_t)d->ntaps - 1;
}

/* Re-design the taps in place (same length): for bandwidth changes. */
static void decim_retune(decim_t *d, double cutoff, double rate) { msid_lowpass(d->taps, d->ntaps, cutoff, rate); }

/* Appends to out (which must have room); returns outputs written. */
static size_t decim_run(decim_t *d, const float *in, size_t n, float *out)
{
    if (!grow(&d->buf, &d->cap, d->len + n)) return 0;
    memcpy(d->buf + d->len, in, n * sizeof(float));
    d->len += n;
    size_t hist = (size_t)d->ntaps - 1;
    size_t usable = d->len - hist;
    size_t nout = usable / (size_t)d->factor;
    if (!nout) return 0;
#if defined(MSID_VDSP)
    vDSP_desamp(d->buf, (vDSP_Stride)d->factor, d->taps, out, nout, (vDSP_Length)d->ntaps);
#else
    for (size_t o = 0; o < nout; o++) out[o] = dot(d->buf + o * (size_t)d->factor, d->taps, d->ntaps);
#endif
    size_t used = nout * (size_t)d->factor;
    memmove(d->buf, d->buf + used, (d->len - used) * sizeof(float));
    d->len -= used;
    return nout;
}

/* ------------------------------------------------------------------------- */
/* oscillator: multiply split I/Q by exp(j step k)                            */

#define NCO_CHUNK 4096

typedef struct {
    double phase, step, table_step;
    float  tr[NCO_CHUNK], ti[NCO_CHUNK];
} nco_t;

static void nco_set(nco_t *o, double freq, double rate) { o->step = -2 * M_PI * freq / rate; }

static void nco_run(nco_t *o, float *re, float *im, size_t n)
{
    if (o->step == 0 || n == 0) return;
    if (o->table_step != o->step) {
        for (int k = 0; k < NCO_CHUNK; k++) {
            double p = remainder(o->step * k, 2 * M_PI);
            o->tr[k] = (float)cos(p); o->ti[k] = (float)sin(p);
        }
        o->table_step = o->step;
    }
    size_t start = 0;
    while (start < n) {
        size_t len = n - start < NCO_CHUNK ? n - start : NCO_CHUNK;
        const float c0 = (float)cos(o->phase), s0 = (float)sin(o->phase);
        float *r = re + start, *i = im + start;
        for (size_t k = 0; k < len; k++) {
            float c = c0 * o->tr[k] - s0 * o->ti[k], s = s0 * o->tr[k] + c0 * o->ti[k];
            float a = r[k], b = i[k];
            r[k] = a * c - b * s;
            i[k] = a * s + b * c;
        }
        o->phase = remainder(o->phase + o->step * (double)len, 2 * M_PI);
        start += len;
    }
}

/* ------------------------------------------------------------------------- */
/* spectrum                                                                    */

struct msid_spectrum {
    unsigned size, log2n;
    float   *window, *re, *im, *ore, *oim, *power, *smoothed;
    float   *zr, *zi, *tr, *ti;          /* envelope scratch */
    float    window_gain, averaging;
    int      fresh, dc_removal, have_frame;
#if defined(MSID_VDSP)
    vDSP_DFT_Setup setup, inverse;
#else
    float   *twr, *twi;
    unsigned *rev;
#endif
};

#if !defined(MSID_VDSP)
/* In-place iterative radix-2 complex FFT. */
static void fft(msid_spectrum *s, float *re, float *im)
{
    unsigned n = s->size;
    for (unsigned i = 0; i < n; i++) {
        unsigned j = s->rev[i];
        if (j > i) { float t = re[i]; re[i] = re[j]; re[j] = t; t = im[i]; im[i] = im[j]; im[j] = t; }
    }
    for (unsigned len = 2; len <= n; len <<= 1) {
        unsigned half = len >> 1, stride = n / len;
        for (unsigned i = 0; i < n; i += len) {
            for (unsigned k = 0; k < half; k++) {
                float wr = s->twr[k * stride], wi = s->twi[k * stride];
                unsigned a = i + k, b = a + half;
                float xr = re[b] * wr - im[b] * wi, xi = re[b] * wi + im[b] * wr;
                re[b] = re[a] - xr; im[b] = im[a] - xi;
                re[a] += xr; im[a] += xi;
            }
        }
    }
}
#endif

msid_spectrum *msid_spectrum_new(unsigned size)
{
    if (size < 64 || size > 65536 || (size & (size - 1))) return NULL;
    msid_spectrum *s = calloc(1, sizeof *s);
    if (!s) return NULL;
    s->size = size;
    while ((1u << s->log2n) < size) s->log2n++;
    s->window = malloc(size * sizeof(float));
    s->re = malloc(size * sizeof(float)); s->im = malloc(size * sizeof(float));
    s->ore = malloc(size * sizeof(float)); s->oim = malloc(size * sizeof(float));
    s->power = malloc(size * sizeof(float)); s->smoothed = malloc(size * sizeof(float));
    s->zr = malloc(size * sizeof(float)); s->zi = malloc(size * sizeof(float));
    s->tr = malloc(size * sizeof(float)); s->ti = malloc(size * sizeof(float));
    if (!s->window || !s->re || !s->im || !s->ore || !s->oim || !s->power || !s->smoothed ||
        !s->zr || !s->zi || !s->tr || !s->ti) { msid_spectrum_free(s); return NULL; }
    double g = 0;
    for (unsigned k = 0; k < size; k++) { s->window[k] = (float)(0.5 - 0.5 * cos(2 * M_PI * k / size)); g += s->window[k]; }
    s->window_gain = (float)g;
    s->averaging = 0.5f;
    msid_spectrum_reset(s);
#if defined(MSID_VDSP)
    s->setup = vDSP_DFT_zop_CreateSetup(NULL, size, vDSP_DFT_FORWARD);
    s->inverse = s->setup ? vDSP_DFT_zop_CreateSetup(s->setup, size, vDSP_DFT_INVERSE) : NULL;
    if (!s->setup || !s->inverse) { msid_spectrum_free(s); return NULL; }
#else
    s->twr = malloc(size / 2 * sizeof(float)); s->twi = malloc(size / 2 * sizeof(float));
    s->rev = malloc(size * sizeof(unsigned));
    if (!s->twr || !s->twi || !s->rev) { msid_spectrum_free(s); return NULL; }
    for (unsigned k = 0; k < size / 2; k++) { s->twr[k] = (float)cos(-2 * M_PI * k / size); s->twi[k] = (float)sin(-2 * M_PI * k / size); }
    for (unsigned i = 0; i < size; i++) {
        unsigned r = 0;
        for (unsigned b = 0; b < s->log2n; b++) if (i & (1u << b)) r |= 1u << (s->log2n - 1 - b);
        s->rev[i] = r;
    }
#endif
    return s;
}

void msid_spectrum_free(msid_spectrum *s)
{
    if (!s) return;
#if defined(MSID_VDSP)
    if (s->inverse) vDSP_DFT_DestroySetup(s->inverse);
    if (s->setup) vDSP_DFT_DestroySetup(s->setup);
#else
    free(s->twr); free(s->twi); free(s->rev);
#endif
    free(s->window); free(s->re); free(s->im); free(s->ore); free(s->oim); free(s->power); free(s->smoothed);
    free(s->zr); free(s->zi); free(s->tr); free(s->ti);
    free(s);
}

unsigned msid_spectrum_size(const msid_spectrum *s) { return s ? s->size : 0; }
void msid_spectrum_set_dc_removal(msid_spectrum *s, int on) { if (s) s->dc_removal = on; }
void msid_spectrum_set_averaging(msid_spectrum *s, float a) { if (s) s->averaging = a < 0 ? 0 : a > 0.99f ? 0.99f : a; }
void msid_spectrum_reset(msid_spectrum *s)
{
    if (!s) return;
    for (unsigned k = 0; k < s->size; k++) s->smoothed[k] = -120;
    s->fresh = 1;
}

/* |FFT(window * (x - mean))|^2 of one frame into s->power (not shifted, linear). */
static void frame_power(msid_spectrum *s, const float *iq, int remove_mean)
{
    unsigned n = s->size;
    float mr = 0, mi = 0;
    for (unsigned k = 0; k < n; k++) { s->re[k] = iq[2 * k]; s->im[k] = iq[2 * k + 1]; }
    if (remove_mean) {
        for (unsigned k = 0; k < n; k++) { mr += s->re[k]; mi += s->im[k]; }
        mr /= (float)n; mi /= (float)n;
    }
    for (unsigned k = 0; k < n; k++) { s->re[k] = (s->re[k] - mr) * s->window[k]; s->im[k] = (s->im[k] - mi) * s->window[k]; }
#if defined(MSID_VDSP)
    vDSP_DFT_Execute(s->setup, s->re, s->im, s->ore, s->oim);
    DSPSplitComplex sc = { s->ore, s->oim };
    vDSP_zvmags(&sc, 1, s->power, 1, n);
#else
    fft(s, s->re, s->im);
    for (unsigned k = 0; k < n; k++) s->power[k] = s->re[k] * s->re[k] + s->im[k] * s->im[k];
#endif
    s->have_frame = 1;
}

float msid_spectrum_envelope_cv(msid_spectrum *s, int lo_bin, int hi_bin)
{
    if (!s || !s->have_frame) return 1;
    int n = (int)s->size, half = n / 2;
    if (lo_bin < 0) lo_bin = 0;
    if (hi_bin > n - 1) hi_bin = n - 1;
    if (hi_bin < lo_bin) return 1;
#if defined(MSID_VDSP)
    const float *xr = s->ore, *xi = s->oim;
#else
    const float *xr = s->re, *xi = s->im;
#endif
    memset(s->zr, 0, (size_t)n * sizeof(float));
    memset(s->zi, 0, (size_t)n * sizeof(float));
    int pad = (hi_bin - lo_bin) / 5 > 2 ? (hi_bin - lo_bin) / 5 : 2;
    int a = lo_bin - pad < 0 ? 0 : lo_bin - pad, b = hi_bin + pad > n - 1 ? n - 1 : hi_bin + pad;
    for (int k = a; k <= b; k++) {
        int u = (k + half) & (n - 1);
        s->zr[u] = xr[u]; s->zi[u] = xi[u];
    }
#if defined(MSID_VDSP)
    vDSP_DFT_Execute(s->inverse, s->zr, s->zi, s->tr, s->ti);
    const float *tr = s->tr, *ti = s->ti;
#else
    /* inverse via the forward transform of the conjugate; scale cancels in the ratio */
    for (int k = 0; k < n; k++) s->zi[k] = -s->zi[k];
    fft(s, s->zr, s->zi);
    const float *tr = s->zr, *ti = s->zi;
#endif
    /* undo the Hann window over the middle of the frame, where it is large */
    double sum = 0, sum2 = 0, count = 0;
    for (int t = (int)(n * 0.3); t < (int)(n * 0.7); t++) {
        float w = s->window[t];
        if (w <= 0.5f) continue;
        double m = sqrt((double)tr[t] * tr[t] + (double)ti[t] * ti[t]) / w;
        sum += m; sum2 += m * m; count++;
    }
    if (count <= 10 || sum <= 0) return 1;
    double mean = sum / count, var = sum2 / count - mean * mean;
    return (float)(sqrt(var > 0 ? var : 0) / mean);
}

/* power (linear, sum of `frames`) -> dBFS (full scale 1.0), fftshifted */
static void power_to_db(msid_spectrum *s, unsigned frames, float *out)
{
    unsigned n = s->size, half = n / 2;
    const float scale = 1.0f / ((float)frames * s->window_gain * s->window_gain);
    for (unsigned k = 0; k < n; k++) {
        float p = s->power[(k + half) & (n - 1)] * scale;
        out[k] = 10.0f * log10f(p > 1e-14f ? p : 1e-14f);
    }
}

void msid_spectrum_process(msid_spectrum *s, const float *iq, float *out_db)
{
    if (!s || !iq || !out_db) return;
    frame_power(s, iq, s->dc_removal);
    power_to_db(s, 1, out_db);
    float a = s->fresh ? 0 : s->averaging, b = 1 - a;
    for (unsigned k = 0; k < s->size; k++) { s->smoothed[k] = a * s->smoothed[k] + b * out_db[k]; out_db[k] = s->smoothed[k]; }
    s->fresh = 0;
}

void msid_spectrum_average(msid_spectrum *s, const float *iq, unsigned frames, float *out_db)
{
    if (!s || !iq || !out_db || !frames) return;
    unsigned n = s->size;
    float *acc = calloc(n, sizeof(float));
    if (!acc) return;
    for (unsigned f = 0; f < frames; f++) {
        frame_power(s, iq + (size_t)2 * n * f, 1);
        for (unsigned k = 0; k < n; k++) acc[k] += s->power[k];
    }
    memcpy(s->power, acc, n * sizeof(float));
    free(acc);
    power_to_db(s, frames, out_db);
}

/* ------------------------------------------------------------------------- */
/* demodulator                                                                 */

struct msid_demod {
    double      input_rate, bandwidth, deemph_tau;
    msid_mode_t mode;
    int         dec_a, dc_on;
    float       volume, squelch, power;
    int         open;
    float       dc_re, dc_im;

    nco_t   tune, ssb_down, ssb_up;
    decim_t a_re, a_im;        /* input -> 480 kHz */
    decim_t b_re, b_im;        /* 480 -> 240 kHz */
    decim_t c_re, c_im;        /* 240 -> 48 kHz (narrow modes) */
    decim_t audio_lp;          /* WFM: 240 -> 48 kHz */
    float   deemph_a, deemph_y;
    float   dc_x1, dc_y1;      /* AM DC block */
    float   hp[2][5], hp_s[2][4];  /* NFM voice high-pass: two biquads (b0 b1 b2 a1 a2), 300 Hz */
    float   agc_gain;
    float   prev_re, prev_im;

    float  *re, *im, *ar, *ai, *br, *bi, *cr, *ci, *tmp, *mpx;
    size_t  cap_re, cap_im, cap_ar, cap_ai, cap_br, cap_bi, cap_cr, cap_ci, cap_tmp, cap_mpx;
    size_t  mpx_n;
};

static const double bw_default[] = { 180000, 12500, 10000, 2800, 2800 };
static const double bw_min[]     = { 120000,  5000,  3000, 1500, 1500 };
static const double bw_max[]     = { 220000, 25000, 20000, 4000, 4000 };

static void onepole_set(msid_demod *d, double tau) { d->deemph_a = (float)(1 - exp(-1 / (MSID_AUDIO_RATE * tau))); }

/*
 * Voice FM high-pass: 4th-order Butterworth at 300 Hz (two biquads, Q 0.541 and
 * 1.307). It removes the DC level that a transmitter's frequency error leaves in
 * the discriminator output, and the CTCSS/DCS sub-audible tones (67-250 Hz).
 */
static void voice_highpass_init(msid_demod *d)
{
    const double q[2] = { 0.5411961, 1.3065630 };
    const double w = 2 * M_PI * 300 / MSID_AUDIO_RATE, c = cos(w), sn = sin(w);
    for (int i = 0; i < 2; i++) {
        double alpha = sn / (2 * q[i]), a0 = 1 + alpha;
        d->hp[i][0] = (float)((1 + c) / 2 / a0);
        d->hp[i][1] = (float)(-(1 + c) / a0);
        d->hp[i][2] = d->hp[i][0];
        d->hp[i][3] = (float)(-2 * c / a0);
        d->hp[i][4] = (float)((1 - alpha) / a0);
    }
}

static void voice_highpass(msid_demod *d, float *x, size_t n)
{
    for (int i = 0; i < 2; i++) {
        const float b0 = d->hp[i][0], b1 = d->hp[i][1], b2 = d->hp[i][2], a1 = d->hp[i][3], a2 = d->hp[i][4];
        float x1 = d->hp_s[i][0], x2 = d->hp_s[i][1], y1 = d->hp_s[i][2], y2 = d->hp_s[i][3];
        for (size_t k = 0; k < n; k++) {
            float y = b0 * x[k] + b1 * x1 + b2 * x2 - a1 * y1 - a2 * y2;
            x2 = x1; x1 = x[k]; y2 = y1; y1 = y; x[k] = y;
        }
        d->hp_s[i][0] = x1; d->hp_s[i][1] = x2; d->hp_s[i][2] = y1; d->hp_s[i][3] = y2;
    }
}

static void rebuild(msid_demod *d)
{
    switch (d->mode) {
    case MSID_WFM:
        decim_retune(&d->b_re, d->bandwidth / 2, 480000); decim_retune(&d->b_im, d->bandwidth / 2, 480000);
        onepole_set(d, d->deemph_tau);
        break;
    case MSID_NFM:
    case MSID_AM:
        decim_retune(&d->b_re, 90000, 480000); decim_retune(&d->b_im, 90000, 480000);
        decim_retune(&d->c_re, d->bandwidth / 2, MSID_MPX_RATE); decim_retune(&d->c_im, d->bandwidth / 2, MSID_MPX_RATE);
        onepole_set(d, 300e-6);
        break;
    case MSID_USB:
    case MSID_LSB: {
        decim_retune(&d->b_re, 90000, 480000); decim_retune(&d->b_im, 90000, 480000);
        /* shift the wanted sideband to straddle 0 Hz, filter +/- bw/2, shift back, take I */
        double centre = (d->bandwidth / 2 + 200) * (d->mode == MSID_USB ? 1 : -1);
        nco_set(&d->ssb_down, centre, MSID_MPX_RATE);
        nco_set(&d->ssb_up, -centre, MSID_AUDIO_RATE);
        decim_retune(&d->c_re, d->bandwidth / 2, MSID_MPX_RATE); decim_retune(&d->c_im, d->bandwidth / 2, MSID_MPX_RATE);
        break;
    }
    }
}

msid_demod *msid_demod_new(double input_rate)
{
    int dec = (int)lround(input_rate / 480000);
    if (dec < 1 || fabs(dec * 480000.0 - input_rate) > 1) return NULL;
    msid_demod *d = calloc(1, sizeof *d);
    if (!d) return NULL;
    d->input_rate = input_rate; d->dec_a = dec; d->dc_on = 1;
    d->mode = MSID_WFM; d->bandwidth = bw_default[MSID_WFM]; d->deemph_tau = 50e-6;
    d->volume = 0.7f; d->squelch = -150; d->power = -120; d->open = 1; d->agc_gain = 1;
    voice_highpass_init(d);
    d->prev_re = 1;
    int ok = decim_init(&d->a_re, 8 * dec + 1, 200000, input_rate, dec) && decim_init(&d->a_im, 8 * dec + 1, 200000, input_rate, dec)
          && decim_init(&d->b_re, 151, 90000, 480000, 2) && decim_init(&d->b_im, 151, 90000, 480000, 2)
          && decim_init(&d->c_re, 241, 6000, MSID_MPX_RATE, 5) && decim_init(&d->c_im, 241, 6000, MSID_MPX_RATE, 5)
          && decim_init(&d->audio_lp, 101, 15000, MSID_MPX_RATE, 5);
    if (!ok) { msid_demod_free(d); return NULL; }
    rebuild(d);
    return d;
}

void msid_demod_free(msid_demod *d)
{
    if (!d) return;
    decim_free(&d->a_re); decim_free(&d->a_im); decim_free(&d->b_re); decim_free(&d->b_im);
    decim_free(&d->c_re); decim_free(&d->c_im); decim_free(&d->audio_lp);
    free(d->re); free(d->im); free(d->ar); free(d->ai); free(d->br); free(d->bi);
    free(d->cr); free(d->ci); free(d->tmp); free(d->mpx);
    free(d);
}

void msid_demod_reset(msid_demod *d)
{
    if (!d) return;
    decim_reset(&d->a_re); decim_reset(&d->a_im); decim_reset(&d->b_re); decim_reset(&d->b_im);
    decim_reset(&d->c_re); decim_reset(&d->c_im); decim_reset(&d->audio_lp);
    d->tune.phase = 0; d->prev_re = 1; d->prev_im = 0; d->deemph_y = 0; d->dc_x1 = d->dc_y1 = 0;
    memset(d->hp_s, 0, sizeof d->hp_s);
}

void msid_demod_set_offset(msid_demod *d, double hz) { if (d) nco_set(&d->tune, hz, d->input_rate); }

void msid_demod_set_mode(msid_demod *d, msid_mode_t m, double bw)
{
    if (!d || m > MSID_LSB) return;
    d->mode = m;
    if (bw <= 0) bw = bw_default[m];
    d->bandwidth = bw < bw_min[m] ? bw_min[m] : bw > bw_max[m] ? bw_max[m] : bw;
    rebuild(d);
}

msid_mode_t msid_demod_mode(const msid_demod *d) { return d ? d->mode : MSID_WFM; }
double msid_demod_bandwidth(const msid_demod *d) { return d ? d->bandwidth : 0; }
void msid_demod_set_volume(msid_demod *d, float v) { if (d) d->volume = v; }
void msid_demod_set_squelch(msid_demod *d, float db) { if (d) d->squelch = db; }
void msid_demod_set_deemphasis(msid_demod *d, double tau) { if (d && tau > 0) { d->deemph_tau = tau; if (d->mode == MSID_WFM) onepole_set(d, tau); } }
void msid_demod_set_dc_removal(msid_demod *d, int on) { if (d) d->dc_on = on; }
float msid_demod_channel_power(const msid_demod *d) { return d ? d->power : -120; }
int msid_demod_squelch_open(const msid_demod *d) { return d ? d->open : 0; }
const float *msid_demod_mpx(const msid_demod *d, size_t *n) { if (n) *n = d ? d->mpx_n : 0; return d ? d->mpx : NULL; }

static float mean_power_db(const float *re, const float *im, size_t n)
{
    if (!n) return -120;
    double s = 0;
    for (size_t k = 0; k < n; k++) s += (double)re[k] * re[k] + (double)im[k] * im[k];
    float p = (float)(s / (double)n);
    return 10 * log10f(p > 1e-14f ? p : 1e-14f);
}

/* arg(x[n] conj(x[n-1])) * scale */
static void discriminate(msid_demod *d, const float *re, const float *im, size_t n, float scale, float *out)
{
    float pr = d->prev_re, pq = d->prev_im;
    for (size_t k = 0; k < n; k++) {
        float r = re[k], i = im[k];
        out[k] = atan2f(i * pr - r * pq, r * pr + i * pq) * scale;
        pr = r; pq = i;
    }
    d->prev_re = pr; d->prev_im = pq;
}

static void deemphasis(msid_demod *d, float *x, size_t n)
{
    float y = d->deemph_y, a = d->deemph_a;
    for (size_t k = 0; k < n; k++) { y += a * (x[k] - y); x[k] = y; }
    d->deemph_y = y;
}

static void agc(msid_demod *d, float *x, size_t n)
{
    float g = d->agc_gain;
    for (size_t k = 0; k < n; k++) {
        float v = x[k] * g, a = fabsf(v);
        g *= a > 0.3f ? 0.999f : 1.00005f;
        g = g < 1e-3f ? 1e-3f : g > 1e5f ? 1e5f : g;
        x[k] = v > 1 ? 1 : v < -1 ? -1 : v;
    }
    d->agc_gain = g;
}

size_t msid_demod_process(msid_demod *d, const float *iq, size_t n, float *audio, size_t max_audio)
{
    if (!d || !iq || !n) return 0;
    d->mpx_n = 0;
    size_t na = n / (size_t)d->dec_a + 2, nb = na / 2 + 2;
    if (!grow(&d->re, &d->cap_re, n) || !grow(&d->im, &d->cap_im, n) ||
        !grow(&d->ar, &d->cap_ar, na) || !grow(&d->ai, &d->cap_ai, na) ||
        !grow(&d->br, &d->cap_br, nb) || !grow(&d->bi, &d->cap_bi, nb) ||
        !grow(&d->cr, &d->cap_cr, nb) || !grow(&d->ci, &d->cap_ci, nb) ||
        !grow(&d->tmp, &d->cap_tmp, nb) || !grow(&d->mpx, &d->cap_mpx, nb))
        return 0;

    /* de-interleave; slow DC tracking updated once per block (time constant ~100k samples) */
    float *re = d->re, *im = d->im;
#if defined(MSID_VDSP)
    DSPSplitComplex sc = { re, im };
    vDSP_ctoz((const DSPComplex *)iq, 2, &sc, 1, n);
#else
    for (size_t k = 0; k < n; k++) { re[k] = iq[2 * k]; im[k] = iq[2 * k + 1]; }
#endif
    if (d->dc_on) {
        double sr = 0, si = 0;
        for (size_t k = 0; k < n; k++) { sr += re[k]; si += im[k]; }
        float a = (float)(1 - pow(1 - 1e-5, (double)n));
        d->dc_re += a * ((float)(sr / (double)n) - d->dc_re); d->dc_im += a * ((float)(si / (double)n) - d->dc_im);
        const float cr = d->dc_re, ci = d->dc_im;
        for (size_t k = 0; k < n; k++) { re[k] -= cr; im[k] -= ci; }
    }

    nco_run(&d->tune, re, im, n);
    size_t ka = decim_run(&d->a_re, re, n, d->ar);
    decim_run(&d->a_im, im, n, d->ai);
    size_t kb = decim_run(&d->b_re, d->ar, ka, d->br);
    decim_run(&d->b_im, d->ai, ka, d->bi);
    if (!kb) return 0;

    float *out = d->tmp;
    size_t nout = 0;
    switch (d->mode) {
    case MSID_WFM: {
        d->power = mean_power_db(d->br, d->bi, kb);
        discriminate(d, d->br, d->bi, kb, (float)(1 / M_PI), d->mpx);      /* +/-1 = +/-120 kHz */
        d->mpx_n = kb;
        nout = decim_run(&d->audio_lp, d->mpx, kb, out);
        deemphasis(d, out, nout);
        for (size_t k = 0; k < nout; k++) out[k] *= 1.6f;                  /* 75 kHz deviation -> ~full scale */
        break;
    }
    case MSID_NFM: {
        nout = decim_run(&d->c_re, d->br, kb, d->cr);
        decim_run(&d->c_im, d->bi, kb, d->ci);
        d->power = mean_power_db(d->cr, d->ci, nout);
        discriminate(d, d->cr, d->ci, nout, (float)(MSID_AUDIO_RATE / (2 * M_PI * 5000)), out);   /* 5 kHz dev -> 1 */
        deemphasis(d, out, nout);
        voice_highpass(d, out, nout);
        break;
    }
    case MSID_AM: {
        nout = decim_run(&d->c_re, d->br, kb, d->cr);
        decim_run(&d->c_im, d->bi, kb, d->ci);
        d->power = mean_power_db(d->cr, d->ci, nout);
        float x1 = d->dc_x1, y1 = d->dc_y1;
        for (size_t k = 0; k < nout; k++) {
            float m = sqrtf(d->cr[k] * d->cr[k] + d->ci[k] * d->ci[k]);
            float y = m - x1 + 0.995f * y1;
            x1 = m; y1 = y; out[k] = y;
        }
        d->dc_x1 = x1; d->dc_y1 = y1;
        agc(d, out, nout);
        break;
    }
    case MSID_USB:
    case MSID_LSB: {
        nco_run(&d->ssb_down, d->br, d->bi, kb);
        nout = decim_run(&d->c_re, d->br, kb, d->cr);
        decim_run(&d->c_im, d->bi, kb, d->ci);
        d->power = mean_power_db(d->cr, d->ci, nout);
        nco_run(&d->ssb_up, d->cr, d->ci, nout);
        memcpy(out, d->cr, nout * sizeof(float));
        agc(d, out, nout);
        break;
    }
    }

    d->open = d->power >= d->squelch;
    if (nout > max_audio) nout = max_audio;
    if (!d->open) {
        memset(audio, 0, nout * sizeof(float));
    } else {
        const float v = d->volume;
        for (size_t k = 0; k < nout; k++) {
            float x = out[k] * v;
            audio[k] = x > 1 ? 1 : x < -1 ? -1 : x;
        }
    }
    return nout;
}

/* ------------------------------------------------------------------------- */
/* signal detection                                                            */

static int cmp_float(const void *a, const void *b)
{
    float x = *(const float *)a, y = *(const float *)b;
    return x < y ? -1 : x > y;
}

int msid_detect(const float *db, int n, const msid_detect_params_t *p, float *floor_out, msid_signal_t *out, int max)
{
    if (!db || !p || n < 64) return 0;
    int sub = p->subbands > 0 ? p->subbands : 64;
    if (sub > n / 8) sub = n / 8;
    int width = n / sub;
    float *floors = malloc((size_t)sub * sizeof(float)), *slice = malloc((size_t)width * sizeof(float));
    float *fl = floor_out ? floor_out : malloc((size_t)n * sizeof(float));
    if (!floors || !slice || !fl) { free(floors); free(slice); if (!floor_out) free(fl); return 0; }

    /* local floor: 30th percentile of each sub-band, interpolated between sub-band centres */
    for (int s = 0; s < sub; s++) {
        memcpy(slice, db + s * width, (size_t)width * sizeof(float));
        qsort(slice, (size_t)width, sizeof(float), cmp_float);
        floors[s] = slice[width * 3 / 10];
    }
    for (int k = 0; k < n; k++) {
        double x = (double)k / width - 0.5;
        int a = (int)floor(x); a = a < 0 ? 0 : a > sub - 1 ? sub - 1 : a;
        int b = a + 1 > sub - 1 ? sub - 1 : a + 1;
        double t = x - a; t = t < 0 ? 0 : t > 1 ? 1 : t;
        fl[k] = (float)(floors[a] * (1 - t) + floors[b] * t);
    }

    int lo = p->lo_bin > 0 ? p->lo_bin : 0, hi = p->hi_bin > 0 && p->hi_bin <= n ? p->hi_bin : n;
    int mid = n / 2, guard = p->dc_guard_bins;
    #define DCZONE(k) (abs((k) - mid) < guard)

    /* clutter guard: a frame full of small detections is a noisy patch; demand more there */
    int runs = 0, in_run = 0;
    for (int k = lo; k < hi; k++) {
        int above = !DCZONE(k) && db[k] - fl[k] >= p->threshold_db;
        if (above && !in_run) runs++;
        in_run = above;
    }
    float thr = p->threshold_db + (runs > 12 ? (p->clutter_extra_db > 0 ? p->clutter_extra_db : 6) : 0);

    int found = 0, k = lo;
    while (k < hi && found < max) {
        if (DCZONE(k) || db[k] - fl[k] < thr) { k++; continue; }
        int end = k, peak_bin = k, gap = 0;
        float peak = db[k];
        for (int j = k + 1; j < hi; j++) {
            if (db[j] - fl[j] >= thr) { end = j; gap = 0; if (db[j] > peak) { peak = db[j]; peak_bin = j; } }
            else if (++gap > 3) break;
        }
        k = end + 1;
        int a, b, moved;
        do {   /* -10 dB extent; if it holds a higher bin than the run did, climb to it */
            a = b = peak_bin; moved = 0;
            while (a > lo && db[a - 1] > peak - 10) a--;
            while (b < hi - 1 && db[b + 1] > peak - 10) b++;
            for (int i = a; i <= b; i++)
                if (db[i] > peak && !DCZONE(i)) { peak = db[i]; peak_bin = i; moved = 1; }
        } while (moved);
        if (b >= k) k = b + 1;
        /* a wide signal lifts its own floor estimate and can break into runs whose
         * extents overlap: keep one detection per extent, the stronger */
        if (found && a <= out[found - 1].hi_bin) {
            if (peak <= out[found - 1].peak_db) continue;
            found--;
        }
        double sp = 0, spk = 0, nz = 0;
        for (int i = a; i <= b; i++) {
            double pw = pow(10, db[i] / 10.0);
            sp += pw; spk += pw * i; nz += pow(10, fl[i] / 10.0);
        }
        msid_signal_t *s = &out[found++];
        s->lo_bin = a; s->hi_bin = b; s->peak_bin = peak_bin;
        s->centre_bin = sp > 0 ? spk / sp : peak_bin;
        s->bandwidth_hz = (b - a + 1) * p->bin_hz;
        s->peak_db = peak;
        s->snr_db = peak - fl[peak_bin];
        s->channel_snr_db = (float)(10 * log10((sp > 1e-30 ? sp : 1e-30) / (nz > 1e-30 ? nz : 1e-30)));
    }
    #undef DCZONE
    free(floors); free(slice);
    if (!floor_out) free(fl);
    return found;
}

/* ------------------------------------------------------------------------- */
/* Mode S                                                                      */

static uint32_t crc_table[256];
static uint8_t  single_bit_ready;
static uint32_t single_bit_syn[112];

static void modes_init_tables(void)
{
    if (single_bit_ready) return;
    for (int i = 0; i < 256; i++) {
        uint32_t c = (uint32_t)i << 16;
        for (int b = 0; b < 8; b++) c = (c & 0x800000) ? ((c << 1) ^ 0xFFF409) : (c << 1);
        crc_table[i] = c & 0xFFFFFF;
    }
    for (int bit = 0; bit < 112; bit++) {
        uint8_t m[14] = { 0 };
        m[bit / 8] = (uint8_t)(0x80 >> (bit % 8));
        single_bit_syn[bit] = msid_modes_crc(m, 14);
    }
    single_bit_ready = 1;
}

uint32_t msid_modes_crc(const uint8_t *msg, int bytes)
{
    if (!crc_table[1]) {
        for (int i = 0; i < 256; i++) {
            uint32_t c = (uint32_t)i << 16;
            for (int b = 0; b < 8; b++) c = (c & 0x800000) ? ((c << 1) ^ 0xFFF409) : (c << 1);
            crc_table[i] = c & 0xFFFFFF;
        }
    }
    uint32_t crc = 0;
    for (int i = 0; i < bytes - 3; i++) crc = ((crc << 8) & 0xFFFFFF) ^ crc_table[((crc >> 16) ^ msg[i]) & 0xFF];
    uint32_t parity = (uint32_t)msg[bytes - 3] << 16 | (uint32_t)msg[bytes - 2] << 8 | msg[bytes - 1];
    return crc ^ parity;
}

int msid_modes_check_extended(uint8_t msg[14])
{
    modes_init_tables();
    uint32_t s = msid_modes_crc(msg, 14);
    if (!s) return 1;
    for (int bit = 5; bit < 112; bit++)          /* never repair the downlink format */
        if (single_bit_syn[bit] == s) { msg[bit / 8] ^= (uint8_t)(0x80 >> (bit % 8)); return 1; }
    return 0;
}

struct msid_modes {
    msid_modes_cb cb;
    void   *ctx;
    float  *m;          /* magnitudes: carried tail + new block */
    size_t  len, cap;
    uint64_t preambles, good;
};

msid_modes *msid_modes_new(msid_modes_cb cb, void *ctx)
{
    msid_modes *m = calloc(1, sizeof *m);
    if (!m) return NULL;
    m->cb = cb; m->ctx = ctx;
    modes_init_tables();
    return m;
}

void msid_modes_free(msid_modes *m) { if (m) { free(m->m); free(m); } }
void msid_modes_stats(const msid_modes *m, uint64_t *pre, uint64_t *good)
{
    if (pre) *pre = m ? m->preambles : 0;
    if (good) *good = m ? m->good : 0;
}

/* 6 samples per microsecond: preamble pulses at 0, 1, 3.5 and 4.5 us, then 112 one-us bits
 * (pulse in the first half = 1, second half = 0). */
static void modes_scan(msid_modes *ms, size_t total);

void msid_modes_process_iq(msid_modes *ms, const float *iq, size_t n)
{
    if (!ms || !iq) return;
    if (!grow(&ms->m, &ms->cap, ms->len + n)) return;
    float *m = ms->m + ms->len;
#if defined(MSID_VDSP)
    vDSP_vdist(iq, 2, iq + 1, 2, m, 1, n);     /* sqrt(i^2 + q^2) */
#else
    for (size_t k = 0; k < n; k++) {
        float i = iq[2 * k], q = iq[2 * k + 1];
        m[k] = sqrtf(i * i + q * q);
    }
#endif
    modes_scan(ms, ms->len + n);
}

void msid_modes_process_mag(msid_modes *ms, const float *mag, size_t n)
{
    if (!ms || !mag) return;
    if (!grow(&ms->m, &ms->cap, ms->len + n)) return;
    memcpy(ms->m + ms->len, mag, n * sizeof(float));
    modes_scan(ms, ms->len + n);
}

static void modes_scan(msid_modes *ms, size_t total)
{
    float *m = ms->m;
    const int spu = 6, half = 3;
    const size_t need = (8 + 112) * spu + 2;
    if (total <= need) { ms->len = total; return; }
    size_t last = total - need, k = 0;
    #define W(us) (m[k + (size_t)((us) * spu)] + m[k + (size_t)((us) * spu) + 1] + m[k + (size_t)((us) * spu) + 2])
    while (k < last) {
        float p0 = m[k] + m[k + 1] + m[k + 2];
        if (p0 < 1e-6f || m[k + 1] < m[k + 4] * 1.4f) { k++; continue; }
        float h[4] = { W(0), W(1), W(3.5), W(4.5) };
        float l[11] = { W(0.5), W(1.5), W(2), W(2.5), W(3), W(5), W(5.5), W(6), W(6.5), W(7), W(7.5) };
        float hmin = h[0], lmax = l[0], lsum = 0;
        for (int i = 1; i < 4; i++) if (h[i] < hmin) hmin = h[i];
        for (int i = 0; i < 11; i++) { if (l[i] > lmax) lmax = l[i]; lsum += l[i]; }
        if (!(hmin > lmax && hmin > 2.0f * lsum / 11)) { k++; continue; }
        ms->preambles++;
        size_t start = k + 8 * spu;
        uint8_t msg[14] = { 0 };
        for (int b = 0; b < 112; b++) {
            const float *a = m + start + (size_t)b * spu;
            float x = a[0] + a[1] + a[2], y = a[half] + a[half + 1] + a[half + 2];
            if (x > y) msg[b / 8] |= (uint8_t)(0x80 >> (b % 8));
        }
        int df = msg[0] >> 3;
        if ((df == 17 || df == 18) && msid_modes_check_extended(msg)) {
            ms->good++;
            if (ms->cb) ms->cb(msg, (h[0] + h[1] + h[2] + h[3]) / 12, ms->ctx);
            k += 120 * spu;
            continue;
        }
        k++;
    }
    #undef W
    memmove(m, m + last, (total - last) * sizeof(float));
    ms->len = total - last;
}

/* ------------------------------------------------------------------------- */
/* RDS                                                                         */
/*
 * RDS rides on a 57 kHz subcarrier (three times the stereo pilot) as BPSK at
 * 1187.5 bit/s, biphase coded and differentially encoded. Mix 57 kHz to 0 Hz,
 * low-pass, decimate to 24 kHz, integrate each half bit and subtract (the
 * biphase matched filter), and read each bit as the phase change from the bit
 * before, projected on a carrier phase estimated from the squared symbols. Bit
 * timing: 20 candidate phases run side by side and the one with the most energy
 * wins. Blocks of 26 bits are checked against the (26,16) code and its offset
 * words (bursts of up to 2 bits are repaired), then assembled into groups; 0A/0B
 * carry the station name and 2A/2B the radio text.
 */

#define RDS_DECIM   10
#define RDS_RATE    (MSID_MPX_RATE / RDS_DECIM)          /* 24 kHz */
#define RDS_BITLEN  (RDS_RATE / 1187.5)                   /* 20.21 samples */
#define RDS_PHASES  20
#define RDS_NCO     80                                    /* 57 kHz repeats every 80 samples at 240 kHz */

struct msid_rds {
    float   nco_c[RDS_NCO], nco_s[RDS_NCO];
    int     nco_i;
    decim_t lp_re, lp_im;
    float  *mr, *mi;
    size_t  mcap_r, mcap_i;

    float  *br, *bi;                 /* decimated baseband; buf[0] is absolute sample buf_start */
    size_t  blen, bcap_r, bcap_i;
    long long buf_start, next_bit;
    double  energy[RDS_PHASES];
    float   prev_r[RDS_PHASES], prev_i[RDS_PHASES];
    int     best;
    float   sq_re, sq_im;

    uint32_t reg;
    int     bits_since_block, synced, expected, bad_blocks;
    long long bit_count;
    long long hunt_pos[16];
    int     hunt_idx[16], nhunt;
    uint16_t group[4];
    int     have[4];

    char    ps[8];
    uint8_t ps_seen;
    uint16_t ps_last[4];
    int     ps_last_ok[4];
    char    rt[64];
    uint16_t rt_seen;
    uint8_t rt_last[16][4];
    int     rt_last_n[16];
    int     rt_ab, rt_end;           /* -1 = unknown */
    int     have_last_pi;
    uint16_t last_pi;

    msid_rds_info_t info;
};

static const uint16_t rds_offsets[5] = { 0x0FC, 0x198, 0x168, 0x350, 0x1B4 };

uint16_t msid_rds_checkword(uint16_t data)
{
    uint32_t r = (uint32_t)data << 10;
    for (int bit = 25; bit >= 10; bit--)
        if (r & (1u << bit)) r ^= 0x5B9u << (bit - 10);
    return (uint16_t)(r & 0x3FF);
}

static int rds_block_type(uint32_t block)
{
    uint16_t syn = (uint16_t)((block & 0x3FF) ^ msid_rds_checkword((uint16_t)(block >> 10)));
    for (int i = 0; i < 5; i++) if (rds_offsets[i] == syn) return i;
    return -1;
}

static int rds_ok(uint32_t b, const int *want, int nwant)
{
    uint16_t syn = (uint16_t)((b & 0x3FF) ^ msid_rds_checkword((uint16_t)(b >> 10)));
    for (int i = 0; i < nwant; i++) if (rds_offsets[want[i]] == syn) return 1;
    return 0;
}

/* data of a block checking against one of the wanted offsets, as received or with
 * a burst of 1-2 bits fixed (one wrong symbol is two adjacent wrong bits after
 * differential decoding; the code corrects bursts up to 5 bits, so this is safe) */
static int rds_correct(uint32_t block, const int *want, int nwant, uint16_t *data)
{
    if (rds_ok(block, want, nwant)) { *data = (uint16_t)(block >> 10); return 1; }
    for (int k = 0; k < 26; k++) if (rds_ok(block ^ (1u << k), want, nwant)) { *data = (uint16_t)((block ^ (1u << k)) >> 10); return 1; }
    for (int k = 0; k < 25; k++) if (rds_ok(block ^ (3u << k), want, nwant)) { *data = (uint16_t)((block ^ (3u << k)) >> 10); return 1; }
    return 0;
}

msid_rds *msid_rds_new(void)
{
    msid_rds *r = calloc(1, sizeof *r);
    if (!r) return NULL;
    for (int k = 0; k < RDS_NCO; k++) {
        double p = 2 * M_PI * 57000.0 * k / MSID_MPX_RATE;
        r->nco_c[k] = (float)cos(p); r->nco_s[k] = (float)-sin(p);
    }
    if (!decim_init(&r->lp_re, 401, 2400, MSID_MPX_RATE, RDS_DECIM) || !decim_init(&r->lp_im, 401, 2400, MSID_MPX_RATE, RDS_DECIM)) {
        msid_rds_free(r); return NULL;
    }
    msid_rds_reset(r);
    return r;
}

void msid_rds_free(msid_rds *r)
{
    if (!r) return;
    decim_free(&r->lp_re); decim_free(&r->lp_im);
    free(r->mr); free(r->mi); free(r->br); free(r->bi);
    free(r);
}

void msid_rds_reset(msid_rds *r)
{
    if (!r) return;
    decim_reset(&r->lp_re); decim_reset(&r->lp_im);
    r->nco_i = 0;
    r->blen = 0; r->buf_start = 0; r->next_bit = 0;
    memset(r->energy, 0, sizeof r->energy); memset(r->prev_r, 0, sizeof r->prev_r); memset(r->prev_i, 0, sizeof r->prev_i);
    r->best = 0; r->sq_re = r->sq_im = 0;
    r->reg = 0; r->bits_since_block = 0; r->synced = 0; r->expected = 0; r->bad_blocks = 0; r->bit_count = 0; r->nhunt = 0;
    memset(r->have, 0, sizeof r->have);
    memset(r->ps, ' ', sizeof r->ps); r->ps_seen = 0; memset(r->ps_last_ok, 0, sizeof r->ps_last_ok);
    memset(r->rt, ' ', sizeof r->rt); r->rt_seen = 0; memset(r->rt_last_n, 0, sizeof r->rt_last_n);
    r->rt_ab = -1; r->rt_end = -1;
    r->have_last_pi = 0;
    memset(&r->info, 0, sizeof r->info);
    r->info.pty = -1;
}

/* RDS character table to UTF-8; printable ASCII matches */
static size_t rds_utf8(uint8_t c, char *out)
{
    unsigned cp;
    switch (c) {
    case 0x91: cp = 0xE4; break;   /* ä */
    case 0x97: cp = 0xF6; break;   /* ö */
    case 0x99: cp = 0xFC; break;   /* ü */
    case 0x81: cp = 0xE0; break;   /* à */
    case 0x82: cp = 0xE9; break;   /* é */
    case 0x83: cp = 0xE8; break;   /* è */
    default:   cp = (c >= 0x20 && c <= 0x7E) ? c : ' ';
    }
    if (cp < 0x80) { out[0] = (char)cp; return 1; }
    out[0] = (char)(0xC0 | (cp >> 6)); out[1] = (char)(0x80 | (cp & 0x3F));
    return 2;
}

/* raw RDS chars -> trimmed UTF-8, double spaces collapsed */
static void rds_text(const char *src, int n, char *dst, size_t cap, int collapse)
{
    int a = 0, b = n;
    while (a < b && src[a] == ' ') a++;
    while (b > a && src[b - 1] == ' ') b--;
    size_t o = 0;
    for (int i = a; i < b && o + 3 < cap; i++) {
        if (collapse && src[i] == ' ' && i + 1 < b && src[i + 1] == ' ') continue;
        o += rds_utf8((uint8_t)src[i], dst + o);
    }
    dst[o] = 0;
}

static void rds_finish_group(msid_rds *r)
{
    if (!r->have[1]) goto done;
    uint16_t b = r->group[1];
    int type = b >> 12, version_b = (b >> 11) & 1;
    r->info.groups++;
    /* a programme code counts once it has arrived twice in a row */
    int has_code = r->have[0] || (version_b && r->have[2]);
    if (has_code) {
        uint16_t code = r->have[0] ? r->group[0] : r->group[2];
        if (r->have_last_pi && code == r->last_pi) { r->info.pi = code; r->info.has_pi = 1; }
        r->last_pi = code; r->have_last_pi = 1;
    }
    r->info.pty = (b >> 5) & 0x1F;
    r->info.traffic_program = (b >> 10) & 1;

    if (type == 0) {
        if (!r->have[3]) goto done;
        uint16_t d = r->group[3];
        int seg = b & 3;
        /* text is taken once a segment has arrived twice the same: on a weak station
         * error correction now and then "fixes" a block wrongly */
        int same = r->ps_last_ok[seg] && r->ps_last[seg] == d;
        r->ps_last[seg] = d; r->ps_last_ok[seg] = 1;
        if (!same) goto done;
        r->ps[seg * 2] = (char)(d >> 8); r->ps[seg * 2 + 1] = (char)(d & 0xFF);
        r->ps_seen |= (uint8_t)(1 << seg);
        if (r->ps_seen == 0xF) {
            char name[sizeof r->info.station_name];
            rds_text(r->ps, 8, name, sizeof name, 0);
            if (name[0]) { memcpy(r->info.station_name, name, sizeof name); r->info.has_station_name = 1; }
            r->ps_seen = (uint8_t)(1 << seg);   /* keep following a scrolling name */
        }
    } else if (type == 2) {
        int ab = (b >> 4) & 1;
        if (r->rt_ab >= 0 && r->rt_ab != ab) {
            memset(r->rt, ' ', sizeof r->rt); r->rt_seen = 0; r->rt_end = -1;
            memset(r->rt_last_n, 0, sizeof r->rt_last_n);
        }
        r->rt_ab = ab;
        int seg = b & 0xF, n;
        uint8_t ch[4];
        if (!version_b) {
            if (!r->have[2] || !r->have[3]) goto done;
            ch[0] = (uint8_t)(r->group[2] >> 8); ch[1] = (uint8_t)r->group[2];
            ch[2] = (uint8_t)(r->group[3] >> 8); ch[3] = (uint8_t)r->group[3];
            n = 4;
        } else {
            if (!r->have[3]) goto done;
            ch[0] = (uint8_t)(r->group[3] >> 8); ch[1] = (uint8_t)r->group[3];
            n = 2;
        }
        int same = r->rt_last_n[seg] == n && !memcmp(r->rt_last[seg], ch, (size_t)n);
        memcpy(r->rt_last[seg], ch, (size_t)n); r->rt_last_n[seg] = n;
        if (!same) goto done;
        int base = seg * n;
        for (int i = 0; i < n && base + i < 64; i++) {
            if (ch[i] == 0x0D) { if (r->rt_end < 0 || base + i < r->rt_end) r->rt_end = base + i; break; }
            r->rt[base + i] = (char)ch[i];
        }
        r->rt_seen |= (uint16_t)(1 << seg);
        int length = r->rt_end >= 0 ? r->rt_end : (version_b ? 32 : 64);
        int needed = (length + n - 1) / n;
        uint16_t mask = needed >= 16 ? 0xFFFF : (uint16_t)((1 << needed) - 1);
        if ((r->rt_seen & mask) == mask) {
            char text[sizeof r->info.radio_text];
            rds_text(r->rt, length, text, sizeof text, 1);
            if (text[0]) { memcpy(r->info.radio_text, text, sizeof text); r->info.has_radio_text = 1; }
        }
    }
done:
    memset(r->have, 0, sizeof r->have);
}

static void rds_accept(msid_rds *r, int idx, uint16_t data)
{
    if (idx == 0) memset(r->have, 0, sizeof r->have);
    r->group[idx] = data; r->have[idx] = 1;
}

static void rds_push_bit(msid_rds *r, uint32_t bit)
{
    r->reg = ((r->reg << 1) | bit) & 0x3FFFFFF;
    r->bits_since_block++;
    r->bit_count++;
    if (!r->synced) {
        /* a random word passes one of the five checks about once in 200 bits, so sync
         * needs two good blocks a whole number of blocks apart, in sequence */
        int t = rds_block_type(r->reg);
        if (t < 0) return;
        int idx = t == 4 ? 3 : t == 3 ? 2 : t;
        for (int h = 0; h < r->nhunt; h++) {
            long long d = r->bit_count - r->hunt_pos[h];
            if (d % 26 == 0 && d / 26 <= 6 && (r->hunt_idx[h] + d / 26) % 4 == idx) {
                r->synced = 1; r->bad_blocks = 0; r->bits_since_block = 0;
                memset(r->have, 0, sizeof r->have);
                rds_accept(r, idx, (uint16_t)(r->reg >> 10));
                r->expected = (idx + 1) % 4;
                r->nhunt = 0;
                return;
            }
        }
        int w = 0;
        for (int h = 0; h < r->nhunt; h++)
            if (r->bit_count - r->hunt_pos[h] <= 26 * 6) { r->hunt_pos[w] = r->hunt_pos[h]; r->hunt_idx[w] = r->hunt_idx[h]; w++; }
        r->nhunt = w;
        if (r->nhunt < 16) { r->hunt_pos[r->nhunt] = r->bit_count; r->hunt_idx[r->nhunt] = idx; r->nhunt++; }
        return;
    }
    if (r->bits_since_block != 26) return;
    r->bits_since_block = 0;
    int idx = r->expected, want[2], nwant = 1;
    want[0] = idx == 3 ? 4 : idx;
    if (idx == 2) { want[1] = 3; nwant = 2; }
    uint16_t data;
    if (rds_correct(r->reg, want, nwant, &data)) {
        r->bad_blocks = r->bad_blocks > 2 ? r->bad_blocks - 2 : 0;
        rds_accept(r, idx, data);
    } else {
        r->bad_blocks++;
        r->info.errors++;
        if (idx == 0) memset(r->have, 0, sizeof r->have);
        if (r->bad_blocks > 20) r->synced = 0;   /* lost it: hunt for a block again */
    }
    if (idx == 3) rds_finish_group(r);
    r->expected = (idx + 1) % 4;
}

static void rds_bits(msid_rds *r)
{
    const double L = RDS_BITLEN;
    for (;;) {
        /* candidate j starts bit n at n*L + j*L/P; the last needs up to (n+2)*L */
        long long end = (long long)((double)(r->next_bit + 2) * L) + 2;
        if (end - r->buf_start > (long long)r->blen) break;
        for (int j = 0; j < RDS_PHASES; j++) {
            double s = (double)r->next_bit * L + j * L / RDS_PHASES;
            long long a = llround(s) - r->buf_start, m = llround(s + L / 2) - r->buf_start, e = llround(s + L) - r->buf_start;
            float re = 0, im = 0;
            for (long long k = a; k < m; k++) { re += r->br[k]; im += r->bi[k]; }
            for (long long k = m; k < e; k++) { re -= r->br[k]; im -= r->bi[k]; }
            r->energy[j] = 0.995 * r->energy[j] + 0.005 * (double)(re * re + im * im);
            if (j == r->best) {
                /* carrier phase from the squared symbols (squaring removes BPSK data), over
                 * about 30 bits; projecting on it beats comparing raw neighbours by ~2 dB */
                r->sq_re = 0.97f * r->sq_re + 0.03f * (re * re - im * im);
                r->sq_im = 0.97f * r->sq_im + 0.03f * (2 * re * im);
                float th = 0.5f * atan2f(r->sq_im, r->sq_re), c = cosf(th), sn = sinf(th);
                float now = re * c + im * sn, before = r->prev_r[j] * c + r->prev_i[j] * sn;
                float dotv = fabsf(r->sq_re) + fabsf(r->sq_im) > 0 ? now * before : re * r->prev_r[j] + im * r->prev_i[j];
                rds_push_bit(r, dotv < 0 ? 1 : 0);
            }
            r->prev_r[j] = re; r->prev_i[j] = im;
        }
        r->next_bit++;
        if (r->next_bit % 64 == 0) {
            /* re-pick the timing phase; hysteresis avoids flapping between neighbours */
            int top = 0;
            for (int j = 1; j < RDS_PHASES; j++) if (r->energy[j] > r->energy[top]) top = j;
            if (r->energy[top] > r->energy[r->best] * 1.15) r->best = top;
        }
        long long keep = (long long)((double)r->next_bit * L) - 4 - r->buf_start;
        if (keep > 4096) {
            memmove(r->br, r->br + keep, (r->blen - (size_t)keep) * sizeof(float));
            memmove(r->bi, r->bi + keep, (r->blen - (size_t)keep) * sizeof(float));
            r->blen -= (size_t)keep; r->buf_start += keep;
        }
    }
}

void msid_rds_process(msid_rds *r, const float *mpx, size_t n)
{
    if (!r || !mpx || !n) return;
    if (!grow(&r->mr, &r->mcap_r, n) || !grow(&r->mi, &r->mcap_i, n)) return;
    int i = r->nco_i;
    for (size_t k = 0; k < n; k++) {
        r->mr[k] = mpx[k] * r->nco_c[i];
        r->mi[k] = mpx[k] * r->nco_s[i];
        if (++i == RDS_NCO) i = 0;
    }
    r->nco_i = i;
    size_t room = r->blen + n / RDS_DECIM + 2;
    if (!grow(&r->br, &r->bcap_r, room) || !grow(&r->bi, &r->bcap_i, room)) return;
    size_t got = decim_run(&r->lp_re, r->mr, n, r->br + r->blen);
    decim_run(&r->lp_im, r->mi, n, r->bi + r->blen);
    r->blen += got;
    rds_bits(r);
}

void msid_rds_info(const msid_rds *r, msid_rds_info_t *info)
{
    if (!info) return;
    if (r) *info = r->info; else { memset(info, 0, sizeof *info); info->pty = -1; }
}

const char *msid_rds_pty_name(int pty)
{
    static const char *names[32] = {
        "None", "News", "Current affairs", "Information", "Sport", "Education", "Drama", "Culture",
        "Science", "Varied", "Pop music", "Rock music", "Easy listening", "Light classical",
        "Serious classical", "Other music", "Weather", "Finance", "Children's programmes",
        "Social affairs", "Religion", "Phone-in", "Travel", "Leisure", "Jazz music", "Country music",
        "National music", "Oldies music", "Folk music", "Documentary", "Alarm test", "Alarm" };
    return pty >= 0 && pty < 32 ? names[pty] : NULL;
}
