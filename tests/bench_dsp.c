// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/* Throughput of the DSP library: how much of one core each job takes in real time. */
#include "msi2500_dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

static float *test_signal(size_t n, double rate)
{
    float *iq = malloc(sizeof(float) * 2 * n);
    double ph = 0;
    for (size_t k = 0; k < n; k++) {
        ph += 2 * 3.14159265358979 * (200000 + 50000 * sin(k * 6.28318 * 1000 / rate)) / rate;
        iq[2 * k] = (float)(0.3 * cos(ph)) + 0.01f * (float)((k * 7919) % 101 - 50) / 50;
        iq[2 * k + 1] = (float)(0.3 * sin(ph));
    }
    return iq;
}

static void demod(const char *name, double rate, msid_mode_t mode)
{
    size_t n = (size_t)rate * 2, chunk = 32768;   /* 2 s of input in the app's block size */
    float *iq = test_signal(n, rate), *audio = malloc(sizeof(float) * 4096);
    msid_demod *d = msid_demod_new(rate);
    msid_demod_set_mode(d, mode, 0);
    msid_demod_set_offset(d, 200000);
    double t = now();
    for (size_t at = 0; at + chunk <= n; at += chunk) msid_demod_process(d, iq + 2 * at, chunk, audio, 4096);
    double dt = now() - t;
    printf("  demod %-10s %5.1f MS/s  %6.2f ns/sample  %5.1f%% of a core\n", name, rate / 1e6, dt / n * 1e9, 100 * dt / 2);
    msid_demod_free(d); free(iq); free(audio);
}

int main(void)
{
    printf("bench_dsp\n");
    demod("WFM", 2.4e6, MSID_WFM);
    demod("WFM", 12e6, MSID_WFM);
    demod("NFM", 2.4e6, MSID_NFM);
    demod("NFM", 12e6, MSID_NFM);
    demod("AM", 7.2e6, MSID_AM);
    demod("USB", 7.2e6, MSID_USB);

    unsigned sizes[] = { 4096, 16384 };
    for (int i = 0; i < 2; i++) {
        unsigned sz = sizes[i];
        float *iq = test_signal((size_t)sz * 8, 7.2e6), *db = malloc(sizeof(float) * sz);
        msid_spectrum *s = msid_spectrum_new(sz);
        int reps = 400;
        double t = now();
        for (int r = 0; r < reps; r++) msid_spectrum_process(s, iq, db);
        double one = (now() - t) / reps;
        t = now();
        for (int r = 0; r < reps / 8; r++) msid_spectrum_average(s, iq, 8, db);
        double avg = (now() - t) / (reps / 8);
        msid_detect_params_t p = { .bin_hz = 7.2e6 / sz, .lo_bin = sz / 16, .hi_bin = sz - sz / 16, .dc_guard_bins = 4, .threshold_db = 8 };
        msid_signal_t out[64];
        t = now();
        for (int r = 0; r < reps; r++) msid_detect(db, (int)sz, &p, NULL, out, 64);
        double det = (now() - t) / reps;
        printf("  spectrum %5u  frame %6.1f us   8-frame average %6.1f us   detect %6.1f us\n", sz, one * 1e6, avg * 1e6, det * 1e6);
        msid_spectrum_free(s); free(iq); free(db);
    }
    return 0;
}
