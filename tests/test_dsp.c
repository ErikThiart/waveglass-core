// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/* Unit tests for the DSP library (no hardware). */
#include "msi2500_dsp.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

static int checks, failures;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; printf("FAIL %s:%d: ", __FILE__, __LINE__); printf(__VA_ARGS__); printf("\n"); } } while (0)

static unsigned rng = 12345;
static float noise(void) { rng = rng * 1664525u + 1013904223u; return ((float)(rng >> 8) / 16777216.0f - 0.5f); }

/* fraction of the audio's power at `freq` (Goertzel over the given span) */
static double tone_fraction(const float *x, size_t n, double freq, double rate)
{
    double w = 2 * M_PI * freq / rate, c = 2 * cos(w), s1 = 0, s2 = 0, total = 0;
    for (size_t k = 0; k < n; k++) { double s0 = x[k] + c * s1 - s2; s2 = s1; s1 = s0; total += (double)x[k] * x[k]; }
    double p = s1 * s1 + s2 * s2 - c * s1 * s2;
    return total > 0 ? 2 * p / (n * total) : 0;
}

static void test_lowpass(void)
{
    float h[101];
    msid_lowpass(h, 101, 15000, 240000);
    double sum = 0;
    for (int i = 0; i < 101; i++) sum += h[i];
    CHECK(fabs(sum - 1) < 1e-5, "lowpass DC gain %f", sum);
    CHECK(fabsf(h[10] - h[90]) < 1e-7f, "lowpass symmetric");
}

static void test_spectrum(void)
{
    const unsigned n = 4096;
    msid_spectrum *s = msid_spectrum_new(n);
    CHECK(s && msid_spectrum_size(s) == n, "spectrum created");
    CHECK(msid_spectrum_new(1000) == NULL, "non power of two refused");
    float *iq = malloc(sizeof(float) * 2 * n * 4), *db = malloc(sizeof(float) * n);
    int bin = 300;  /* +300 bins above centre */
    for (unsigned k = 0; k < n * 4; k++) {
        double p = 2 * M_PI * bin * k / n;
        iq[2 * k] = (float)cos(p); iq[2 * k + 1] = (float)sin(p);
    }
    msid_spectrum_set_averaging(s, 0);
    msid_spectrum_process(s, iq, db);
    int peak = 0;
    for (unsigned k = 1; k < n; k++) if (db[k] > db[peak]) peak = (int)k;
    CHECK(peak == (int)n / 2 + bin, "tone bin %d", peak);
    CHECK(fabsf(db[peak]) < 0.05f, "full-scale tone reads 0 dB (%f)", db[peak]);
    CHECK(db[n / 2 - bin] < -100, "no image (%f)", db[n / 2 - bin]);

    msid_spectrum_average(s, iq, 4, db);
    CHECK(fabsf(db[n / 2 + bin]) < 0.05f, "averaged tone 0 dB (%f)", db[n / 2 + bin]);

    /* smoothing converges towards the input */
    msid_spectrum_set_averaging(s, 0.9f);
    msid_spectrum_reset(s);
    for (int i = 0; i < 80; i++) msid_spectrum_process(s, iq, db);
    CHECK(fabsf(db[n / 2 + bin]) < 0.1f, "smoothed tone 0 dB (%f)", db[n / 2 + bin]);
    /* DC removal: an offset shows as a spike unless removed */
    for (unsigned k = 0; k < n; k++) { iq[2 * k] = 0.2f + 1e-3f * noise(); iq[2 * k + 1] = -0.1f + 1e-3f * noise(); }
    msid_spectrum_set_averaging(s, 0);
    msid_spectrum_process(s, iq, db);
    float spike = db[n / 2];
    msid_spectrum_set_dc_removal(s, 1);
    msid_spectrum_process(s, iq, db);
    CHECK(spike > -15 && db[n / 2] < spike - 40, "DC removed (%.1f -> %.1f dB)", spike, db[n / 2]);

    /* envelope: steady FM vs AM, inside the same bins */
    CHECK(msid_spectrum_envelope_cv(NULL, 0, 10) == 1, "no spectrum -> 1");
    for (int kind = 0; kind < 2; kind++) {
        double ph = 0;
        for (unsigned k = 0; k < n; k++) {
            double t = k / 7.2e6, m = sin(2 * M_PI * 3000 * t);
            double f = 100000 + (kind == 0 ? 2500 * m : 0), a = kind == 1 ? 0.3 * (1 + 0.8 * m) : 0.3;
            ph += 2 * M_PI * f / 7.2e6;
            iq[2 * k] = (float)(a * cos(ph)); iq[2 * k + 1] = (float)(a * sin(ph));
        }
        msid_spectrum_process(s, iq, db);
        int c = (int)n / 2 + (int)lround(100000 / (7.2e6 / n));
        float cv = msid_spectrum_envelope_cv(s, c - 8, c + 8);
        if (kind == 0) CHECK(cv < 0.12f, "FM envelope steady (cv %.3f)", cv);
        else CHECK(cv > 0.4f, "AM envelope varies (cv %.3f)", cv);
    }
    free(iq); free(db);
    msid_spectrum_free(s);
}

