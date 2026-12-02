// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * Unit tests for the hardware-independent core: synthesizer maths, band
 * plan, gain mapping, bandwidth selection and every sample unpacker.
 * No device needed. Run with `make test`.
 */
#include "../src/core.h"

#include <math.h>
#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int failures, checks;

#define CHECK(cond, ...) do {                                         \
    checks++;                                                         \
    if (!(cond)) {                                                    \
        failures++;                                                   \
        fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);          \
        fprintf(stderr, __VA_ARGS__);                                 \
        fputc('\n', stderr);                                          \
    }                                                                 \
} while (0)

static const double FREF = MSI_F_REF_NOMINAL;

/* ---- formats ------------------------------------------------------------ */

static void test_formats(void)
{
    CHECK(msi_core_pairs_per_block(MSI_FMT_14BIT) == 252, "14-bit pairs");
    CHECK(msi_core_pairs_per_block(MSI_FMT_12BIT) == 336, "12-bit pairs");
    CHECK(msi_core_pairs_per_block(MSI_FMT_10BIT) == 384, "10-bit pairs");
    CHECK(msi_core_pairs_per_block(MSI_FMT_8BIT)  == 504, "8-bit pairs");
    CHECK(msi_core_pairs_per_block(MSI_FMT_AUTO)  == 0,   "AUTO has no layout");

    CHECK(msi_core_format_max_rate(MSI_FMT_14BIT) ==  6048000, "14-bit max rate");
    CHECK(msi_core_format_max_rate(MSI_FMT_8BIT)  == 12096000, "8-bit max rate");

    CHECK(msi_core_resolve_format(MSI_FMT_AUTO, 2048000)  == MSI_FMT_14BIT, "auto 2.048M");
    CHECK(msi_core_resolve_format(MSI_FMT_AUTO, 6048000)  == MSI_FMT_14BIT, "auto 6.048M");
    CHECK(msi_core_resolve_format(MSI_FMT_AUTO, 6048001)  == MSI_FMT_12BIT, "auto 6.048M+1");
    CHECK(msi_core_resolve_format(MSI_FMT_AUTO, 9000000)  == MSI_FMT_10BIT, "auto 9M");
    CHECK(msi_core_resolve_format(MSI_FMT_AUTO, 12000000) == MSI_FMT_8BIT,  "auto 12M");
    CHECK(msi_core_resolve_format(MSI_FMT_8BIT, 2048000)  == MSI_FMT_8BIT,  "explicit kept");
}

/* ---- ADC clock ------------------------------------------------------------ */

/* Independent decode of reg3/reg4 back to a sample rate. */
static double decode_adc(const msi_adc_regs_t *a, double fref, unsigned *div_out, unsigned *n_out)
{
    unsigned div = (((a->reg3 >> 2) & 7) + 1) * 2;
    unsigned n = (a->reg3 >> 8) & 0xf;
    uint32_t frac = ((a->reg3 >> 7) & 1) << 20 | (a->reg4 & 0xfffff);
    if (div_out) *div_out = div;
    if (n_out) *n_out = n;
    return (n + frac / 2097152.0) * 2 * fref / (div * 12.0);
}

