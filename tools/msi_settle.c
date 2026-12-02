// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * msi_settle: measure how the tuner behaves when it is retuned while
 * streaming, using the receiver's own 24 MHz reference harmonics as test
 * tones (96, 144 and 432 MHz are strong on every unit tested).
 *
 * For each pair of frequencies it hops back and forth, records the stream,
 * and for every hop reports:
 *   call     how long msi_set_frequency() took
 *   late     samples of the old frequency delivered after the call returned
 *   swing    how long the tone took from leaving the old offset to staying
 *            within 1.5 dB and 2 kHz of where it ends up
 *   bad      samples after the call returned that were not yet settled
 *
 *   msi_settle [-H settle_us] [-n hops] [-g gain]
 *     -H   turn on the settle hold (0 = the library's measured default)
 */
#define _DEFAULT_SOURCE
#include "msi2500.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define RATE   2048000.0
#define CHUNK  512
#define MAXS   (RATE * 40)

static int16_t *buf;
static volatile size_t total;

static void on_iq(const int16_t *iq, size_t n, void *ctx)
{
    (void)ctx;
    if (total + n > (size_t)MAXS) return;
    memcpy(buf + 2 * total, iq, n * 2 * sizeof(int16_t));
    total += n;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

/* Power (dB) of a tone at offset hz in one chunk, Hann-windowed, and the
   strongest frequency within +/-30 kHz of it. */
static void tone(const int16_t *s, double hz, double *db, double *peak_hz)
{
    double best = -1, best_hz = hz, at = 0;
    for (int k = -15; k <= 15; k++) {
        double f = hz + k * 2000.0, re = 0, im = 0;
        for (int i = 0; i < CHUNK; i++) {
            double w = 0.5 - 0.5 * cos(2 * M_PI * i / (CHUNK - 1));
            double ph = -2 * M_PI * f * i / RATE, c = cos(ph), sn = sin(ph);
            double x = s[2 * i] * w, y = s[2 * i + 1] * w;
            re += x * c - y * sn;
            im += x * sn + y * c;
        }
        double p = re * re + im * im;
        if (k == 0) at = p;
        if (p > best) { best = p; best_hz = f; }
    }
    *db = 10 * log10(at + 1e-9);
    *peak_hz = best_hz;
}

typedef struct { double a, b, ta, tb; const char *what; } pair_t;  /* tb 0: no tone on side b */

int main(int argc, char **argv)
{
    int hops = 30, gain = 40, hold = 0;
    unsigned hold_us = 0;
    int c;
    while ((c = getopt(argc, argv, "H:n:g:")) != -1) {
        if (c == 'H') { hold = 1; hold_us = (unsigned)atoi(optarg); }
        else if (c == 'n') hops = atoi(optarg);
        else if (c == 'g') gain = atoi(optarg);
    }
    pair_t pairs[] = {
        {  95.8e6,  95.9e6,  96e6,  96e6, "100 kHz, same band" },
        {  95.5e6,  96.4e6,  96e6,  96e6, "900 kHz, same band" },
        {  95.8e6,  72.2e6,  96e6,  72e6, "24 MHz, same band" },
        { 144.2e6,  95.8e6, 144e6,  96e6, "band 3 <-> VHF" },
        { 432.2e6, 143.8e6, 432e6, 144e6, "bands 4/5 <-> band 3" },
    };
    buf = malloc((size_t)MAXS * 2 * sizeof(int16_t));
    msi_dev *d;
    int r = msi_open(&d, 0);
    if (r) { fprintf(stderr, "open: %s\n", msi_strerror(r)); return 1; }
    msi_set_sample_rate(d, (uint32_t)RATE);
    msi_set_gain(d, gain);
    if (hold) msi_set_settle_hold(d, 1, hold_us);
    printf("hold %s%s\n", hold ? "on" : "off", hold && hold_us ? "" : (hold ? " (default times)" : ""));

    for (size_t p = 0; p < sizeof pairs / sizeof pairs[0]; p++) {
        if (getenv("SETTLE_PAIR") && (size_t)atoi(getenv("SETTLE_PAIR")) != p) continue;
        pair_t P = pairs[p];
        double fa = P.a, fb = P.b;
        double oa = P.ta - fa, ob = P.tb ? P.tb - fb : 0;
        total = 0;
        msi_set_frequency(d, (uint64_t)fa);
        if ((r = msi_start_rx(d, on_iq, NULL))) { fprintf(stderr, "start: %s\n", msi_strerror(r)); return 1; }
        usleep(400000);
        size_t at[200]; double call[200];
        for (int h = 0; h < hops && h < 200; h++) {
            double f = (h % 2 == 0) ? fb : fa;
            double t0 = now_s();
            msi_set_frequency(d, (uint64_t)f);
            call[h] = now_s() - t0;
            at[h] = total;
            usleep(120000);
        }
        msi_stop_rx(d);

        double sum_call = 0, max_call = 0, sum_swing = 0, max_swing = 0, sum_late = 0, max_late = 0;
        double sum_bad = 0, max_bad = 0;
        int counted = 0, held_ok = 0;
        for (int h = 1; h < hops && h < 200; h++) {
            int to_b = (h % 2 == 0);
            double o_old = to_b ? oa : ob, o_new = to_b ? ob : oa;
            size_t ret = at[h];
            if (ret < 60000 || ret + 200000 > total) continue;
            /* final state: 60-100 ms after the call */
            double fin_db = 0; int nf = 0;
            for (size_t s = ret + 120000; s + CHUNK < ret + 200000; s += CHUNK) {
                double db, pk; tone(buf + 2 * s, o_new, &db, &pk); fin_db += db; nf++;
            }
            fin_db /= nf;
            double fin_db_old = 0; nf = 0;
            for (size_t s = ret - 40000; s + CHUNK < ret - 20480; s += CHUNK) {
                double db, pk; tone(buf + 2 * s, o_old, &db, &pk); fin_db_old += db; nf++;
            }
            fin_db_old /= nf;
            if (h == 1 || h == 2) {
                double fl = 0, pk; tone(buf + 2 * (ret + 150000), o_new + 37000, &fl, &pk);
                printf("  side %c tone %.1f dB above the floor nearby\n", to_b ? 'b' : 'a', fin_db - fl);
            }
            /* walk back from the end to find where it last was not settled */
            size_t settled = 0, left_old = 0;
            int verbose = getenv("SETTLE_VERBOSE") && (h < 4 || atoi(getenv("SETTLE_VERBOSE")) > 1);
            for (size_t s = ret - 20480; s + CHUNK < ret + 120000; s += CHUNK) {
                double dbn, pkn, dbo, pko;
                tone(buf + 2 * s, o_new, &dbn, &pkn);
                tone(buf + 2 * s, o_old, &dbo, &pko);
                int at_old = o_old != 0 && o_old != o_new && fabs(pko - o_old) <= 2000 && dbo > fin_db_old - 6;
                int ok = fabs(pkn - o_new) <= 2000 && fabs(dbn - fin_db) <= 1.5;
                if (o_new == 0) ok = !at_old;     /* no tone on this side: settled when the old one is gone */
                if (at_old) left_old = s + CHUNK;
                if (!ok) settled = s + CHUNK;
                if (verbose && s + 8 * CHUNK > ret && s < ret + 40 * CHUNK)
                    printf("    %+7.0f us  new %6.1f dB @%+7.0f  old %6.1f dB @%+7.0f %s%s\n",
                           ((double)s - ret) / RATE * 1e6, dbn - fin_db, pkn - o_new, dbo, pko - o_old,
                           at_old ? "OLD " : "", ok ? "ok" : "");
            }
            if (!left_old) left_old = ret;
            double late = left_old > ret ? (double)(left_old - ret) : 0;
            double swing = settled > left_old ? (settled - left_old) / RATE * 1e6 : 0;
            double bad = settled > ret ? (double)(settled - ret) : 0;
            sum_call += call[h]; if (call[h] > max_call) max_call = call[h];
            sum_late += late; if (late > max_late) max_late = late;
            sum_swing += swing; if (swing > max_swing) max_swing = swing;
            sum_bad += bad; if (bad > max_bad) max_bad = bad;
            held_ok += bad == 0;
            counted++;
        }
        uint64_t rt = 0, held = 0;
        msi_get_retune_stats(d, &rt, &held);
        printf("\n%s (%.1f <-> %.1f MHz), %d hops\n", P.what, fa / 1e6, fb / 1e6, counted);
        if (!counted) continue;
        printf("  call   mean %.2f ms  max %.2f ms\n", sum_call / counted * 1e3, max_call * 1e3);
        printf("  late   mean %.0f  max %.0f samples of the old frequency after return\n", sum_late / counted, max_late);
        printf("  swing  mean %.0f us  max %.0f us\n", sum_swing / counted, max_swing);
        printf("  bad    mean %.0f  max %.0f samples after return; clean hops %d/%d\n",
               sum_bad / counted, max_bad, held_ok, counted);
        if (hold) printf("  held   %llu samples over %llu retunes (%.2f ms each)\n",
                         (unsigned long long)held, (unsigned long long)rt, rt ? held / RATE / rt * 1e3 : 0);
    }
    msi_close(d);
    return 0;
}
