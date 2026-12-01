// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * msi_psd - averaged power spectrum of a cs16 capture.
 *
 * Prints the strongest peaks, an ASCII plot, and optionally a CSV
 * (frequency_hz,power_dbfs) for plotting. Uses a plain radix-2 FFT so it has
 * no dependencies.
 */
#include <complex.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static void fft(double complex *x, unsigned n)
{
    for (unsigned i = 1, j = 0; i < n; i++) {
        unsigned bit = n >> 1;
        for (; j & bit; bit >>= 1) j ^= bit;
        j ^= bit;
        if (i < j) { double complex t = x[i]; x[i] = x[j]; x[j] = t; }
    }
    for (unsigned len = 2; len <= n; len <<= 1) {
        double complex w = cexp(-2.0 * I * M_PI / len);
        for (unsigned i = 0; i < n; i += len) {
            double complex wk = 1;
            for (unsigned k = 0; k < len / 2; k++) {
                double complex u = x[i + k], v = x[i + k + len / 2] * wk;
                x[i + k] = u + v;
                x[i + k + len / 2] = u - v;
                wk *= w;
            }
        }
    }
}

int main(int argc, char **argv)
{
    unsigned n = 4096;
    double rate = 2.048e6, center = 0;
    const char *csv = NULL;
    int opt, rows = 24;

    while ((opt = getopt(argc, argv, "N:s:f:c:r:")) != -1) {
        switch (opt) {
        case 'N': n = (unsigned)atoi(optarg); break;
        case 's': rate = atof(optarg); break;
        case 'f': center = atof(optarg); break;
        case 'c': csv = optarg; break;
        case 'r': rows = atoi(optarg); break;
        default:
            fprintf(stderr, "usage: %s [-N fft] [-s rate] [-f centre] [-c out.csv] file.cs16\n", argv[0]);
            return 1;
        }
    }
    if (optind >= argc || (n & (n - 1))) {
        fprintf(stderr, "need a file, and -N must be a power of two\n");
        return 1;
    }

    FILE *fp = fopen(argv[optind], "rb");
    if (!fp) { perror(argv[optind]); return 1; }

    int16_t *raw = malloc(n * 4);
    double complex *x = malloc(n * sizeof *x);
    double *win = malloc(n * sizeof *win), *acc = calloc(n, sizeof *acc);
    double wsum = 0;
    for (unsigned i = 0; i < n; i++) {
        win[i] = 0.5 - 0.5 * cos(2 * M_PI * i / n);
        wsum += win[i];
    }

    double dc_i = 0, dc_q = 0;
    unsigned frames = 0;
    while (fread(raw, 4, n, fp) == n) {
        for (unsigned i = 0; i < n; i++) {
            double re = raw[2 * i] / 32768.0, im = raw[2 * i + 1] / 32768.0;
            dc_i += re; dc_q += im;
            x[i] = (re + I * im) * win[i];
        }
        fft(x, n);
        for (unsigned i = 0; i < n; i++)
            acc[i] += creal(x[i]) * creal(x[i]) + cimag(x[i]) * cimag(x[i]);
        frames++;
    }
    fclose(fp);
    if (!frames) { fprintf(stderr, "file shorter than one FFT\n"); return 1; }

    /* fftshift and scale so a full-scale tone reads 0 dBFS */
    double *db = malloc(n * sizeof *db);
    for (unsigned i = 0; i < n; i++) {
        unsigned k = (i + n / 2) % n;
        double p = acc[k] / frames / (wsum * wsum);
        db[i] = 10 * log10(p + 1e-20);
    }

    /* noise floor = median */
    double *sorted = malloc(n * sizeof *sorted);
    memcpy(sorted, db, n * sizeof *db);
    for (unsigned i = 1; i < n; i++) {
        double v = sorted[i]; unsigned j = i;
        while (j && sorted[j - 1] > v) { sorted[j] = sorted[j - 1]; j--; }
        sorted[j] = v;
    }
    double floor_db = sorted[n / 2];

    printf("%u frames x %u-pt FFT, %.1f Hz/bin, DC offset I %.4f Q %.4f\n",
           frames, n, rate / n, dc_i / frames / n, dc_q / frames / n);
    printf("noise floor (median) %.1f dBFS/bin\n", floor_db);

    /* peaks: local maxima 10 dB above floor, ignore +/-3 bins around DC */
    printf("strongest peaks:\n");
    for (int t = 0; t < 10; t++) {
        unsigned best = 0; double bv = -1e9;
        for (unsigned i = 2; i < n - 2; i++) {
            if (abs((int)i - (int)(n / 2)) <= 3) continue;
            if (db[i] > bv && db[i] >= db[i - 1] && db[i] >= db[i + 1]) { bv = db[i]; best = i; }
        }
        if (bv < floor_db + 10) break;
        double f = ((double)best - n / 2.0) * rate / n;
        printf("  %+10.1f kHz  (%.6f MHz)  %6.1f dBFS  %5.1f dB above floor\n",
               f / 1e3, (center + f) / 1e6, bv, bv - floor_db);
        for (int k = -8; k <= 8; k++) {
            int idx = (int)best + k;
            if (idx >= 0 && idx < (int)n) db[idx] -= 1000;   /* mask; db[] is rebuilt below */
        }
    }

    /* recompute for plot and CSV */
    for (unsigned i = 0; i < n; i++) {
        unsigned k = (i + n / 2) % n;
        db[i] = 10 * log10(acc[k] / frames / (wsum * wsum) + 1e-20);
    }

    if (csv) {
        FILE *c = fopen(csv, "w");
        if (c) {
            fprintf(c, "frequency_hz,power_dbfs\n");
            for (unsigned i = 0; i < n; i++)
                fprintf(c, "%.1f,%.2f\n", center + ((double)i - n / 2.0) * rate / n, db[i]);
            fclose(c);
        }
    }

    /* ASCII plot: 96 columns, max-hold per column */
    const int cols = 96;
    double colv[96], top = -1e9;
    for (int cidx = 0; cidx < cols; cidx++) {
        colv[cidx] = -1e9;
        for (unsigned i = cidx * n / cols; i < (cidx + 1) * n / cols; i++)
            if (db[i] > colv[cidx]) colv[cidx] = db[i];
        if (colv[cidx] > top) top = colv[cidx];
    }
    double bottom = floor_db - 5, step = (top - bottom) / rows;
    for (int r = rows; r > 0; r--) {
        double lvl = bottom + r * step;
        printf("%7.1f |", lvl);
        for (int cidx = 0; cidx < cols; cidx++) putchar(colv[cidx] >= lvl ? '#' : ' ');
        putchar('\n');
    }
    printf("        ");
    for (int cidx = 0; cidx < cols; cidx++) putchar(cidx == cols / 2 ? '^' : '-');
    printf("\n        %-.3f MHz%*s%.3f MHz\n", (center - rate / 2) / 1e6, cols - 22, "", (center + rate / 2) / 1e6);
    return 0;
}