static void test_adc(void)
{
    const uint32_t rates[] = { 1300000, 1536000, 2000000, 2048000, 2400000, 3000000, 3200000,
                               4000000, 5000000, 6000000, 6048000, 8000000, 9000000, 10000000,
                               12000000, 12096000 };
    const double ppms[] = { 0, 37.5, -50, 120 };

    for (size_t p = 0; p < sizeof ppms / sizeof ppms[0]; p++) {
        double fr = FREF * (1 + ppms[p] * 1e-6);
        for (size_t i = 0; i < sizeof rates / sizeof rates[0]; i++) {
            msi_format_t f = msi_core_resolve_format(MSI_FMT_AUTO, rates[i]);
            msi_adc_regs_t a;
            int r = msi_core_adc_regs(rates[i], f, fr, &a);
            CHECK(r == MSI_OK, "adc_regs(%u) returned %d", rates[i], r);
            if (r) continue;
            unsigned div, n;
            double got = decode_adc(&a, fr, &div, &n);
            CHECK(fabs(got - rates[i]) < 1.0, "rate %u ppm %.1f decodes to %.3f", rates[i], ppms[p], got);
            CHECK(fabs(a.actual_rate - got) < 1e-6, "actual_rate %.3f vs decode %.3f", a.actual_rate, got);
            double vco = rates[i] * div * 12.0;
            CHECK(vco >= 202e6, "vco %.0f below 202 MHz at %u", vco, rates[i]);
            CHECK(div == 4 || rates[i] * (div - 2) * 12.0 < 202e6, "divider %u not minimal at %u", div, rates[i]);
            CHECK((a.reg3 & 3) == 3 && (a.reg3 >> 16) == 1, "fixed reg3 bits at %u", rates[i]);
        }
    }

    msi_adc_regs_t a;
    CHECK(msi_core_adc_regs(1299999, MSI_FMT_14BIT, FREF, &a) == MSI_ERR_ARG, "below min rejected");
    CHECK(msi_core_adc_regs(12096001, MSI_FMT_8BIT, FREF, &a) == MSI_ERR_ARG, "above max rejected");
    CHECK(msi_core_adc_regs(2048000, MSI_FMT_AUTO, FREF, &a) == MSI_ERR_ARG, "AUTO format rejected");

    /* format register and nibble pairs */
    struct { msi_format_t f; uint32_t reg7, nib; } fm[] = {
        { MSI_FMT_14BIT, 0x94, 1 }, { MSI_FMT_12BIT, 0x85, 5 }, { MSI_FMT_10BIT, 0xa5, 9 }, { MSI_FMT_8BIT, 0xc94, 0xd } };
    for (size_t i = 0; i < 4; i++) {
        CHECK(msi_core_adc_regs(2048000, fm[i].f, FREF, &a) == MSI_OK, "fmt %d", fm[i].f);
        CHECK(a.reg7 == fm[i].reg7, "reg7 for fmt %d = %x", fm[i].f, a.reg7);
        CHECK(((a.reg3 >> 12) & 0xf) == fm[i].nib, "nibble for fmt %d", fm[i].f);
    }
}

/* ---- tuner ------------------------------------------------------------- */

static double decode_tuner(const msi_tuner_regs_t *t, double fref)
{
    uint32_t n = (t->reg2 >> 16) & 0x3f;
    uint32_t frac = (t->reg2 >> 4) & 0xfff;
    uint32_t thresh = (t->reg5 >> 4) & 0xfff;
    uint32_t afc = (t->reg3 >> 4) & 0xfff;
    double vco = (n + (frac + afc / 4096.0) / thresh) * 4 * fref;
    double off = t->band->upconvert ? 5 * fref : 0;
    return vco / t->band->lo_div - off;
}

