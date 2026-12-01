// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * msi_rx - capture IQ from an MSi2500 receiver to a file.
 *
 * Output is raw interleaved little-endian int16 I/Q ("cs16"), the same
 * layout GNU Radio, inspectrum and SDR++ read as complex int16.
 */
#include "msi2500.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t stop_flag;
static void on_sigint(int s) { (void)s; stop_flag = 1; }

struct cap {
    FILE    *fp;
    uint64_t want;      /* complex samples, 0 = until Ctrl-C */
    uint64_t got;
    double   power_acc; /* mean |x|^2 over everything captured */
    int16_t  peak;
};

static void on_samples(const int16_t *iq, size_t n, void *vctx)
{
    struct cap *c = vctx;
    if (c->want && c->got >= c->want)
        return;
    if (c->want && c->got + n > c->want)
        n = (size_t)(c->want - c->got);

    for (size_t i = 0; i < 2 * n; i++) {
        int16_t v = iq[i];
        int16_t a = (int16_t)(v < 0 ? (v == -32768 ? 32767 : -v) : v);
        if (a > c->peak) c->peak = a;
        c->power_acc += (double)v * v;
    }
    if (c->fp)
        fwrite(iq, sizeof(int16_t) * 2, n, c->fp);
    c->got += n;
    if (c->want && c->got >= c->want)
        stop_flag = 1;
}

static void usage(const char *p)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  -f <Hz>      centre frequency (default 100e6)\n"
        "  -s <Hz>      sample rate (default 2.048e6)\n"
        "  -g <dB>      gain 0..102 (default 50)\n"
        "  -w <Hz>      IF bandwidth, 0 = auto (default 0)\n"
        "  -F <bits>    wire format 8|10|12|14, 0 = auto (default 0)\n"
        "  -n <count>   complex samples to capture (default 2*rate)\n"
        "  -o <file>    output file, '-' for stdout, omit to just measure\n"
        "  -B           use bulk transfers instead of isochronous\n"
        "  -d <index>   device index (default 0)\n", p);
}

int main(int argc, char **argv)
{
    double freq = 100e6, rate = 2.048e6, bw = 0, count = -1;
    int gain = 50, bits = 0, bulk = 0, idx = 0;
    const char *outpath = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "f:s:g:w:F:n:o:Bd:h")) != -1) {
        switch (opt) {
        case 'f': freq  = atof(optarg); break;
        case 's': rate  = atof(optarg); break;
        case 'g': gain  = atoi(optarg); break;
        case 'w': bw    = atof(optarg); break;
        case 'F': bits  = atoi(optarg); break;
        case 'n': count = atof(optarg); break;
        case 'o': outpath = optarg; break;
        case 'B': bulk = 1; break;
        case 'd': idx = atoi(optarg); break;
        default:  usage(argv[0]); return 1;
        }
    }
    if (count < 0) count = 2 * rate;

    msi_dev *dev;
    int r = msi_open(&dev, (unsigned)idx);
    if (r) { fprintf(stderr, "open: %s\n", msi_strerror(r)); return 1; }

    msi_format_t fmt = MSI_FMT_AUTO;
    switch (bits) {
    case 8:  fmt = MSI_FMT_8BIT;  break;
    case 10: fmt = MSI_FMT_10BIT; break;
    case 12: fmt = MSI_FMT_12BIT; break;
    case 14: fmt = MSI_FMT_14BIT; break;
    }

    if ((r = msi_set_format(dev, fmt)) ||
        (r = msi_set_sample_rate(dev, (uint32_t)rate)) ||
        (r = msi_set_format(dev, fmt)) ||
        (r = msi_set_frequency(dev, (uint64_t)freq)) ||
        (r = msi_set_bandwidth(dev, (uint32_t)bw)) ||
        (r = msi_set_gain(dev, gain)) ||
        (r = msi_set_transfer(dev, bulk ? MSI_XFER_BULK : MSI_XFER_ISOC))) {
        fprintf(stderr, "configure: %s\n", msi_strerror(r));
        msi_close(dev);
        return 1;
    }

    struct cap c = { 0 };
    c.want = (uint64_t)count;
    if (outpath) {
        c.fp = strcmp(outpath, "-") ? fopen(outpath, "wb") : stdout;
        if (!c.fp) { perror(outpath); msi_close(dev); return 1; }
    }

    signal(SIGINT, on_sigint);

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if ((r = msi_start_rx(dev, on_samples, &c))) {
        fprintf(stderr, "start: %s\n", msi_strerror(r));
        msi_close(dev);
        return 1;
    }

    static const int fmt_bits[] = { 0, 14, 12, 10, 8 };
    fprintf(stderr, "rx: %.6f MHz (tuned %.6f MHz)  %.3f MS/s  %d-bit %s  bw %.3f MHz  gain %d dB\n",
            freq / 1e6, msi_get_frequency(dev) / 1e6, rate / 1e6,
            fmt_bits[msi_get_format(dev)], bulk ? "bulk" : "isoc",
            msi_get_bandwidth(dev) / 1e6, msi_get_gain(dev));

    /* watchdog: give up if no samples arrive for 3 seconds */
    uint64_t last = 0;
    int idle = 0;
    while (!stop_flag) {
        usleep(10000);
        if (c.got == last) {
            if (++idle >= 300) {
                fprintf(stderr, "no samples for 3 s, giving up\n");
                break;
            }
        } else {
            last = c.got;
            idle = 0;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    msi_stop_rx(dev);

    double secs = (double)(t1.tv_sec - t0.tv_sec) + (t1.tv_nsec - t0.tv_nsec) / 1e9;
    msi_stats_t st;
    msi_get_stats(dev, &st);
    double mean_p = c.got ? c.power_acc / (2.0 * c.got) : 0;

    fprintf(stderr,
        "done: %llu samples in %.3f s (%.3f MS/s measured)\n"
        "      lost %llu samples in %llu gaps, %llu USB errors, %llu resyncs\n"
        "      level: rms %.1f dBFS, peak %.1f dBFS\n",
        (unsigned long long)c.got, secs, c.got / secs / 1e6,
        (unsigned long long)st.samples_lost, (unsigned long long)st.gap_events,
        (unsigned long long)st.usb_errors, (unsigned long long)st.resyncs,
        mean_p > 0 ? 10 * __builtin_log10(mean_p / (32768.0 * 32768.0)) : -999.0,
        c.peak > 0 ? 20 * __builtin_log10(c.peak / 32768.0) : -999.0);

    if (c.fp && c.fp != stdout) fclose(c.fp);
    msi_close(dev);
    return 0;
}
