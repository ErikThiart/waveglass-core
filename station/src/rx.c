/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
#define _GNU_SOURCE
#include "rx.h"

#include <dlfcn.h>
#include <math.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "msi2500.h"

volatile int rx_running;

static double mono(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec * 1e-9;
}

/* ---- ring ---- */

#define RING_CAP (8u << 20)               /* int16 values: 4 M complex samples */
static int16_t        *ring;
static size_t          head, tail, skip;  /* head/tail in int16 values; skip in complex samples */
static pthread_mutex_t lk = PTHREAD_MUTEX_INITIALIZER;

void rx_ring_init(void)
{
    if (!ring) ring = malloc(sizeof(int16_t) * RING_CAP);
    if (!ring) abort();
}

static void push_locked(const int16_t *iq, size_t v)
{
    if (v > RING_CAP) { iq += v - RING_CAP; v = RING_CAP; }
    size_t pos = head % RING_CAP, first = v < RING_CAP - pos ? v : RING_CAP - pos;
    memcpy(ring + pos, iq, first * sizeof *iq);
    if (v > first) memcpy(ring, iq + first, (v - first) * sizeof *iq);
    head += v;
    if (head - tail > RING_CAP) tail = head - RING_CAP;
}

void rx_push_i16(const int16_t *iq, size_t n)
{
    pthread_mutex_lock(&lk);
    if (skip) { size_t s = skip < n ? skip : n; skip -= s; iq += 2 * s; n -= s; }
    if (n) push_locked(iq, 2 * n);
    pthread_mutex_unlock(&lk);
}

void rx_push_u8(const uint8_t *iq, size_t n)
{
    int16_t tmp[8192];
    pthread_mutex_lock(&lk);
    if (skip) { size_t s = skip < n ? skip : n; skip -= s; iq += 2 * s; n -= s; }
    while (n) {
        size_t c = n < 4096 ? n : 4096;
        for (size_t i = 0; i < 2 * c; i++) tmp[i] = (int16_t)(((int)iq[i] - 127) * 256 - 128);
        push_locked(tmp, 2 * c);
        iq += 2 * c; n -= c;
    }
    pthread_mutex_unlock(&lk);
}

void rx_skip(size_t n) { pthread_mutex_lock(&lk); skip = n; pthread_mutex_unlock(&lk); }
void rx_discard(void) { pthread_mutex_lock(&lk); tail = head; pthread_mutex_unlock(&lk); }

int rx_read(float *out, size_t n, double timeout_s)
{
    double deadline = mono() + timeout_s;
    size_t v = 2 * n;
    for (;;) {
        pthread_mutex_lock(&lk);
        if (head - tail >= v) {
            size_t pos = tail % RING_CAP, first = v < RING_CAP - pos ? v : RING_CAP - pos;
            const int16_t *a = ring + pos;
            for (size_t i = 0; i < first; i++) out[i] = (float)a[i] * (1.0f / 32768.0f);
            for (size_t i = first; i < v; i++) out[i] = (float)ring[i - first] * (1.0f / 32768.0f);
            tail += v;
            pthread_mutex_unlock(&lk);
            return 1;
        }
        pthread_mutex_unlock(&lk);
        if (!rx_running || mono() > deadline) return 0;
        usleep(1000);
    }
}

/* ---- msi2500 (this repository's driver) ---- */

static msi_dev *md;

