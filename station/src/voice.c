/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Cleaning a recording up for the transcriber. The recording itself is kept as
 * it was received; this makes a separate copy for whisper.cpp:
 *
 *   1. voice band: 250 Hz high-pass and 3.4 kHz low-pass (two Butterworth biquads each)
 *   2. RNNoise (https://github.com/xiph/rnnoise, BSD): a small recurrent network that
 *      removes noise from speech, run at 48 kHz on 10 ms frames. It also gives a
 *      voice probability per frame, kept as a measurement. Loaded at run time from
 *      librnnoise.so (the station's whisper/ folder, or the system); skipped if absent.
 *   3. level: the loud part of the speech is brought to -20 dBFS (at most +30 dB),
 *      with the peaks held below full scale.
 *
 * Environment switches for the experiments in docs/research/log.md:
 * WG_NO_BANDLIMIT, WG_RNNOISE (on), WG_NO_AGC, WG_DUMP48 (RNNoise output, raw 48 kHz).
 */
#define _GNU_SOURCE
#include "station.h"

#include <dlfcn.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* ---- RNNoise, loaded at run time ---- */

typedef struct DenoiseState DenoiseState;
static struct {
    int tried, ok;
    DenoiseState *(*create)(void *model);
    void (*destroy)(DenoiseState *);
    float (*process)(DenoiseState *, float *out, const float *in);
} RN;
static pthread_mutex_t rn_lock = PTHREAD_MUTEX_INITIALIZER;

static int rnnoise_load(void)
{
    pthread_mutex_lock(&rn_lock);
    if (!RN.tried) {
        RN.tried = 1;
        char p[1200];
        snprintf(p, sizeof p, "%s/whisper/librnnoise.so", S.dir);
        const char *names[] = { p, "librnnoise.so.0", "librnnoise.so", NULL };
        void *h = NULL;
        for (int i = 0; names[i] && !h; i++) h = dlopen(names[i], RTLD_NOW | RTLD_LOCAL);
        if (h) {
            *(void **)&RN.create = dlsym(h, "rnnoise_create");
            *(void **)&RN.destroy = dlsym(h, "rnnoise_destroy");
            *(void **)&RN.process = dlsym(h, "rnnoise_process_frame");
            RN.ok = RN.create && RN.destroy && RN.process;
        }
    }
    pthread_mutex_unlock(&rn_lock);
    return RN.ok;
}

int voice_have_rnnoise(void) { return rnnoise_load(); }

/* ---- filters ---- */

typedef struct { double b0, b1, b2, a1, a2, z1, z2; } biquad;

static biquad bq(int highpass, double fc, double fs, double q)
{
    double w = 2 * M_PI * fc / fs, c = cos(w), al = sin(w) / (2 * q), a0 = 1 + al;
    biquad f = { 0 };
    if (highpass) { f.b0 = (1 + c) / 2; f.b1 = -(1 + c); f.b2 = (1 + c) / 2; }
    else          { f.b0 = (1 - c) / 2; f.b1 = 1 - c;    f.b2 = (1 - c) / 2; }
    f.b0 /= a0; f.b1 /= a0; f.b2 /= a0;
    f.a1 = -2 * c / a0; f.a2 = (1 - al) / a0;
    return f;
}

static inline float run(biquad *f, float x)
{
    double y = f->b0 * x + f->z1;
    f->z1 = f->b1 * x - f->a1 * y + f->z2;
    f->z2 = f->b2 * x - f->a2 * y;
    return (float)y;
}

/* ---- WAV (the station's own: 16-bit mono PCM, 44-byte header) ---- */

static float *read_wav16(const char *path, size_t *n, int *rate)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    unsigned char h[44];
    if (fread(h, 1, 44, f) != 44 || memcmp(h, "RIFF", 4) || memcmp(h + 8, "WAVE", 4) || h[22] != 1 || h[34] != 16) { fclose(f); return NULL; }
    *rate = h[24] | h[25] << 8 | h[26] << 16 | h[27] << 24;
    fseek(f, 0, SEEK_END);
    long bytes = ftell(f) - 44;
    fseek(f, 44, SEEK_SET);
    if (bytes <= 0) { fclose(f); return NULL; }
    *n = (size_t)bytes / 2;
    int16_t *pcm = malloc(*n * 2);
    float *x = malloc(*n * sizeof(float));
    *n = fread(pcm, 2, *n, f);
    fclose(f);
    for (size_t i = 0; i < *n; i++) x[i] = pcm[i] / 32768.0f;
    free(pcm);
    return x;
}

static int write_wav16(const char *path, const float *x, size_t n, int rate)
{
    FILE *f = fopen(path, "wb");
    if (!f) return -1;
    uint32_t data = (uint32_t)(n * 2), riff = 36 + data, br = (uint32_t)rate * 2, sr = (uint32_t)rate;
    unsigned char h[44] = { 'R','I','F','F', 0,0,0,0, 'W','A','V','E', 'f','m','t',' ', 16,0,0,0, 1,0, 1,0,
                            0,0,0,0, 0,0,0,0, 2,0, 16,0, 'd','a','t','a', 0,0,0,0 };
    memcpy(h + 4, &riff, 4); memcpy(h + 24, &sr, 4); memcpy(h + 28, &br, 4); memcpy(h + 40, &data, 4);
    fwrite(h, 1, 44, f);
    for (size_t i = 0; i < n; i++) {
        float v = x[i] > 1 ? 1 : x[i] < -1 ? -1 : x[i];
        int16_t s = (int16_t)lrintf(v * 32767);
        fwrite(&s, 2, 1, f);
    }
    return fclose(f);
}

static float level_to(float *x, size_t n, float target_db)
{
    /* level of 20 ms frames; the loud part (90th percentile) goes to target_db,
       at most +30 dB, peaks below full scale */
    size_t nf = n / 320;
    if (!nf) return 0;
    float *lv = malloc(sizeof(float) * nf);
    float peak = 0;
    for (size_t f = 0; f < nf; f++) {
        double e = 0;
        for (size_t i = f * 320; i < (f + 1) * 320; i++) { e += (double)x[i] * x[i]; if (fabsf(x[i]) > peak) peak = fabsf(x[i]); }
        lv[f] = (float)(10 * log10(e / 320 + 1e-12));
    }
    for (size_t i = 1; i < nf; i++)
        for (size_t k = i; k > 0 && lv[k] < lv[k - 1]; k--) { float t = lv[k]; lv[k] = lv[k - 1]; lv[k - 1] = t; }
    float loud = lv[nf * 9 / 10];
    free(lv);
    float g = powf(10, fminf(30, target_db - loud) / 20);
    if (peak * g > 0.9f) g = 0.9f / fmaxf(peak, 1e-6f);   /* (soft clipping instead garbled words) */
    for (size_t i = 0; i < n; i++) x[i] *= g;
    return 20 * log10f(g);
}

/* ---- the chain ---- */

int voice_prepare(const char *in, const char *out, voice_stats_t *st)
{
    memset(st, 0, sizeof *st);
    size_t n; int rate;
    float *x = read_wav16(in, &n, &rate);
    if (!x) return -1;
    if (rate != 16000 || n < 1600) { free(x); return -1; }

    if (!getenv("WG_NO_BANDLIMIT")) {
        biquad h1 = bq(1, 250, rate, 0.5412), h2 = bq(1, 250, rate, 1.3066);
        biquad l1 = bq(0, 3400, rate, 0.5412), l2 = bq(0, 3400, rate, 1.3066);
        for (size_t i = 0; i < n; i++) x[i] = run(&l2, run(&l1, run(&h2, run(&h1, x[i]))));
        st->bandlimited = 1;
    }

    /* level before RNNoise too: it was trained on speech at ordinary levels, and quiet
       handheld speech (-40 dBFS) came out of it with words missing */
    if (!getenv("WG_NO_AGC")) { st->gain_db = level_to(x, n, -20); st->agc = 1; }

    /* RNNoise is off unless WG_RNNOISE=1: on radio speech it removed words (see the
       research log, 2026-12-03), so it stays an experiment */
    if (getenv("WG_RNNOISE") && !getenv("WG_NO_RNNOISE") && rnnoise_load()) {
        /* 16 -> 48 kHz (linear, then the 3.4 kHz low-pass above keeps it clean), 480-sample
           frames at the int16 scale RNNoise expects, and back to 16 kHz */
        DenoiseState *d = RN.create(NULL);
        float fin[480], fout[480];
        size_t frames = n * 3 / 480;
        FILE *dump = getenv("WG_DUMP48") ? fopen(getenv("WG_DUMP48"), "wb") : NULL;
        double vad = 0, speechy = 0;
        biquad a1 = bq(0, 3800, 48000, 0.5412), a2 = bq(0, 3800, 48000, 1.3066);
        for (size_t fr = 0; fr < frames; fr++) {
            for (int k = 0; k < 480; k++) {
                size_t j = fr * 480 + (size_t)k;          /* 48 kHz index */
                size_t i = j / 3; double t = (j % 3) / 3.0;
                float v = i + 1 < n ? (float)(x[i] * (1 - t) + x[i + 1] * t) : x[n - 1];
                fin[k] = v * 32768.0f;
            }
            float p = RN.process(d, fout, fin);
            if (dump) for (int k = 0; k < 480; k++) { int16_t q = (int16_t)fmaxf(-32767, fminf(32767, fout[k])); fwrite(&q, 2, 1, dump); }
            vad += p; if (p > 0.5f) speechy++;
            for (int k = 0; k < 480; k++) fout[k] = run(&a2, run(&a1, fout[k] / 32768.0f));
            for (int k = 0; k + 2 < 480; k += 3) {          /* 48 -> 16 kHz */
                size_t i = (fr * 480 + (size_t)k) / 3;
                if (i < n) x[i] = fout[k + 1];
            }
        }
        RN.destroy(d);
        if (dump) fclose(dump);
        st->rnnoise = 1;
        st->rn_vad_mean = frames ? (float)(vad / frames) : 0;
        st->rn_speech = frames ? (float)(speechy / frames) : 0;
    }

    if (st->rnnoise && !getenv("WG_NO_AGC")) st->gain_db += level_to(x, n, -20);

    int r = write_wav16(out, x, n, rate);
    free(x);
    return r;
}