static void test_tuner(void)
{
    const double ppms[] = { 0, -23.4, 80 };
    int tested = 0;
    for (size_t p = 0; p < 3; p++) {
        double fr = FREF * (1 + ppms[p] * 1e-6);
        /* sweep the whole range with an awkward step so values land everywhere */
        for (uint64_t f = 150000; f <= 2000000000ULL; f += 9973331ULL) {
            msi_tuner_regs_t t;
            int r = msi_core_tuner_regs(f, 0, 2048000, fr, &t);
            if (f >= MSI_GAP_LO && f < MSI_GAP_HI) {
                CHECK(r != MSI_OK, "tuner_regs(%llu) in the gap must fail", (unsigned long long)f);
                continue;
            }
            CHECK(r == MSI_OK, "tuner_regs(%llu) returned %d", (unsigned long long)f, r);
            if (r) continue;
            tested++;
            double got = decode_tuner(&t, fr);
            /* resolution is one AFC step: 4 x Fref / (lo_div x thresh x 4096) */
            double step = 4 * fr / ((double)t.band->lo_div * MSI_TUNER_THRESH * 4096.0);
            CHECK(fabs(got - (double)f) <= step / 2 + 1e-3, "freq %llu ppm %.1f decodes to %.3f (step %.3f)",
                  (unsigned long long)f, ppms[p], got, step);
            CHECK(step < 4.0, "tuning step %.3f Hz too coarse at %llu", step, (unsigned long long)f);
            CHECK(fabs(t.actual_freq - got) < 1e-3, "actual_freq mismatch at %llu", (unsigned long long)f);
            CHECK((t.reg0 & 0xf) == 0 && (t.reg2 & 0xf) == 2 && (t.reg3 & 0xf) == 3 && (t.reg5 & 0xf) == 5,
                  "tuner register address nibbles at %llu", (unsigned long long)f);
            CHECK(((t.reg2 >> 4) & 0xfff) < MSI_TUNER_THRESH, "frac < thresh at %llu", (unsigned long long)f);
            CHECK(((t.reg0 >> 4) & 0x1f) == t.band->mode, "mode bits at %llu", (unsigned long long)f);
            CHECK(((t.reg0 >> 17) & 7) == 2, "crystal code at %llu", (unsigned long long)f);
            CHECK(((t.reg0 >> 10) & 1) == 1, "synth enabled at %llu", (unsigned long long)f);
            CHECK(((t.reg5 >> 16) & 0xff) == 0x28, "reserved bits at %llu", (unsigned long long)f);
        }
    }
    CHECK(tested > 500, "tuner sweep covered %d points", tested);

    /* band edges */
    CHECK(msi_core_band_for(49999999)->mode  == MSI_MODE_AM,  "49.999999 MHz is AM");
    CHECK(msi_core_band_for(50000000)->mode  == MSI_MODE_VHF, "50 MHz is VHF");
    CHECK(msi_core_band_for(107999999)->mode == MSI_MODE_VHF, "107.999999 MHz is VHF");
    CHECK(msi_core_band_for(108000000)->mode == MSI_MODE_B3,  "108 MHz is B3");
    CHECK(msi_core_band_for(249999999)->mode == MSI_MODE_B3,  "249.999999 MHz is B3");
    CHECK(msi_core_band_for(250000000) == NULL,               "250 MHz is in the tuning gap");
    CHECK(msi_core_band_for(330000000) == NULL,               "330 MHz is in the tuning gap");
    CHECK(msi_core_band_for(419999999) == NULL,               "419.999999 MHz is in the tuning gap");
    CHECK(msi_core_band_for(420000000)->mode == MSI_MODE_B45, "420 MHz is B4/5");
    CHECK(msi_core_band_for(960000000)->mode == MSI_MODE_BL,  "960 MHz is L");
    CHECK(msi_core_band_for(2000000000ULL) != NULL,           "2 GHz supported");
    CHECK(msi_core_band_for(2000000001ULL) == NULL,           "above 2 GHz rejected");
    CHECK(msi_core_band_for(99999) == NULL,                   "below 100 kHz rejected");

    /* AM path sets the up-converter and AM port bits */
    msi_tuner_regs_t t;
    CHECK(msi_core_tuner_regs(7100000, 0, 2048000, FREF, &t) == MSI_OK, "7.1 MHz");
    CHECK((t.reg0 >> 9 & 1) && (t.reg0 >> 11 & 1), "AM up-convert and port 2 bits");
    CHECK(msi_core_tuner_regs(100000000, 0, 2048000, FREF, &t) == MSI_OK, "100 MHz");
    CHECK(!(t.reg0 >> 9 & 1) && !(t.reg0 >> 11 & 1), "VHF has no AM bits");
}

/* ---- bandwidth ------------------------------------------------------------ */