static void msi_cb(const int16_t *iq, size_t n, void *ctx) { (void)ctx; rx_push_i16(iq, n); }
static int  m_count(void) { int n = msi_device_count(); return n > 0 ? n : 0; }
static int  m_open(char *err, size_t len)
{
    int r = msi_open(&md, 0);
    if (r != MSI_OK) {
        md = NULL;
        snprintf(err, len, "%s", r == MSI_ERR_ACCESS ? "The receiver is in use by another program, or this user may not open it"
                                                     : "Plug in the receiver");
        return -1;
    }
    msi_set_iq_correction(md, 1);          /* removes the centre spike and mirror images */
    msi_set_settle_hold(md, 1, 0);
    return 0;
}
static void m_close(void) { if (md) { msi_stop_rx(md); msi_close(md); md = NULL; } }
static int  m_start(double rate)
{
    msi_stop_rx(md);
    msi_set_sample_rate(md, (uint32_t)rate);
    rx_discard();
    return msi_start_rx(md, msi_cb, NULL) == MSI_OK ? 0 : -1;
}
static void m_stop(void) { if (md) msi_stop_rx(md); }
static void m_tune(double hz) { msi_set_frequency(md, (uint64_t)hz); }
static void m_gain(int db) { msi_set_gain(md, db); }
static void m_agc(int on) { msi_set_agc(md, on, -30); }
static void m_ppm(double p) { msi_set_ppm(md, p); }
static int  m_ok(void)
{
    if (!md) return 0;
    msi_state_t s = msi_get_state(md);
    return s == MSI_STATE_STREAMING || s == MSI_STATE_RECOVERING;
}
static void m_level(float *rms, float *peak) { msi_get_level(md, rms, peak); }
static uint64_t m_lost(void) { msi_stats_t s; msi_get_stats(md, &s); return s.samples_lost; }
static int  m_supported(double hz) { return msi_frequency_supported((uint64_t)hz); }

const rx_backend RX_MSI = {
    "msi2500", "MSi2500 receiver (SDRplay RSP1, MSI.SDR)", "MSi2500 + MSi001",
    7200000, 8192, 16, 2400000, 6000000, 102,
    m_count, m_open, m_close, m_start, m_stop, m_tune, m_gain, m_agc, m_ppm, m_ok, m_level, m_lost, m_supported,
};

/* ---- RTL-SDR (librtlsdr, loaded at run time) ---- */

typedef struct rtlsdr_dev rtlsdr_dev_t;
static struct {
    void *lib;
    uint32_t (*get_device_count)(void);
    int (*open)(rtlsdr_dev_t **, uint32_t);
    int (*close)(rtlsdr_dev_t *);
    int (*set_sample_rate)(rtlsdr_dev_t *, uint32_t);
    int (*set_center_freq)(rtlsdr_dev_t *, uint32_t);
    int (*set_tuner_gain_mode)(rtlsdr_dev_t *, int);
    int (*get_tuner_gains)(rtlsdr_dev_t *, int *);
    int (*set_tuner_gain)(rtlsdr_dev_t *, int);
    int (*set_freq_correction)(rtlsdr_dev_t *, int);
    int (*reset_buffer)(rtlsdr_dev_t *);
    int (*read_async)(rtlsdr_dev_t *, void (*)(unsigned char *, uint32_t, void *), void *, uint32_t, uint32_t);
    int (*cancel_async)(rtlsdr_dev_t *);
} R;

static rtlsdr_dev_t   *rd;
static pthread_t       rt_thread;
static int             rt_streaming, rt_failed;
static double          rt_rate = 2400000;
static int             rt_gains[64], rt_ngains;
static float           rt_rms = -100, rt_peak = -100;
static double          rt_last_data;

static int rtl_load(void)
{
    if (R.lib) return 0;
    const char *names[] = { "librtlsdr.so.2", "librtlsdr.so.0", "librtlsdr.so", "librtlsdr.dylib", NULL };
    for (int i = 0; names[i] && !R.lib; i++) R.lib = dlopen(names[i], RTLD_NOW);
    if (!R.lib) return -1;
#define SYM(x) if (!(*(void **)&R.x = dlsym(R.lib, "rtlsdr_" #x))) { dlclose(R.lib); R.lib = NULL; return -1; }
    SYM(get_device_count) SYM(open) SYM(close) SYM(set_sample_rate) SYM(set_center_freq) SYM(set_tuner_gain_mode)
    SYM(get_tuner_gains) SYM(set_tuner_gain) SYM(set_freq_correction) SYM(reset_buffer) SYM(read_async) SYM(cancel_async)
#undef SYM
    return 0;
}

static void rtl_cb(unsigned char *buf, uint32_t len, void *ctx)
{
    (void)ctx;
    size_t n = len / 2;
    /* input level from a sparse look at the block */
    double p = 0; int pk = 0;
    for (size_t i = 0; i < 2 * n; i += 16) { int v = buf[i] - 127; p += v * v; if (abs(v) > pk) pk = abs(v); }
    rt_rms = (float)(10 * log10(p / (double)(n / 8 + 1) / (128.0 * 128.0) + 1e-12));
    rt_peak = (float)(20 * log10(pk / 128.0 + 1e-9));
    rt_last_data = mono();
    rx_push_u8(buf, n);
}

