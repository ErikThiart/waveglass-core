// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * msi_txtest: tests the receiver against a known nearby transmitter (a handheld on
 * low power, keyed by a person). It runs on its own, moving through phases as it
 * hears the transmitter key up:
 *
 *   A  listen on F1: two key-ups of 3 s or more (the first is used for a gain sweep)
 *   B  listen on F2: the same
 *   C  scan a 20 MHz span around F1 with the settle hold and count short bursts
 *
 * Listening: 2.4 MS/s, tuned 200 kHz above the channel, fixed gain 20, AGC off.
 * Every 100 ms it logs the ADC peak and RMS, the channel power and squelch from the
 * NFM demodulator, and the signal found by msid_detect (frequency error, SNR).
 * Audio goes to txtest-<MHz>.wav. Gain sweep: 0..102 dB in 6 dB steps, 150 ms each,
 * channel power from the last 100 ms of each step.
 *
 *   msi_txtest F1_HZ F2_HZ [minutes]
 */
#define _GNU_SOURCE
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "msi2500.h"
#include "msi2500_dsp.h"

#define RING (8u << 20)
static int16_t *ring;
static size_t head, tail;
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;
static msi_dev *dev;

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static void on_iq(const int16_t *iq, size_t n, void *ctx)
{
    (void)ctx;
    size_t v = 2 * n;
    pthread_mutex_lock(&lk);
    for (size_t i = 0; i < v; i++) ring[(head + i) % RING] = iq[i];
    head += v;
    if (head - tail > RING) tail = head - RING;
    pthread_mutex_unlock(&lk);
}

static void discard(void) { pthread_mutex_lock(&lk); tail = head; pthread_mutex_unlock(&lk); }

static int rd(float *out, size_t n, double timeout)
{
    double end = now() + timeout;
    for (;;) {
        pthread_mutex_lock(&lk);
        if (head - tail >= 2 * n) {
            for (size_t i = 0; i < 2 * n; i++) out[i] = ring[(tail + i) % RING] / 32768.0f;
            tail += 2 * n;
            pthread_mutex_unlock(&lk);
            return 1;
        }
        pthread_mutex_unlock(&lk);
        if (now() > end) return 0;
        usleep(1000);
    }
}

typedef struct { FILE *f; unsigned frames; } wav_t;
static void wav_hdr(wav_t *w)
{
    unsigned d = w->frames * 2, r = 48000, br = 96000;
    unsigned short pcm = 1, ch = 1, ba = 2, bits = 16;
    unsigned riff = 36 + d, fmt = 16;
    fseek(w->f, 0, SEEK_SET);
    fwrite("RIFF", 1, 4, w->f); fwrite(&riff, 4, 1, w->f); fwrite("WAVEfmt ", 1, 8, w->f);
    fwrite(&fmt, 4, 1, w->f); fwrite(&pcm, 2, 1, w->f); fwrite(&ch, 2, 1, w->f); fwrite(&r, 4, 1, w->f);
    fwrite(&br, 4, 1, w->f); fwrite(&ba, 2, 1, w->f); fwrite(&bits, 2, 1, w->f);
    fwrite("data", 1, 4, w->f); fwrite(&d, 4, 1, w->f);
    fseek(w->f, 0, SEEK_END);
}

static int restart(double rate, int settle)
{
    msi_stop_rx(dev);
    msi_set_sample_rate(dev, (uint32_t)rate);
    msi_set_settle_hold(dev, settle, 0);
    discard();
    return msi_start_rx(dev, on_iq, NULL) == MSI_OK;
}