static void test_bandwidth(void)
{
    uint8_t code; uint32_t hz;
    struct { uint32_t req, rate, want; } c[] = {
        { 0, 2048000, 1536000 }, { 0, 1300000, 600000 }, { 0, 6000000, 6000000 },
        { 0, 12000000, 8000000 }, { 0, 5500000, 5000000 },
        { 250000, 2048000, 300000 }, { 200000, 2048000, 200000 }, { 8000000, 2048000, 8000000 },
        { 1, 2048000, 200000 },
    };
    for (size_t i = 0; i < sizeof c / sizeof c[0]; i++) {
        CHECK(msi_core_pick_bandwidth(c[i].req, c[i].rate, &code, &hz) == MSI_OK, "bw case %zu", i);
        CHECK(hz == c[i].want, "bw req %u rate %u -> %u, want %u", c[i].req, c[i].rate, hz, c[i].want);
    }
    CHECK(msi_core_pick_bandwidth(8000001, 0, &code, &hz) == MSI_ERR_ARG, "bw above 8 MHz rejected");

    uint32_t list[8];
    CHECK(msi_core_list_bandwidths(NULL, 0) == 8, "eight filters");
    CHECK(msi_core_list_bandwidths(list, 8) == 8 && list[0] == 200000 && list[7] == 8000000, "filter list ends");
    for (int i = 1; i < 8; i++) CHECK(list[i] > list[i - 1], "filter list ascending at %d", i);
    for (int i = 0; i < 8; i++) {
        CHECK(msi_core_pick_bandwidth(list[i], 0, &code, &hz) == MSI_OK && hz == list[i], "filter %u picks itself", list[i]);
    }
    uint32_t two[2] = { 0, 0 };
    CHECK(msi_core_list_bandwidths(two, 1) == 8 && two[0] == 200000 && two[1] == 0, "list respects max");
}

static void test_settle(void)
{
    CHECK(msi_core_settle_us(95800000, 95900000) == MSI_SETTLE_NEAR_US, "small hop");
    CHECK(msi_core_settle_us(72200000, 95800000) == MSI_SETTLE_FAR_US, "far hop within VHF");
    CHECK(msi_core_settle_us(95800000, 144200000) == MSI_SETTLE_BAND_US, "VHF to band 3");
    CHECK(msi_core_settle_us(143800000, 432200000) == MSI_SETTLE_BAND_US, "band 3 to bands 4/5");
    CHECK(msi_core_settle_us(300000000, 95800000) == MSI_SETTLE_BAND_US, "untunable source: assume the worst");
    CHECK(MSI_SETTLE_NEAR_US <= MSI_SETTLE_FAR_US && MSI_SETTLE_FAR_US <= MSI_SETTLE_BAND_US, "settle times ordered");
}

/* ---- gain ------------------------------------------------------------- */

static void test_gain(void)
{
    const uint64_t freqs[] = { 7000000, 100000000, 200000000, 600000000, 1500000000ULL };
    for (size_t fi = 0; fi < 5; fi++) {
        const msi_band_t *band = msi_core_band_for(freqs[fi]);
        int floor_gain = 102 - 59 - 19 - band->lna_db;      /* lowest the band can reach */
        int prev_total = -1;
        for (int g = -5; g <= 110; g++) {
            int l, m, b;
            msi_core_gain_split(g, band, &l, &m, &b);
            int want = g < floor_gain ? floor_gain : g > 102 ? 102 : g;
            int total = msi_core_gain_total(band, l, m, b);
            CHECK(total == want, "%llu Hz: gain %d -> lna %d mix %d bb %d = %d (want %d)",
                  (unsigned long long)freqs[fi], g, l, m, b, total, want);
            CHECK(b >= 0 && b <= 59, "baseband range at %d", g);
            CHECK(total >= prev_total, "gain monotonic at %d", g);
            prev_total = total;
        }
    }
    CHECK(msi_core_band_for(600000000)->lna_db == 7 && msi_core_band_for(1500000000ULL)->lna_db == 5, "measured LNA steps");
    const msi_band_t *vhf = msi_core_band_for(100000000), *am = msi_core_band_for(7000000);
    uint32_t r = msi_core_gain_reg(vhf, 1, 1, 30);
    CHECK((r & 0xf) == 1 && ((r >> 4) & 0x3f) == 30 && (r >> 12 & 1) && (r >> 13 & 1) && !((r >> 10) & 3),
          "VHF gain reg %06x", r);
    r = msi_core_gain_reg(am, 1, 0, 10);
    CHECK(((r >> 10) & 3) == 3 && !(r >> 13 & 1), "AM uses mix buffer, not LNA: %06x", r);
    r = msi_core_gain_reg(vhf, 0, 0, 99);
    CHECK(((r >> 4) & 0x3f) == 59, "baseband clamped to 59");
}