static void *rtl_main(void *a)
{
    (void)a;
    /* 6 buffers of 8 k samples: about 20 ms queued at 2.4 MS/s, so retunes stay quick */
    int r = R.read_async(rd, rtl_cb, NULL, 6, 16384);
    if (rt_streaming) rt_failed = 1;           /* returned without being cancelled: unplugged */
    (void)r;
    return NULL;
}

static int r_count(void) { return rtl_load() == 0 ? (int)R.get_device_count() : 0; }
static int r_open(char *err, size_t len)
{
    if (rtl_load() != 0) { snprintf(err, len, "librtlsdr isn't installed (sudo apt install librtlsdr2 or rtl-sdr)"); return -1; }
    if (R.open(&rd, 0) != 0) {
        rd = NULL;
        snprintf(err, len, "Can't open the RTL-SDR. Is it in use, or does the kernel's TV driver hold it? (see the README)");
        return -1;
    }
    rt_ngains = R.get_tuner_gains(rd, rt_gains);
    if (rt_ngains < 0 || rt_ngains > 64) rt_ngains = 0;
    R.set_tuner_gain_mode(rd, 1);
    return 0;
}
static void r_stop(void)
{
    if (!rd || !rt_streaming) return;
    rt_streaming = 0;
    R.cancel_async(rd);
    pthread_join(rt_thread, NULL);
}
static void r_close(void) { if (rd) { r_stop(); R.close(rd); rd = NULL; } }
static int r_start(double rate)
{
    r_stop();
    rt_rate = rate;
    if (R.set_sample_rate(rd, (uint32_t)rate) != 0) return -1;
    R.reset_buffer(rd);
    rt_failed = 0;
    rt_streaming = 1;
    rt_last_data = mono();
    rx_discard();
    if (pthread_create(&rt_thread, NULL, rtl_main, NULL) != 0) { rt_streaming = 0; return -1; }
    return 0;
}
static void r_tune(double hz)
{
    R.set_center_freq(rd, (uint32_t)hz);
    /* No settle signal from the dongle: drop what is queued in the USB buffers and
       about 10 ms for the tuner's PLL. */
    rx_skip((size_t)(6 * 8192 + rt_rate * 0.010));
}
/* The station's gain setting is on the MSi2500's 0-102 scale; an R820T spans 0-49.6 dB */
static void r_gain(int g)
{
    if (!rt_ngains) return;
    int db = (int)lround(g * 49.6 / 102);
    int best = rt_gains[0];
    for (int i = 0; i < rt_ngains; i++) if (abs(rt_gains[i] - db * 10) < abs(best - db * 10)) best = rt_gains[i];
    R.set_tuner_gain_mode(rd, 1);
    R.set_tuner_gain(rd, best);
}
static void r_agc(int on) { if (on) R.set_tuner_gain_mode(rd, 0); }
static void r_ppm(double p) { if (lround(p)) R.set_freq_correction(rd, (int)lround(p)); }
static int  r_ok(void) { return rd && rt_streaming && !rt_failed && mono() - rt_last_data < 3; }
static void r_level(float *rms, float *peak) { *rms = rt_rms; *peak = rt_peak; }
static uint64_t r_lost(void) { return 0; }
static int  r_supported(double hz) { return hz >= 24e6 && hz <= 1766e6; }   /* R820T/R828D */

const rx_backend RX_RTL = {
    "rtlsdr", "RTL-SDR dongle (RTL2832U)", "RTL2832U",
    2400000, 4096, 8, 0, 2400000, 49,
    r_count, r_open, r_close, r_start, r_stop, r_tune, r_gain, r_agc, r_ppm, r_ok, r_level, r_lost, r_supported,
};

/* ---- simulator ----
 * Known transmitters for tests and demos: two FM stations, walkie-talkie, marine,
 * ham and aircraft calls on fixed schedules, and ADS-B replies on 1090 MHz. It
 * behaves like an RTL-SDR (2.4 MS/s, no settle signal), so it exercises that path.
 */