typedef enum { SIG_FM, SIG_AM, SIG_TONE } sigkind;

/* carrier at `offset`, modulated by a `tone` Hz sine */
static float *make_iq(double rate, size_t n, double offset, sigkind kind, double tone, double depth, double amp)
{
    float *iq = malloc(sizeof(float) * 2 * n);
    double ph = 0;
    for (size_t k = 0; k < n; k++) {
        double t = k / rate, m = sin(2 * M_PI * tone * t), a = amp, f = offset;
        if (kind == SIG_FM) f += depth * m;
        if (kind == SIG_AM) a *= 1 + depth * m;
        if (kind == SIG_TONE) f += tone;
        ph += 2 * M_PI * f / rate;
        iq[2 * k] = (float)(a * cos(ph)) + 1e-4f * noise();
        iq[2 * k + 1] = (float)(a * sin(ph)) + 1e-4f * noise();
    }
    return iq;
}

static size_t run(msid_demod *d, const float *iq, size_t n, size_t chunk, float *audio, size_t max)
{
    size_t got = 0;
    for (size_t at = 0; at < n; at += chunk) {
        size_t len = n - at < chunk ? n - at : chunk;
        got += msid_demod_process(d, iq + 2 * at, len, audio + got, max - got);
    }
    return got;
}

static void test_demod_mode(const char *name, double rate, msid_mode_t mode, sigkind kind, double offset, double depth, double expect_tone)
{
    size_t n = (size_t)(rate * 0.5);
    float *iq = make_iq(rate, n, offset, kind, kind == SIG_TONE ? expect_tone : 1000, depth, 0.3);
    msid_demod *d = msid_demod_new(rate);
    CHECK(d != NULL, "%s: demod created", name);
    msid_demod_set_mode(d, mode, 0);
    msid_demod_set_offset(d, offset);
    msid_demod_set_volume(d, 1);
    size_t max = n * 48000 / (size_t)rate + 64;
    float *audio = malloc(sizeof(float) * max);
    size_t got = run(d, iq, n, 65536, audio, max);
    CHECK(got > max - 2000 && got <= max, "%s: audio length %zu of %zu", name, got, max);
    double frac = tone_fraction(audio + got / 2, got / 2, expect_tone, 48000);
    CHECK(frac > 0.9, "%s: %g Hz tone is %.1f%% of the audio", name, expect_tone, 100 * frac);
    double rms = 0;
    for (size_t k = got / 2; k < got; k++) rms += audio[k] * audio[k];
    rms = sqrt(rms / (got - got / 2));
    CHECK(rms > 0.05 && rms < 1, "%s: audio level %.3f", name, rms);
    float pw = msid_demod_channel_power(d);
    CHECK(fabsf(pw - 20 * log10f(0.3f)) < 1.5f || kind == SIG_AM, "%s: channel power %.1f dBFS", name, pw);
    if (mode == MSID_WFM) {
        size_t m = 0;
        const float *mpx = msid_demod_mpx(d, &m);
        CHECK(mpx && m > 0, "%s: MPX available", name);
    }
    free(audio); free(iq);
    msid_demod_free(d);
}