/* ---- unpacking --------------------------------------------------------- */

static void put_header(uint8_t *blk, uint32_t seq)
{
    memset(blk, 0, MSI_BLOCK_SIZE);
    blk[0] = (uint8_t)seq; blk[1] = (uint8_t)(seq >> 8); blk[2] = (uint8_t)(seq >> 16); blk[3] = (uint8_t)(seq >> 24);
}

/* A state that has finished warm-up and expects this sequence number next. */
static msi_seq_state_t warm(uint32_t next) { msi_seq_state_t s = { .next_seq = next, .have_seq = 1 }; return s; }

static uint32_t rng_state = 12345;
static int rnd(int lo, int hi) { rng_state = rng_state * 1103515245u + 12345u; return lo + (int)((rng_state >> 8) % (uint32_t)(hi - lo + 1)); }

static void test_unpack_8_12_14(void)
{
    uint8_t blk[MSI_BLOCK_SIZE];
    int16_t out[2 * 504], want[2 * 504];

    /* 8-bit */
    put_header(blk, 0);
    for (int i = 0; i < 1008; i++) { int v = rnd(-128, 127); blk[16 + i] = (uint8_t)(int8_t)v; want[i] = (int16_t)(v * 256); }
    blk[16] = 0x80; want[0] = -32768;           /* extremes */
    blk[17] = 0x7f; want[1] = 127 * 256;
    msi_seq_state_t st = warm(0);
    CHECK(msi_core_unpack_block(MSI_FMT_8BIT, &st, blk, out) == 504, "8-bit count");
    CHECK(memcmp(out, want, 1008 * 2) == 0, "8-bit values");

    /* 14-bit */
    put_header(blk, 0);
    for (int i = 0; i < 504; i++) {
        int v = rnd(-8192, 8191);
        if (i == 0) v = -8192;
        if (i == 1) v = 8191;
        uint16_t raw = (uint16_t)(v & 0x3fff) | (uint16_t)(rng_state & 0xc000);   /* junk in top bits */
        blk[16 + 2 * i] = (uint8_t)raw; blk[17 + 2 * i] = (uint8_t)(raw >> 8);
        want[i] = (int16_t)(v * 4);
    }
    st = warm(0);
    CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 252, "14-bit count");
    CHECK(memcmp(out, want, 504 * 2) == 0, "14-bit values (sign extension, top bits ignored)");

    /* 12-bit */
    put_header(blk, 0);
    for (int i = 0; i < 336; i++) {
        int iv = rnd(-2048, 2047), qv = rnd(-2048, 2047);
        if (i == 0) { iv = -2048; qv = 2047; }
        uint32_t ui = (uint32_t)iv & 0xfff, uq = (uint32_t)qv & 0xfff;
        blk[16 + 3 * i]     = (uint8_t)ui;
        blk[16 + 3 * i + 1] = (uint8_t)((ui >> 8) | (uq << 4));
        blk[16 + 3 * i + 2] = (uint8_t)(uq >> 4);
        want[2 * i] = (int16_t)(iv * 16);
        want[2 * i + 1] = (int16_t)(qv * 16);
    }
    st = warm(0);
    CHECK(msi_core_unpack_block(MSI_FMT_12BIT, &st, blk, out) == 336, "12-bit count");
    CHECK(memcmp(out, want, 672 * 2) == 0, "12-bit values");
}