/* Listen on f until two key-ups of 3 s or more have been heard. */
static void listen_phase(double f, double deadline)
{
    const double rate = 2400000, off = 200000;
    const int fft = 8192;
    msi_set_agc(dev, 0, 0);
    msi_set_gain(dev, 20);
    msi_set_frequency(dev, (uint64_t)(f + off));
    restart(rate, 0);

    msid_demod *dm = msid_demod_new(rate);
    msid_demod_set_mode(dm, MSID_NFM, 12500);
    msid_demod_set_offset(dm, -off);
    msid_spectrum *sp = msid_spectrum_new((unsigned)fft);
    char name[64]; snprintf(name, sizeof name, "txtest-%.3f.wav", f / 1e6);
    wav_t w = { fopen(name, "wb"), 0 }; wav_hdr(&w);

    const size_t blk = 240000;                     /* 100 ms */
    float *iq = malloc(sizeof(float) * 2 * blk), audio[6000], db[8192], floor_db[8192];
    int16_t pcm[6000];
    double t0 = now();
    float noise = 0; int nnoise = 0;
    int keyups = 0, on = 0, swept = 0; double on_since = 0;
    printf("\n# listen %.4f MHz (centre %.4f), gain 20, 2.4 MS/s\n", f / 1e6, (f + off) / 1e6);
    printf("# t_s  peak_dbfs rms_dbfs ch_dbfs squelch det_err_hz det_snr det_bw_hz state\n");

    while (now() < deadline && keyups < 2) {
        if (!rd(iq, blk, 1)) { printf("# no samples\n"); break; }
        size_t na = msid_demod_process(dm, iq, blk, audio, 6000);
        for (size_t i = 0; i < na; i++) pcm[i] = (int16_t)lrintf(fmaxf(-1, fminf(1, audio[i])) * 32767);
        fwrite(pcm, 2, na, w.f); w.frames += (unsigned)na;
        float ch = msid_demod_channel_power(dm);
        float rms, peak; msi_get_level(dev, &rms, &peak);
        double t = now() - t0;

        if (t < 2 && !on) { noise += ch; nnoise++; continue; }    /* first 2 s: the channel's noise */
        float nf = nnoise ? noise / nnoise : -90;
        static int sq_set; if (!sq_set) { sq_set = 1; msid_demod_set_squelch(dm, nf + 10); printf("# channel noise %.1f dBFS, squelch at %.1f\n", nf, nf + 10); }

        /* where is the signal, exactly */
        msid_spectrum_average(sp, iq, 16, db);
        double bin = rate / fft;
        msid_detect_params_t p = { bin, fft / 10, fft - fft / 10, (int)(10000 / bin), 12, 64, 6 };
        msid_signal_t s[64];
        int ns = msid_detect(db, fft, &p, floor_db, s, 64);
        double err = NAN, snr = NAN, bw = NAN;
        for (int i = 0; i < ns; i++) {
            double fs = f + off + (s[i].centre_bin - fft / 2) * bin;
            if (fabs(fs - f) < 20000 && (isnan(snr) || s[i].snr_db > snr)) { err = fs - f; snr = s[i].snr_db; bw = s[i].bandwidth_hz; }
        }

        int keyed = ch > nf + 15;
        if (keyed && !on) { on = 1; on_since = t; }
        if (!keyed && on) {
            on = 0;
            double len = t - on_since;
            printf("# key-up %.1f s long\n", len);
            if (len >= 3) keyups++;
        }
        printf("%6.1f %7.1f %7.1f %7.1f %d %8.0f %6.1f %7.0f %s\n", t, peak, rms, ch, msid_demod_squelch_open(dm),
               err, snr, bw, keyed ? "ON" : "-");

        /* gain sweep inside the first long key-up */
        if (keyed && !swept && t - on_since > 1.5) {
            swept = 1;
            printf("# gain sweep: requested_db channel_dbfs adc_peak_dbfs reported_gain\n");
            for (int g = 0; g <= 102; g += 6) {
                msi_set_gain(dev, g);
                discard();
                rd(iq, 120000, 1);                  /* 50 ms to settle */
                rd(iq, 240000, 1);                  /* 100 ms measured */
                double pw = 0;
                for (size_t i = 0; i < 2 * 240000; i += 2) {
                    /* power of the strongest component: total power (the carrier dominates) */
                    pw += iq[i] * iq[i] + iq[i + 1] * iq[i + 1];
                }
                msi_get_level(dev, &rms, &peak);
                printf("GAIN %3d %7.2f %7.1f %3d\n", g, 10 * log10(pw / 240000 + 1e-20), peak, msi_get_gain(dev));
            }
            msi_set_gain(dev, 20);
            discard();
        }
        fflush(stdout);
    }
    wav_hdr(&w); fclose(w.f);
    printf("# audio in %s\n", name);
    free(iq);
    msid_spectrum_free(sp);
    msid_demod_free(dm);
}