/* A voice FM transmitter 2 kHz off frequency, with a 100 Hz CTCSS tone and a 1 kHz tone:
   the audio keeps the 1 kHz tone and loses the DC level and the sub-tone. */
static void test_nfm_highpass(void)
{
    const double rate = 2400000, off = -150000 + 2000;
    const size_t n = 480000;                 /* 0.2 s */
    float *iq = malloc(sizeof(float) * 2 * n), *audio = malloc(sizeof(float) * 20000);
    double ph = 0;
    for (size_t i = 0; i < n; i++) {
        double t = i / rate;
        double f = off + 2500 * sin(2 * M_PI * 1000 * t) + 500 * sin(2 * M_PI * 100 * t);
        ph += 2 * M_PI * f / rate;
        iq[2 * i] = (float)(0.3 * cos(ph)); iq[2 * i + 1] = (float)(0.3 * sin(ph));
    }
    msid_demod *d = msid_demod_new(rate);
    msid_demod_set_mode(d, MSID_NFM, 0);
    msid_demod_set_offset(d, -150000);
    size_t got = 0;
    for (int rep = 0; rep < 3; rep++) got = msid_demod_process(d, iq, n, audio, 20000);   /* settle */
    double mean = 0, c1 = 0, s1 = 0, c100 = 0, s100 = 0;
    for (size_t k = 0; k < got; k++) {
        double t = k / 48000.0;
        mean += audio[k];
        c1 += audio[k] * cos(2 * M_PI * 1000 * t); s1 += audio[k] * sin(2 * M_PI * 1000 * t);
        c100 += audio[k] * cos(2 * M_PI * 100 * t); s100 += audio[k] * sin(2 * M_PI * 100 * t);
    }
    mean /= (double)got;
    double a1 = 2 * sqrt(c1 * c1 + s1 * s1) / (double)got, a100 = 2 * sqrt(c100 * c100 + s100 * s100) / (double)got;
    CHECK(fabs(mean) < 0.005, "NFM: no DC from a 2 kHz frequency error (mean %.4f)", mean);
    CHECK(a1 > 0.12, "NFM: 1 kHz voice tone kept (%.3f)", a1);
    CHECK(a100 < a1 * 0.03, "NFM: 100 Hz CTCSS tone removed (%.4f vs %.3f)", a100, a1);
    msid_demod_free(d);
    free(iq); free(audio);
}