static void test_unpack_10(void)
{
    uint8_t blk[MSI_BLOCK_SIZE];
    int16_t out[768], want[768];
    put_header(blk, 0);
    uint8_t *p = blk + 16;
    int k = 0;
    for (int c = 0; c < 6; c++) {
        uint32_t codes = 0;
        for (int g = 0; g < 16; g++) {
            unsigned code = (unsigned)rnd(0, 3);
            codes |= code << (2 * g);
            unsigned rshift = code == 0 ? 2 : code == 1 ? 1 : 0;
            for (int half = 0; half < 2; half++) {
                uint64_t bits = 0;
                for (int s = 0; s < 4; s++) {
                    int v = rnd(-512, 511);
                    bits |= (uint64_t)((unsigned)v & 0x3ff) << (10 * s);
                    want[k++] = (int16_t)((v * 64) >> rshift);
                }
                for (int b = 0; b < 5; b++) p[5 * half + b] = (uint8_t)(bits >> (8 * b));
            }
            p += 10;
        }
        p[0] = (uint8_t)codes; p[1] = (uint8_t)(codes >> 8); p[2] = (uint8_t)(codes >> 16); p[3] = (uint8_t)(codes >> 24);
        p += 4;
    }
    CHECK(p == blk + 16 + 984, "10-bit layout is 984 bytes");
    msi_seq_state_t st = warm(0);
    CHECK(msi_core_unpack_block(MSI_FMT_10BIT, &st, blk, out) == 384, "10-bit count");
    CHECK(memcmp(out, want, sizeof want) == 0, "10-bit values with scale codes");
}

static void test_sequence(void)
{
    uint8_t blk[MSI_BLOCK_SIZE];
    int16_t out[2 * 504];
    msi_seq_state_t st = { 0 };
    const uint32_t P = 252;

    put_header(blk, 5000000);   /* stale block from a previous run */
    CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 0, "stale block dropped");
    CHECK(st.stale_dropped == 1 && !st.have_seq, "stale counted, not synced");

    /* warm-up: first block plus MSI_WARMUP_BLOCKS contiguous blocks are held back */
    uint32_t seq = 254;
    put_header(blk, seq);
    CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 0, "first block held for warm-up");
    seq += P;
    put_header(blk, seq + 300000);      /* start-up glitch (macOS restart gap) */
    CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 0, "glitch during warm-up");
    seq += 300000;
    CHECK(st.lost == 0 && st.gaps == 0, "start-up glitch is not counted as loss");
    for (int i = 0; i < MSI_WARMUP_BLOCKS; i++) {
        seq += P;
        put_header(blk, seq);
        CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 0, "warm-up block %d held", i);
    }
    seq += P;
    put_header(blk, seq);
    CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 252, "delivery starts after warm-up");
    CHECK(st.startup_dropped == (uint64_t)MSI_WARMUP_BLOCKS + 2, "start-up blocks counted: %llu",
          (unsigned long long)st.startup_dropped);

    seq += P;
    put_header(blk, seq);
    msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out);
    CHECK(st.gaps == 0 && st.lost == 0, "contiguous blocks: no gap");

    seq += P + 1000;
    put_header(blk, seq);
    CHECK(msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out) == 252, "block after a gap still delivered");
    CHECK(st.gaps == 1 && st.lost == 1000, "gap of 1000 detected (gaps %llu lost %llu)",
          (unsigned long long)st.gaps, (unsigned long long)st.lost);

    put_header(blk, 10);        /* counter restarted */
    msi_core_unpack_block(MSI_FMT_14BIT, &st, blk, out);
    CHECK(st.resyncs == 1 && st.lost == 1000, "backwards jump is a resync, not a loss");

    msi_seq_state_t w = warm(0xfffffff0u);   /* 32-bit counter wrap */
    put_header(blk, 0xfffffff0u);
    msi_core_unpack_block(MSI_FMT_14BIT, &w, blk, out);
    put_header(blk, 0xfffffff0u + P);
    msi_core_unpack_block(MSI_FMT_14BIT, &w, blk, out);
    CHECK(w.gaps == 0 && w.resyncs == 0, "32-bit counter wrap is seamless");

    CHECK(msi_core_unpack_block(MSI_FMT_AUTO, &st, blk, out) == 0, "AUTO format unpacks nothing");
}