typedef struct { double f; int kind; double period, on, phase0, err; float level; } simsig_t;
enum { S_WFM, S_NFM, S_AM, S_ADSB };
static const simsig_t SIMS[] = {
    {  93.0e6,    S_WFM,  0,  0,  0,    0,   -30 },
    {  97.8e6,    S_WFM,  0,  0,  0,    0,   -36 },
    { 446.00625e6, S_NFM, 12, 4,  1,  300,   -40 },
    { 446.05625e6, S_NFM, 30, 6,  9, -450,   -48 },
    { 145.500e6,  S_NFM, 20,  3,  5,  120,   -45 },
    { 156.800e6,  S_NFM, 25,  5,  3, -200,   -42 },
    { 118.100e6,  S_AM,  15,  4,  7,    0,   -44 },
    { 1090e6,     S_ADSB, 0.25, 0, 0,  0,    -30 },
};
static const char *SIM_ADSB[] = {
    "8D4840D6202CC371C32CE0576098", "8D40621D58C382D690C8AC2863A7", "8D40621D58C386435CC412692AD6",
    "8D485020994409940838175B284F",
};

static pthread_t sim_thread;
static volatile int sim_on, sim_open;
static double sim_rate = 2400000, sim_freq = 100e6, sim_t0;
static int    sim_gain = 60;                 /* the levels below are at the default gain */

static uint32_t lcg = 12345;
static inline float noise1(void)
{
    /* sum of 4 uniforms: close enough to Gaussian */
    float s = 0;
    for (int i = 0; i < 4; i++) { lcg = lcg * 1664525u + 1013904223u; s += (float)(lcg >> 8) / 16777216.0f; }
    return s - 2.0f;
}

static void *sim_main(void *a)
{
    (void)a;
    const size_t blk = 24000;              /* 10 ms at 2.4 MS/s */
    int16_t *buf = malloc(sizeof(int16_t) * 2 * 120000);
    float *re = malloc(sizeof(float) * 120000), *im = malloc(sizeof(float) * 120000);
    double ph[8] = {0};
    double t = mono() - sim_t0, next = mono();
    uint64_t adsb_n = 0;
    while (sim_on) {
        size_t n = (size_t)(blk * sim_rate / 2400000);
        if (n > 120000) n = 120000;
        float nl = 0.0015f * powf(10, (sim_gain - 60) * 0.5f / 20.0f);
        double fc = sim_freq;                 /* one tuning per block, like a real tuner */
        for (size_t i = 0; i < n; i++) { re[i] = nl * noise1(); im[i] = nl * noise1(); }
        for (int k = 0; k < (int)(sizeof SIMS / sizeof SIMS[0]); k++) {
            const simsig_t *s = &SIMS[k];
            double off = s->f + s->err - fc;
            if (fabs(off) > sim_rate * 0.45) continue;
            double amp = pow(10, (s->level + (sim_gain - 60) * 0.5) / 20.0);
            if (s->kind == S_ADSB) {
                /* one reply every 0.25 s: 8 us preamble, 112 bits of pulse position */
                double tb = t + (double)n / sim_rate;
                if (floor(tb / s->period) == floor(t / s->period)) continue;
                const char *hex = SIM_ADSB[adsb_n++ % 4];
                size_t start = n / 3;
                double sps = sim_rate / 1e6;
                for (size_t i = 0; i < (size_t)(120 * sps) && start + i < n; i++) {
                    double us = i / sps;
                    int hi = 0;
                    if (us < 8) hi = (us < 0.5) || (us >= 1 && us < 1.5) || (us >= 3.5 && us < 4) || (us >= 4.5 && us < 5);
                    else {
                        int bit = (int)(us - 8);
                        if (bit < 112) {
                            int nib = hex[bit / 4] <= '9' ? hex[bit / 4] - '0' : hex[bit / 4] - 'A' + 10;
                            int b = (nib >> (3 - bit % 4)) & 1;
                            double frac = (us - 8) - bit;
                            hi = b ? frac < 0.5 : frac >= 0.5;
                        }
                    }
                    if (hi) { re[start + i] += (float)amp; }
                }
                continue;
            }
            int active = s->period == 0 || fmod(t + s->phase0, s->period) < s->on;
            if (!active) continue;
            double w = 2 * M_PI * off / sim_rate;
            for (size_t i = 0; i < n; i++) {
                double tt = t + i / sim_rate;
                double inst = w, a2 = amp;
                /* "speech": a few tones across 300-3000 Hz with a syllable-rate envelope */
                double env = 0.55 + 0.45 * sin(2 * M_PI * 3.1 * tt + k);
                double voice = env * (0.35 * sin(2 * M_PI * 420 * tt) + 0.3 * sin(2 * M_PI * 1130 * tt + 1) +
                                      0.2 * sin(2 * M_PI * 1870 * tt + 2) + 0.15 * sin(2 * M_PI * 2650 * tt + 3));
                if (s->kind == S_WFM)   /* programme audio, the 19 kHz stereo pilot and a 57 kHz RDS-like tone */
                    inst += 2 * M_PI * (68000 * (0.4 * sin(2 * M_PI * 400 * tt) + 0.35 * sin(2 * M_PI * 1130 * tt + 1) + 0.25 * sin(2 * M_PI * 2310 * tt + 2))
                                        + 7000 * sin(2 * M_PI * 19000 * tt) + 3000 * sin(2 * M_PI * 57000 * tt)) / sim_rate;
                else if (s->kind == S_NFM) inst += 2 * M_PI * 4500 * voice / sim_rate;
                else if (s->kind == S_AM) a2 = amp * (1 + 0.8 * voice);
                ph[k] += inst;
                re[i] += (float)(a2 * cos(ph[k]));
                im[i] += (float)(a2 * sin(ph[k]));
            }
            ph[k] = fmod(ph[k], 2 * M_PI);
        }
        for (size_t i = 0; i < n; i++) {
            float va = re[i] * 32767, b = im[i] * 32767;
            buf[2 * i] = (int16_t)(va > 32767 ? 32767 : va < -32767 ? -32767 : va);
            buf[2 * i + 1] = (int16_t)(b > 32767 ? 32767 : b < -32767 ? -32767 : b);
        }
        rx_push_i16(buf, n);
        t += (double)n / sim_rate;
        next += (double)n / sim_rate;
        double wait = next - mono();
        if (wait > 0) usleep((useconds_t)(wait * 1e6));
        else if (wait < -0.5) next = mono();
    }
    free(buf); free(re); free(im);
    return NULL;
}