/* Scan 20 MHz around f with the settle hold; report each hop that sees f. */
static void scan_phase(double f, double deadline)
{
    const double rate = 7200000, usable = rate * 0.78;
    const int fft = 8192, avg = 16;
    msi_set_gain(dev, 20);
    restart(rate, 1);
    msid_spectrum *sp = msid_spectrum_new((unsigned)fft);
    float *iq = malloc(sizeof(float) * 2 * fft * avg), db[8192];
    double hops[8]; int nh = 0;
    for (double c = f - 10e6 + usable / 2; c - usable / 2 < f + 10e6 && nh < 8; c += usable) hops[nh++] = c + 6250;
    printf("\n# scan %.1f-%.1f MHz, %d hops, watching %.4f MHz\n", (f - 10e6) / 1e6, (f + 10e6) / 1e6, nh, f / 1e6);
    double t0 = now(), last_hit = -100, sweep_start = now();
    int bursts = 0, sweeps = 0;
    double sweep_time = 0;
    while (now() < deadline && bursts < 10) {
        sweep_start = now();
        for (int h = 0; h < nh; h++) {
            msi_set_frequency(dev, (uint64_t)hops[h]);
            discard();
            if (!rd(iq, (size_t)fft * avg, 0.5)) continue;
            msid_spectrum_average(sp, iq, avg, db);
            double bin = rate / fft;
            int lo = (int)(fft * 0.11), hi = fft - lo;
            msid_detect_params_t p = { bin, lo, hi, (int)(20000 / bin), 12, 64, 6 };
            msid_signal_t s[256];
            int ns = msid_detect(db, fft, &p, NULL, s, 256);
            for (int i = 0; i < ns; i++) {
                double fs = hops[h] + (s[i].centre_bin - fft / 2) * bin;
                if (fabs(fs - f) > 6000) continue;
                double t = now() - t0;
                if (t - last_hit > 2) { bursts++; printf("BURST %d at %.2f s (err %.0f Hz, snr %.1f dB)\n", bursts, t, fs - f, s[i].snr_db); }
                else printf("  hit %.2f s\n", t);
                last_hit = t;
            }
        }
        sweeps++;
        sweep_time += now() - sweep_start;
        fflush(stdout);
    }
    printf("# %d bursts detected, %d sweeps, %.0f ms per sweep (the revisit time)\n", bursts, sweeps, 1000 * sweep_time / (sweeps ? sweeps : 1));
    uint64_t retunes, held; msi_get_retune_stats(dev, &retunes, &held);
    msi_stats_t st; msi_get_stats(dev, &st);
    printf("# retunes %llu, samples held %llu, samples lost %llu\n", (unsigned long long)retunes, (unsigned long long)held,
           (unsigned long long)st.samples_lost);
    free(iq);
    msid_spectrum_free(sp);
}

int main(int argc, char **argv)
{
    if (argc < 3) { fprintf(stderr, "usage: msi_txtest F1_HZ F2_HZ [minutes]\n"); return 2; }
    double f1 = atof(argv[1]), f2 = atof(argv[2]), minutes = argc > 3 ? atof(argv[3]) : 15;
    ring = malloc(sizeof(int16_t) * RING);
    int r = msi_open(&dev, 0);
    if (r) { fprintf(stderr, "open: %s\n", msi_strerror(r)); return 1; }
    msi_set_sample_rate(dev, 2400000);
    msi_set_iq_correction(dev, 1);
    if (msi_start_rx(dev, on_iq, NULL)) { fprintf(stderr, "start failed\n"); return 1; }
    double end = now() + minutes * 60;
    printf("# msi_txtest, driver %s\n", msi_version());
    listen_phase(f1, end);
    listen_phase(f2, end);
    scan_phase(f1, end);
    msi_stop_rx(dev);
    msi_close(dev);
    return 0;
}