static void test_demod(void)
{
    test_nfm_highpass();
    CHECK(msid_demod_new(1000000) == NULL, "rate not a multiple of 480k refused");
    test_demod_mode("WFM", 2400000, MSID_WFM, SIG_FM, 300000, 50000, 1000);
    test_demod_mode("WFM 12M", 12000000, MSID_WFM, SIG_FM, -2100000, 50000, 1000);
    test_demod_mode("NFM", 2400000, MSID_NFM, SIG_FM, -150000, 2500, 1000);
    test_demod_mode("AM", 2400000, MSID_AM, SIG_AM, 50000, 0.5, 1000);
    test_demod_mode("USB", 2400000, MSID_USB, SIG_TONE, 120000, 0, 1000);
    test_demod_mode("LSB", 2400000, MSID_LSB, SIG_TONE, 120000, 0, -1000);

    /* bandwidth clamps */
    msid_demod *d = msid_demod_new(2400000);
    msid_demod_set_mode(d, MSID_NFM, 100);
    CHECK(msid_demod_bandwidth(d) == 5000, "bandwidth clamped up");
    msid_demod_set_mode(d, MSID_NFM, 0);
    CHECK(msid_demod_bandwidth(d) == 12500 && msid_demod_mode(d) == MSID_NFM, "default bandwidth");

    /* chunking doesn't change the result */
    size_t n = 480000;
    float *iq = make_iq(2400000, n, 100000, SIG_FM, 1000, 3000, 0.3);
    msid_demod_set_offset(d, 100000);
    float *a = malloc(sizeof(float) * 20000), *b = malloc(sizeof(float) * 20000);
    msid_demod_reset(d);
    size_t na = run(d, iq, n, n, a, 20000);
    msid_demod *d2 = msid_demod_new(2400000);
    msid_demod_set_mode(d2, MSID_NFM, 0);
    msid_demod_set_offset(d2, 100000);
    size_t nb = run(d2, iq, n, 7777, b, 20000);
    double diff = 0;
    for (size_t k = 0; k < (na < nb ? na : nb); k++) diff = fmax(diff, fabs(a[k] - b[k]));
    CHECK(na == nb && diff < 0.02, "chunked output matches (%zu vs %zu, max diff %g)", na, nb, diff);

    /* squelch */
    msid_demod_set_squelch(d2, -20);
    float *quiet = make_iq(2400000, 48000, 100000, SIG_TONE, 0, 0, 0.001);
    size_t q = msid_demod_process(d2, quiet, 48000, a, 20000);
    int zero = 1;
    for (size_t k = 0; k < q; k++) if (a[k] != 0) zero = 0;
    CHECK(!msid_demod_squelch_open(d2) && zero && q > 0, "squelch closes on a weak signal");
    free(quiet); free(a); free(b); free(iq);
    msid_demod_free(d); msid_demod_free(d2);
}

static void test_detect(void)
{
    const int n = 4096;
    float *db = malloc(sizeof(float) * n), *fl = malloc(sizeof(float) * n);
    for (int k = 0; k < n; k++) db[k] = -100 + 2 * noise() + (float)k / n * 6;   /* tilted floor */
    /* a narrow signal centred between bins 1000 and 1001, and a wide one at 3000 */
    for (int k = 995; k <= 1006; k++) db[k] = fmaxf(db[k], -60 - 3 * fabsf(k - 1000.5f));
    for (int k = 2950; k <= 3050; k++) db[k] = fmaxf(db[k], -70 - (float)abs(k - 3000) / 50 * 2);
    db[n / 2] = -40;   /* DC spike */
    msid_detect_params_t p = { .bin_hz = 7200000.0 / n, .lo_bin = 100, .hi_bin = n - 100,
                               .dc_guard_bins = 4, .threshold_db = 8, .subbands = 64, .clutter_extra_db = 6 };
    msid_signal_t s[16];
    int found = msid_detect(db, n, &p, fl, s, 16);
    CHECK(found == 2, "found %d signals", found);
    if (found >= 2) {
        CHECK(fabs(s[0].centre_bin - 1000.5) < 0.2, "narrow centre %.2f", s[0].centre_bin);
        CHECK(s[0].peak_bin == 1000 || s[0].peak_bin == 1001, "narrow peak %d", s[0].peak_bin);
        CHECK(s[0].snr_db > 35 && s[0].snr_db < 45, "narrow SNR %.1f", s[0].snr_db);
        CHECK(s[0].channel_snr_db > 30, "narrow channel SNR %.1f", s[0].channel_snr_db);
        CHECK(fabs(s[1].centre_bin - 3000) < 1, "wide centre %.2f", s[1].centre_bin);
        CHECK(s[1].lo_bin == 2950 && s[1].hi_bin == 3050 && fabs(s[1].bandwidth_hz - 101 * p.bin_hz) < 1, "wide extent %d..%d", s[1].lo_bin, s[1].hi_bin);
    }
    CHECK(fabsf(fl[200] - (-100 + 200.0f / n * 6)) < 2, "floor follows the tilt (%f)", fl[200]);
    CHECK(fabsf(fl[3900] - (-100 + 3900.0f / n * 6)) < 2, "floor follows the tilt (%f)", fl[3900]);

    /* clutter: lots of small bumps raise the threshold and the bumps go away */
    for (int i = 0; i < 20; i++) for (int k = 0; k < 3; k++) db[300 + i * 30 + k] = -91;
    found = msid_detect(db, n, &p, NULL, s, 16);
    CHECK(found == 2, "clutter guard leaves the 2 real signals (%d)", found);
    free(db); free(fl);
}