static int  s_count(void) { return 1; }
static int  s_open(char *err, size_t len) { (void)err; (void)len; sim_open = 1; sim_t0 = mono(); return 0; }
static void s_stop(void) { if (sim_on) { sim_on = 0; pthread_join(sim_thread, NULL); } }
static void s_close(void) { s_stop(); sim_open = 0; }
static int  s_start(double rate)
{
    s_stop();
    sim_rate = rate;
    rx_discard();
    sim_on = 1;
    return pthread_create(&sim_thread, NULL, sim_main, NULL) == 0 ? 0 : -1;
}
static void s_tune(double hz) { sim_freq = hz; rx_skip((size_t)(sim_rate * 0.022)); }   /* the block in flight, and one more */
static void s_gain(int db) { sim_gain = db; }
static void s_agc(int on) { if (on) sim_gain = 60; }
static void s_ppm(double p) { (void)p; }
static int  s_ok(void) { return sim_open && sim_on; }
static void s_level(float *rms, float *peak) { *rms = -45; *peak = -30; }
static uint64_t s_lost(void) { return 0; }
static int  s_supported(double hz) { return hz >= 24e6 && hz <= 1766e6; }

const rx_backend RX_SIM = {
    "sim", "Simulated receiver (for testing)", "simulator",
    2400000, 4096, 8, 0, 2400000, 49,
    s_count, s_open, s_close, s_start, s_stop, s_tune, s_gain, s_agc, s_ppm, s_ok, s_level, s_lost, s_supported,
};

const rx_backend *rx_find(const char *id)
{
    if (!id || !strcmp(id, "auto")) return NULL;
    if (!strcmp(id, "msi2500")) return &RX_MSI;
    if (!strcmp(id, "rtlsdr")) return &RX_RTL;
    if (!strcmp(id, "sim")) return &RX_SIM;
    return NULL;
}

const rx_backend *rx_auto(void)
{
    if (RX_MSI.count() > 0) return &RX_MSI;
    if (RX_RTL.count() > 0) return &RX_RTL;
    return NULL;
}