static void test_spurs(void)
{
    double f[8];
    CHECK(msi_core_reference_spurs(95.8e6, 2.048e6, FREF, f, 8) == 3 && f[0] == 96e6, "96 MHz in 95.8 +/- 1.024, plus the 2.048 MS/s pair");
    CHECK(fabs(f[1] - (95.8e6 - 576e3)) < 1 && fabs(f[2] - (95.8e6 + 576e3)) < 1, "2.048 MS/s tones at +/-576 kHz");
    CHECK(msi_core_reference_spurs(100e6, 2.4e6, FREF, f, 8) == 0, "none near 100 MHz at 2.4 MS/s");
    CHECK(msi_core_reference_spurs(700.1e6, 8.192e6, FREF, f, 8) == 2 && fabs(f[1] - (700.1e6 + 2304e3)) < 1, "8.192 MS/s tones at +/-2304 kHz");
    CHECK(msi_core_reference_spurs(100e6, 3.072e6, FREF, f, 8) == 0, "3.072 MS/s has no tone pair");
    CHECK(msi_core_reference_spurs(108e6, 60e6, FREF, f, 8) == 2 && f[0] == 96e6 && f[1] == 120e6, "78..138 MHz holds 96 and 120 (got %d)",
          msi_core_reference_spurs(108e6, 60e6, FREF, NULL, 0));
    CHECK(msi_core_reference_spurs(1e6, 2e6, FREF, f, 8) == 0, "no k=0 spur at DC");
    CHECK(msi_core_reference_spurs(100e6, 2.048e6 * (1 + 1.35e-6), FREF, NULL, 0) == 2, "ppm-corrected 2.048 MS/s still flagged");
    double fr = FREF * (1 + 10e-6);
    CHECK(msi_core_reference_spurs(96e6, 1e6, fr, f, 8) == 1 && fabs(f[0] - 4 * fr) < 1e-6, "ppm-shifted spur");
}

/* power of the DFT bin at normalised frequency f (cycles/sample) */
static double tone_power(const int16_t *v, size_t n, double f)
{
    double re = 0, im = 0;
    for (size_t k = 0; k < n; k++) {
        double c = cos(2 * M_PI * f * k), s = sin(2 * M_PI * f * k);
        re += v[2*k] * c + v[2*k+1] * s;
        im += v[2*k+1] * c - v[2*k] * s;
    }
    return re * re + im * im;
}

static void test_iq_correction(void)
{
    enum { N = 65536 };
    static int16_t v[2 * N];
    const double gain_err = 1.06, phase_err = 4.0 * M_PI / 180, f = 0.0731;
    unsigned seed = 1;
    for (size_t k = 0; k < N; k++) {
        double i = 4000 * cos(2 * M_PI * f * k), q = 4000 * sin(2 * M_PI * f * k);
        for (int r = 0; r < 2; r++) {   /* add white noise so the band is not a single tone */
            seed = seed * 1103515245u + 12345u; double nz = ((seed >> 8) & 0xffff) / 65536.0 - 0.5;
            if (r == 0) i += 3000 * nz; else q += 3000 * nz;
        }
        double qi = gain_err * (q * cos(phase_err) + i * sin(phase_err));
        v[2*k] = (int16_t)lrint(i + 300);           /* DC offset */
        v[2*k+1] = (int16_t)lrint(qi - 200);
    }
    double before = 10 * log10(tone_power(v, N, f) / tone_power(v, N, -f));
    msi_iq_sums_t sums = {0};
    msi_iq_corr_t c = {0};
    msi_core_iq_accumulate(&sums, v, N);
    msi_core_iq_update(&c, &sums, 0.8f);
    CHECK(c.valid, "IQ estimate valid");
    CHECK(fabs(c.mi - 300) < 30 && fabs(c.mq + 200) < 30, "DC estimate %.0f %.0f", c.mi, c.mq);
    msi_core_iq_apply(&c, v, N);
    double after = 10 * log10(tone_power(v, N, f) / tone_power(v, N, -f));
    CHECK(before < 32, "uncorrected image rejection %.1f dB", before);
    CHECK(after > 55, "corrected image rejection %.1f dB (was %.1f)", after, before);
    msi_iq_sums_t none = {0};
    msi_iq_corr_t c2 = {0};
    msi_core_iq_update(&c2, &none, 0.8f);
    CHECK(!c2.valid, "no data: no estimate");
    msi_core_iq_apply(&c2, v, N);                   /* invalid estimate is a no-op */
}

