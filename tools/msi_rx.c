// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * msi_rx - capture IQ from an MSi2500 receiver to a file.
 *
 * Output is raw interleaved little-endian int16 I/Q ("cs16"), the same
 * layout GNU Radio, inspectrum and SDR++ read as complex int16.
 */
#include "msi2500.h"
#include "msi2500_dsp.h"

#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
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
    /* integer decimation (-D): low-pass then keep every decim-th sample */
    int      decim, ntaps, phase;
    float   *taps, *hist;   /* hist holds 2 * ntaps complex samples (I,Q interleaved) */
    int      hpos;
    int16_t *out;           /* one chunk's worth of decimated output */
    size_t   out_cap;
    /* The receive callback runs on the library's USB thread and must return
       quickly, so it only copies into this ring; a writer thread filters and
       writes. ring_head and ring_tail count complex samples ever put in and
       taken out. Only the USB thread moves head and only the writer moves
       tail, so no lock is needed and the USB thread never wakes anyone. */
    int16_t          *ring;
    size_t            ring_cap;
    _Atomic uint64_t  ring_head, ring_tail;
    uint64_t          overflow;   /* USB thread only; read after it has stopped */
    atomic_int        done;
};

static void emit(struct cap *c, const int16_t *iq, size_t n)
{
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

static int16_t to_i16(float v)
{
    v = v < 0 ? v - 0.5f : v + 0.5f;
    return (int16_t)(v > 32767.f ? 32767.f : v < -32768.f ? -32768.f : v);
}

static void process(struct cap *c, const int16_t *iq, size_t n)
{
    if (c->decim <= 1) { emit(c, iq, n); return; }

    size_t need = n / (size_t)c->decim + 1;
    if (need > c->out_cap) {
        int16_t *p = realloc(c->out, need * 2 * sizeof *p);
        if (!p) { stop_flag = 1; return; }
        c->out = p;
        c->out_cap = need;
    }
    size_t m = 0;
    for (size_t i = 0; i < n; i++) {
        /* each sample goes in twice, ntaps apart, so the newest ntaps are always contiguous */
        float vi = iq[2 * i], vq = iq[2 * i + 1];
        c->hist[2 * c->hpos]     = c->hist[2 * (c->hpos + c->ntaps)]     = vi;
        c->hist[2 * c->hpos + 1] = c->hist[2 * (c->hpos + c->ntaps) + 1] = vq;
        if (++c->hpos == c->ntaps) c->hpos = 0;
        if (++c->phase < c->decim) continue;
        c->phase = 0;
        const float *x = c->hist + 2 * c->hpos;   /* oldest first */
        float ai = 0, aq = 0;
        for (int k = 0; k < c->ntaps; k++) {
            ai += x[2 * k] * c->taps[k];
            aq += x[2 * k + 1] * c->taps[k];
        }
        c->out[2 * m]     = to_i16(ai);
        c->out[2 * m + 1] = to_i16(aq);
        m++;
    }
    emit(c, c->out, m);
}

/* USB thread: copy into the ring and return. If the writer has fallen a whole
   ring behind, the samples that don't fit are counted and dropped. */
static void on_samples(const int16_t *iq, size_t n, void *vctx)
{
    struct cap *c = vctx;
    uint64_t head = atomic_load_explicit(&c->ring_head, memory_order_relaxed);
    uint64_t tail = atomic_load_explicit(&c->ring_tail, memory_order_acquire);
    size_t room = c->ring_cap - (size_t)(head - tail);
    if (n > room) { c->overflow += n - room; n = room; }
    size_t at = (size_t)(head % c->ring_cap);
    size_t first = n < c->ring_cap - at ? n : c->ring_cap - at;
    memcpy(c->ring + 2 * at, iq, first * 2 * sizeof *iq);
    memcpy(c->ring, iq + 2 * first, (n - first) * 2 * sizeof *iq);
    atomic_store_explicit(&c->ring_head, head + n, memory_order_release);
}

static void *writer(void *vctx)
{
    struct cap *c = vctx;
    uint64_t tail = atomic_load_explicit(&c->ring_tail, memory_order_relaxed);
    for (;;) {
        /* read done before head, so nothing put in before done was set is missed */
        int done = atomic_load_explicit(&c->done, memory_order_acquire);
        uint64_t head = atomic_load_explicit(&c->ring_head, memory_order_acquire);
        if (head == tail) {
            if (done)
                break;
            usleep(5000);   /* 5 ms of samples is a small fraction of the one-second ring */
            continue;
        }
        size_t at = (size_t)(tail % c->ring_cap);
        size_t n = (size_t)(head - tail);
        if (n > c->ring_cap - at) n = c->ring_cap - at;
        if (n > 65536) n = 65536;
        process(c, c->ring + 2 * at, n);   /* the callback never writes into [tail, head) */
        tail += n;
        atomic_store_explicit(&c->ring_tail, tail, memory_order_release);
    }
    return NULL;
}

static void usage(const char *p)
{
    fprintf(stderr,
        "usage: %s [options]\n"
        "  -f <Hz>      centre frequency (default 100e6)\n"
        "  -s <Hz>      sample rate (default 2.4e6; multiples of 2.048e6 carry a\n"
        "               built-in tone pair at +/- 9/32 x rate)\n"
        "  -g <dB>      gain 0..102 (default 50)\n"
        "  -w <Hz>      IF bandwidth, 0 = auto (default 0)\n"
        "  -F <bits>    wire format 8|10|12|14, 0 = auto (default 0)\n"
        "  -D <factor>  decimate by this whole number before writing, for output\n"
        "               rates below the receiver's 1.3 MS/s minimum (default 1)\n"
        "  -n <count>   complex samples to write, after -D (default 2 s)\n"
        "  -o <file>    output file, '-' for stdout, omit to just measure\n"
        "  -p <ppm>     crystal correction in ppm (default 0)\n"
        "  -I           DC and IQ-imbalance correction\n"
        "  -A           automatic gain (-g sets the starting gain)\n"
        "  -d <index>   device index (default 0)\n"
        "  -P <path>    open the device at this USB path (see -l)\n"
        "  -l           list attached devices and exit\n"
        "  -V           print the library version and exit\n", p);
}

int main(int argc, char **argv)
{
    double freq = 100e6, rate = 2.4e6, bw = 0, count = -1, ppm = 0;
    int gain = 50, bits = 0, bulk = 0, idx = 0, iqc = 0, agc = 0, decim = 1;
    const char *outpath = NULL, *path = NULL;
    int opt;

    while ((opt = getopt(argc, argv, "f:s:g:w:F:n:o:Bd:D:P:p:IAlVh")) != -1) {
        switch (opt) {
        case 'f': freq  = atof(optarg); break;
        case 's': rate  = atof(optarg); break;
        case 'g': gain  = atoi(optarg); break;
        case 'w': bw    = atof(optarg); break;
        case 'F': bits  = atoi(optarg); break;
        case 'n': count = atof(optarg); break;
        case 'o': outpath = optarg; break;
        case 'B': bulk = 1; break;
        case 'I': iqc = 1; break;
        case 'A': agc = 1; break;
        case 'd': idx = atoi(optarg); break;
        case 'D': decim = atoi(optarg); break;
        case 'P': path = optarg; break;
        case 'p': ppm = atof(optarg); break;
        case 'V': printf("libmsi2500 %s\n", msi_version()); return 0;
        case 'l': {
            msi_device_info_t list[16];
            int n = msi_list_devices(list, 16);
            if (n < 0) { fprintf(stderr, "list: %s\n", msi_strerror(n)); return 1; }
            printf("%d device(s)\n", n);
            for (int i = 0; i < n && i < 16; i++)
                printf("  [%d] path %-12s bus %u address %u  %04x:%04x\n", i, list[i].path,
                       list[i].bus, list[i].address, list[i].vid, list[i].pid);
            return 0;
        }
        default:  usage(argv[0]); return 1;
        }
    }
    if (decim < 1 || decim > 256) { fprintf(stderr, "-D must be 1 to 256\n"); return 1; }
    if (count < 0) count = 2 * rate / decim;

    msi_dev *dev;
    int r = path ? msi_open_path(&dev, path) : msi_open(&dev, (unsigned)idx);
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
        (r = msi_set_ppm(dev, ppm)) ||
        (r = msi_set_iq_correction(dev, iqc)) ||
        (agc && (r = msi_set_agc(dev, 1, -30))) ||
        (r = msi_set_transfer(dev, bulk ? MSI_XFER_BULK : MSI_XFER_ISOC))) {
        fprintf(stderr, "configure: %s\n", msi_strerror(r));
        msi_close(dev);
        return 1;
    }

    struct cap c = { 0 };
    c.want = (uint64_t)count;
    if (decim > 1) {
        /* -6 dB at 80 % of the output's Nyquist frequency; with 32 taps per step
           of decimation, anything that would fold back is over 50 dB down
           (2 MS/s by 4: flat to 150 kHz, -6 dB at 200 kHz, -57 dB at 300 kHz) */
        c.decim = decim;
        c.ntaps = 32 * decim + 1;
        c.taps  = malloc((size_t)c.ntaps * sizeof *c.taps);
        c.hist  = calloc(4 * (size_t)c.ntaps, sizeof *c.hist);
        if (!c.taps || !c.hist) { fprintf(stderr, "out of memory\n"); msi_close(dev); return 1; }
        msid_lowpass(c.taps, c.ntaps, 0.4 * rate / decim, rate);
    }
    /* one second of samples, at least 1M, between the USB thread and the writer */
    c.ring_cap = rate > (1 << 20) ? (size_t)rate : (size_t)1 << 20;
    c.ring = malloc(c.ring_cap * 2 * sizeof *c.ring);
    if (!c.ring) { fprintf(stderr, "out of memory\n"); msi_close(dev); return 1; }
    if (outpath) {
        c.fp = strcmp(outpath, "-") ? fopen(outpath, "wb") : stdout;
        if (!c.fp) { perror(outpath); msi_close(dev); return 1; }
    }

    signal(SIGINT, on_sigint);

    pthread_t wt;
    if (pthread_create(&wt, NULL, writer, &c)) { fprintf(stderr, "cannot start writer thread\n"); msi_close(dev); return 1; }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    if ((r = msi_start_rx(dev, on_samples, &c))) {
        fprintf(stderr, "start: %s\n", msi_strerror(r));
        msi_close(dev);
        return 1;
    }

    static const int fmt_bits[] = { 0, 14, 12, 10, 8 };
    fprintf(stderr, "rx: %.6f MHz (tuned %.6f MHz)  %.3f MS/s (actual %.3f)  %d-bit %s  bw %.3f MHz  gain %d dB  ppm %+.2f\n",
            freq / 1e6, msi_get_actual_frequency(dev) / 1e6, rate / 1e6, msi_get_actual_sample_rate(dev) / 1e6,
            fmt_bits[msi_get_format(dev)], bulk ? "bulk" : "isoc",
            msi_get_bandwidth(dev) / 1e6, msi_get_gain(dev), msi_get_ppm(dev));
    if (decim > 1)
        fprintf(stderr, "    decimating by %d to %.3f MS/s (%d taps)\n",
                decim, msi_get_actual_sample_rate(dev) / decim / 1e6, c.ntaps);

    /* the library's watchdog restarts stalled streams; stop if it gives up or the device goes */
    while (!stop_flag) {
        usleep(10000);
        msi_state_t s = msi_get_state(dev);
        if (s == MSI_STATE_FAILED)       { fprintf(stderr, "stream failed: no data after automatic restarts\n"); break; }
        if (s == MSI_STATE_DISCONNECTED) { fprintf(stderr, "device disconnected\n"); break; }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);
    msi_stop_rx(dev);
    atomic_store_explicit(&c.done, 1, memory_order_release);
    pthread_join(wt, NULL);

    double secs = (double)(t1.tv_sec - t0.tv_sec) + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    msi_stats_t st;
    msi_get_stats(dev, &st);
    double mean_p = c.got ? c.power_acc / (2.0 * (double)c.got) : 0;

    fprintf(stderr,
        "done: %llu samples in %.3f s (%.3f MS/s measured)\n"
        "      lost %llu samples in %llu gaps, %llu USB errors, %llu resyncs, %llu stale blocks, %llu stalls, %llu restarts\n"
        "      level: rms %.1f dBFS, peak %.1f dBFS\n",
        (unsigned long long)c.got, secs, (double)c.got / secs / 1e6,
        (unsigned long long)st.samples_lost, (unsigned long long)st.gap_events,
        (unsigned long long)st.usb_errors, (unsigned long long)st.resyncs,
        (unsigned long long)st.stale_blocks, (unsigned long long)st.stalls, (unsigned long long)st.restarts,
        mean_p > 0 ? 10 * __builtin_log10(mean_p / (32768.0 * 32768.0)) : -999.0,
        c.peak > 0 ? 20 * __builtin_log10(c.peak / 32768.0) : -999.0);
    if (c.overflow)
        fprintf(stderr, "      dropped %llu samples because the output could not keep up\n",
                (unsigned long long)c.overflow);

    if (c.fp && c.fp != stdout) fclose(c.fp);
    free(c.taps); free(c.hist); free(c.out); free(c.ring);
    msi_close(dev);
    return 0;
}
