// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * msi_filters: measure the shape of each of the tuner's IF filters from the
 * receiver's own noise. For every filter it streams at a rate wide enough to
 * show the skirts, averages the power spectrum, and reports the -3 dB and
 * -20 dB widths and how far down the noise is at the edge of the capture.
 *
 *   msi_filters [-f freq_hz] [-g gain]
 */
#define _DEFAULT_SOURCE
#include "msi2500.h"
#include "msi2500_dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define N      4096
#define FRAMES 600

static float frame[2 * N];
static size_t fill;
static float acc[N];
static int got;
static msid_spectrum *spec;

static void on_iq(const int16_t *iq, size_t n, void *ctx)
{
    (void)ctx;
    for (size_t i = 0; i < n && got < FRAMES; i++) {
        frame[2 * fill] = iq[2 * i] / 32768.0f;
        frame[2 * fill + 1] = iq[2 * i + 1] / 32768.0f;
        if (++fill == N) {
            float db[N];
            msid_spectrum_average(spec, frame, 1, db);
            for (int k = 0; k < N; k++) acc[k] += powf(10, db[k] / 10);
            fill = 0;
            got++;
        }
    }
}

/* Width (Hz) between the outermost bins either side of centre still within drop dB of the passband. */
static double width(const float *db, double bin_hz, float ref, float drop)
{
    int lo = N / 2, hi = N / 2;
    while (lo > 0 && db[lo - 1] >= ref - drop) lo--;
    while (hi < N - 1 && db[hi + 1] >= ref - drop) hi++;
    return (hi - lo + 1) * bin_hz;
}

int main(int argc, char **argv)
{
    uint64_t freq = 460000000;
    int gain = 70, c;
    while ((c = getopt(argc, argv, "f:g:")) != -1) {
        if (c == 'f') freq = strtoull(optarg, NULL, 10);
        else if (c == 'g') gain = atoi(optarg);
    }
    uint32_t bws[8];
    int nb = msi_list_bandwidths(bws, 8);
    msi_dev *d;
    int r = msi_open(&d, 0);
    if (r) { fprintf(stderr, "open: %s\n", msi_strerror(r)); return 1; }
    spec = msid_spectrum_new(N);
    msi_set_frequency(d, freq);
    msi_set_gain(d, gain);
    msi_set_iq_correction(d, 1);
    printf("%.1f MHz, gain %d dB\n\n", freq / 1e6, gain);
    printf("%10s %9s %10s %10s %10s %12s\n", "filter", "rate", "-3 dB", "-20 dB", "edge", "edge/-3dB");
    for (int i = 0; i < nb; i++) {
        uint32_t rate = bws[i] <= 600000 ? 2048000 : (bws[i] <= 1536000 ? 4096000 : 8064000);
        msi_set_sample_rate(d, rate);
        msi_set_bandwidth(d, bws[i]);
        memset(acc, 0, sizeof acc);
        got = 0; fill = 0;
        msi_start_rx(d, on_iq, NULL);
        for (int t = 0; t < 400 && got < FRAMES; t++) usleep(10000);
        msi_stop_rx(d);
        float db[N];
        for (int k = 0; k < N; k++) db[k] = 10 * log10f(acc[k] / got + 1e-20f);
        /* passband reference: median of the middle 10%, skipping DC */
        float mid[N / 10];
        int m = 0;
        for (int k = N / 2 - N / 20; k < N / 2 + N / 20; k++) if (abs(k - N / 2) > 4) mid[m++] = db[k];
        for (int a = 0; a < m; a++) for (int b = a + 1; b < m; b++) if (mid[b] < mid[a]) { float x = mid[a]; mid[a] = mid[b]; mid[b] = x; }
        float ref = mid[m / 2];
        double bin = (double)rate / N;
        /* the ADC's own noise sets a floor: report the edge level relative to the passband */
        float edge = 0.5f * (db[N / 40] + db[N - 1 - N / 40]) - ref;
        double w3 = width(db, bin, ref, 3), w20 = width(db, bin, ref, 20);
        printf("%8.0f k %7.3f M %8.0f k %8.0f k %7.1f dB %10.2f\n", bws[i] / 1e3, rate / 1e6,
               w3 / 1e3, w20 / 1e3, edge, w3 / bws[i]);
    }
    msi_close(d);
    msid_spectrum_free(spec);
    return 0;
}