static int hex2(const char *h, uint8_t *out, int n)
{
    for (int i = 0; i < n; i++) { unsigned v; if (sscanf(h + 2 * i, "%2x", &v) != 1) return 0; out[i] = (uint8_t)v; }
    return 1;
}

static int got_msgs;
static uint8_t last_msg[14];
static void on_msg(const uint8_t msg[14], float level, void *ctx)
{
    (void)level; (void)ctx;
    got_msgs++;
    memcpy(last_msg, msg, 14);
}

static void test_modes(void)
{
    uint8_t m[14], orig[14];
    hex2("8D4840D6202CC371C32CE0576098", m, 14);
    memcpy(orig, m, 14);
    CHECK(msid_modes_crc(m, 14) == 0, "known DF17 has zero syndrome");
    CHECK(msid_modes_check_extended(m), "known DF17 good");
    m[6] ^= 0x10;
    CHECK(msid_modes_crc(m, 14) != 0, "bit error detected");
    CHECK(msid_modes_check_extended(m) && !memcmp(m, orig, 14), "single bit repaired");
    m[0] ^= 0x80;
    CHECK(!msid_modes_check_extended(m), "downlink format never repaired");
    m[0] ^= 0x80; m[3] ^= 0x01; m[9] ^= 0x40;
    CHECK(!msid_modes_check_extended(m), "two errors rejected");

    /* synthesise a reply at 6 MS/s: preamble then pulse-position bits */
    const int spu = 6;
    size_t n = 20000;
    float *iq = calloc(2 * n, sizeof(float));
    for (size_t k = 0; k < n; k++) { iq[2 * k] = 0.01f * noise(); iq[2 * k + 1] = 0.01f * noise(); }
    size_t at = 5000;
    double pulses[4] = { 0, 1, 3.5, 4.5 };
    for (int p = 0; p < 4; p++) for (int j = 0; j < 3; j++) iq[2 * (at + (size_t)(pulses[p] * spu) + j)] = 0.5f;
    for (int b = 0; b < 112; b++) {
        int one = (orig[b / 8] >> (7 - b % 8)) & 1;
        size_t s = at + 8 * (size_t)spu + (size_t)b * spu + (one ? 0 : 3);
        for (int j = 0; j < 3; j++) iq[2 * (s + j)] = 0.5f;
    }
    msid_modes *ms = msid_modes_new(on_msg, NULL);
    msid_modes_process_iq(ms, iq, 7000);           /* split across calls */
    msid_modes_process_iq(ms, iq + 2 * 7000, n - 7000);
    uint64_t pre = 0, good = 0;
    msid_modes_stats(ms, &pre, &good);
    CHECK(got_msgs == 1 && good == 1 && !memcmp(last_msg, orig, 14), "reply decoded (%d msgs, %llu preambles)", got_msgs, (unsigned long long)pre);
    msid_modes_free(ms);

    /* the same reply as magnitudes */
    got_msgs = 0;
    float *mag = malloc(sizeof(float) * n);
    for (size_t k = 0; k < n; k++) mag[k] = sqrtf(iq[2 * k] * iq[2 * k] + iq[2 * k + 1] * iq[2 * k + 1]);
    ms = msid_modes_new(on_msg, NULL);
    for (size_t at = 0; at < n; at += 3000) msid_modes_process_mag(ms, mag + at, n - at < 3000 ? n - at : 3000);
    CHECK(got_msgs == 1 && !memcmp(last_msg, orig, 14), "reply decoded from magnitudes");
    msid_modes_free(ms);
    free(mag);
    free(iq);
}

