// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * msi_glitch - look for driver-induced discontinuities in a cs16 capture.
 *
 * For every sample it measures the step |x[n] - x[n-1]| and folds the result
 * by position within the device's 1024-byte USB block (-p pairs per block,
 * 252 for the 14-bit format). A healthy unpacker gives a flat profile; a bug
 * at block edges shows up as a spike at position 0.
 *
 * It also reports outliers (steps far above the typical step) and the spacing
 * between them, to spot periodic glitches from transfer boundaries.
 */
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

int main(int argc, char **argv)
{
    int period = 252, opt;
    double k = 8.0;
    while ((opt = getopt(argc, argv, "p:k:")) != -1) {
        if (opt == 'p') period = atoi(optarg);
        else if (opt == 'k') k = atof(optarg);
        else { fprintf(stderr, "usage: %s [-p pairs_per_block] [-k outlier_factor] file.cs16\n", argv[0]); return 1; }
    }
    if (optind >= argc) { fprintf(stderr, "need a file\n"); return 1; }
    FILE *fp = fopen(argv[optind], "rb");
    if (!fp) { perror(argv[optind]); return 1; }

    double *sum = calloc((size_t)period, sizeof *sum);
    long *cnt = calloc((size_t)period, sizeof *cnt);
    double total = 0;
    long n = 0;
    int16_t buf[2 * 8192], pi = 0, pq = 0;
    size_t got;

    /* pass 1: mean step, folded profile */
    while ((got = fread(buf, 4, 8192, fp)) > 0) {
        for (size_t i = 0; i < got; i++, n++) {
            int16_t ci = buf[2 * i], cq = buf[2 * i + 1];
            if (n) {
                double s = hypot(ci - pi, cq - pq);
                sum[n % period] += s;
                cnt[n % period]++;
                total += s;
            }
            pi = ci; pq = cq;
        }
    }
    double mean = total / (n - 1);

    double mn = 1e30, mx = 0;
    int mxpos = 0;
    for (int p = 0; p < period; p++) {
        double m = sum[p] / cnt[p];
        if (m < mn) mn = m;
        if (m > mx) { mx = m; mxpos = p; }
    }
    printf("%ld samples, mean step %.1f LSB\n", n, mean);
    printf("folded by %d: min %.1f, max %.1f at position %d (max/mean %.3f)\n",
           period, mn, mx, mxpos, mx / mean);
    printf("position 0 (block edge): %.1f, position 1: %.1f, position %d: %.1f\n",
           sum[0] / cnt[0], sum[1] / cnt[1], period / 2, sum[period / 2] / cnt[period / 2]);

    /* pass 2: outliers */
    rewind(fp);
    long idx = 0, outliers = 0, last = -1, at_edge = 0;
    long gaps_hist[8] = { 0 };
    pi = pq = 0;
    while ((got = fread(buf, 4, 8192, fp)) > 0) {
        for (size_t i = 0; i < got; i++, idx++) {
            int16_t ci = buf[2 * i], cq = buf[2 * i + 1];
            if (idx) {
                double s = hypot(ci - pi, cq - pq);
                if (s > k * mean) {
                    outliers++;
                    if (idx % period == 0) at_edge++;
                    if (last >= 0) {
                        long d = idx - last;
                        int b = d < 10 ? 0 : d < 100 ? 1 : d < 1000 ? 2 : d < 10000 ? 3 : d < 100000 ? 4 : 5;
                        gaps_hist[b]++;
                    }
                    last = idx;
                }
            }
            pi = ci; pq = cq;
        }
    }
    fclose(fp);
    printf("outliers (> %.0fx mean step): %ld, of which on a block edge: %ld (expected by chance %.1f)\n",
           k, outliers, at_edge, outliers / (double)period);
    printf("spacing between outliers: <10:%ld  <100:%ld  <1k:%ld  <10k:%ld  <100k:%ld  more:%ld\n",
           gaps_hist[0], gaps_hist[1], gaps_hist[2], gaps_hist[3], gaps_hist[4], gaps_hist[5]);
    return 0;
}