static void test_agc(void)
{
    CHECK(msi_core_agc_step(60, -20, -1, -30) == 54, "clipping drops 6 dB");
    CHECK(msi_core_agc_step(60, -22, -10, -30) == 56, "8 dB hot drops 4 dB");
    CHECK(msi_core_agc_step(60, -10, -4, -30) == 54, "very hot drop capped at 6 dB");
    CHECK(msi_core_agc_step(60, -45, -30, -30) == 66, "15 dB quiet raises 6 dB (capped)");
    CHECK(msi_core_agc_step(60, -37, -30, -30) == 64, "7 dB quiet raises 4 dB");
    CHECK(msi_core_agc_step(60, -45, -9, -30) == 63, "quiet but peaky: raise only to -6 dBFS peak");
    CHECK(msi_core_agc_step(60, -45, -5, -30) == 60, "quiet, peaks already high: hold");
    CHECK(msi_core_agc_step(60, -32, -15, -30) == 60, "inside dead band: hold");
    CHECK(msi_core_agc_step(1, -10, -1, -30) == 0, "floor at 0 dB");
    CHECK(msi_core_agc_step(102, -60, -40, -30) == 102, "ceiling at 102 dB");
    /* converges from both sides with a simple linear plant: level = gain - 90 */
    for (int start = 0; start <= 102; start += 51) {
        int g = start;
        for (int i = 0; i < 60; i++) { float lvl = (float)g - 90.0f; g = msi_core_agc_step(g, lvl, lvl + 10, -30); }
        float lvl = (float)g - 90.0f;
        CHECK(lvl > -34.5f && lvl < -25.5f, "AGC from %d settles to %.1f dBFS", start, lvl);
    }
}

/* The vectorised (NEON) paths must give exactly what the plain C loops give. */
static void test_simd_matches_scalar(void)
{
    enum { N = 8 * 97 + 5 };   /* not a multiple of the vector width: tail handled too */
    static int16_t v[2 * N], w[2 * N];
    unsigned x = 12345;
    for (int k = 0; k < 2 * N; k++) { x = x * 1103515245u + 12345u; v[k] = (int16_t)((int)(x >> 8) % 65535 - 32767); }
    msi_iq_sums_t s; memset(&s, 0, sizeof s);
    msi_core_iq_accumulate(&s, v, N);
    double si = 0, sq = 0, sii = 0, sqq = 0, siq = 0;
    for (int k = 0; k < N; k++) { double i = v[2*k], q = v[2*k+1]; si += i; sq += q; sii += i*i; sqq += q*q; siq += i*q; }
    CHECK(s.si == si && s.sq == sq && s.sii == sii && s.sqq == sqq && s.siq == siq, "iq sums exact");
    msi_iq_corr_t c = { .mi = 3.25f, .mq = -7.5f, .a = 1.07f, .b = -0.04f, .valid = 1 };
    memcpy(w, v, sizeof v);
    msi_core_iq_apply(&c, w, N);
    int worst = 0;
    for (int k = 0; k < N; k++) {
        float i = v[2*k] - c.mi, q = c.a * ((v[2*k+1] - c.mq) + c.b * i);
        long ri = lrintf(i), rq = lrintf(q);
        ri = ri > 32767 ? 32767 : ri < -32767 ? -32767 : ri;
        rq = rq > 32767 ? 32767 : rq < -32767 ? -32767 : rq;
        int d = abs((int)(w[2*k] - ri)) + abs((int)(w[2*k+1] - rq));
        if (d > worst) worst = d;
    }
    CHECK(worst <= 1, "iq apply matches scalar within 1 LSB (worst %d)", worst);
}

int main(void)
{
    test_simd_matches_scalar();
    test_agc();
    test_iq_correction();
    test_spurs();
    test_formats();
    test_adc();
    test_tuner();
    test_bandwidth();
    test_settle();
    test_gain();
    test_unpack_8_12_14();
    test_unpack_10();
    test_sequence();
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