/* RDS: build 0A groups carrying a station name, modulate them as the standard says
 * (differential, biphase, BPSK on 57 kHz) into a 240 kHz MPX, decode them back */
static void rds_block(uint16_t data, int offset, int *bits, int *nb)
{
    static const uint16_t off[5] = { 0x0FC, 0x198, 0x168, 0x350, 0x1B4 };
    uint32_t blk = (uint32_t)data << 10 | (uint32_t)(msid_rds_checkword(data) ^ off[offset]);
    for (int i = 25; i >= 0; i--) bits[(*nb)++] = (blk >> i) & 1;
}

static void test_rds(void)
{
    CHECK(msid_rds_checkword(0) == 0, "checkword of 0");
    CHECK(msid_rds_checkword(0x1234) != msid_rds_checkword(0x1235), "checkword differs");
    const char *name = "TEST FM ";
    int nbits = 0, *bits = malloc(sizeof(int) * 26 * 4 * 4 * 6);
    for (int round = 0; round < 6; round++)
        for (int seg = 0; seg < 4; seg++) {
            rds_block(0x1234, 0, bits, &nbits);
            rds_block((uint16_t)((0 << 12) | (1 << 10) | (9 << 5) | seg), 1, bits, &nbits);
            rds_block(0xE0CD, 2, bits, &nbits);
            rds_block((uint16_t)((uint8_t)name[seg * 2] << 8 | (uint8_t)name[seg * 2 + 1]), 4, bits, &nbits);
        }
    const double rate = 240000, T = 1 / 1187.5;
    size_t n = (size_t)((nbits + 4) * T * rate);
    float *mpx = malloc(sizeof(float) * n);
    int sign = 1;
    /* symbols: s[b] = s[b-1] * (bit ? -1 : 1); biphase: +s then -s within each bit */
    int *sym = malloc(sizeof(int) * (size_t)(nbits + 4));
    for (int b = 0; b < nbits + 4; b++) { if (b < nbits && bits[b]) sign = -sign; sym[b] = sign; }
    for (size_t k = 0; k < n; k++) {
        double t = k / rate;
        int b = (int)(t / T);
        double half = (t / T - b) < 0.5 ? 1 : -1;
        mpx[k] = (float)(0.05 * sym[b] * half * cos(2 * M_PI * 57000 * t) + 0.3 * sin(2 * M_PI * 1000 * t) + 0.002 * noise());
    }
    msid_rds *r = msid_rds_new();
    for (size_t at = 0; at < n; at += 4800) msid_rds_process(r, mpx + at, n - at < 4800 ? n - at : 4800);
    msid_rds_info_t info;
    msid_rds_info(r, &info);
    CHECK(info.has_pi && info.pi == 0x1234, "RDS PI %04X", info.pi);
    CHECK(info.has_station_name && !strcmp(info.station_name, "TEST FM"), "RDS name '%s'", info.station_name);
    CHECK(info.pty == 9 && info.traffic_program == 1, "RDS PTY %d TP %d", info.pty, info.traffic_program);
    CHECK(info.groups >= 18, "RDS groups %u (errors %u)", info.groups, info.errors);
    CHECK(!strcmp(msid_rds_pty_name(9), "Varied") && msid_rds_pty_name(40) == NULL, "PTY names");
    msid_rds_reset(r);
    msid_rds_info(r, &info);
    CHECK(!info.has_station_name && info.groups == 0 && info.pty == -1, "RDS reset");
    msid_rds_free(r);
    free(mpx); free(bits); free(sym);
}

int main(void)
{
    test_lowpass();
    test_spectrum();
    test_demod();
    test_detect();
    test_modes();
    test_rds();
    printf("test_dsp: %d checks, %d failures\n", checks, failures);
    return failures != 0;
}
