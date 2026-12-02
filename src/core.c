// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * Hardware-independent core. See docs/research/protocol.md for where each
 * constant comes from.
 */
#include "core.h"

#if defined(__ARM_NEON)
#include <arm_neon.h>
#endif

#include <math.h>

/* ------------------------------------------------------------------------- */
/* Formats                                                                    */

unsigned msi_core_pairs_per_block(msi_format_t f)
{
    switch (f) {
    case MSI_FMT_14BIT: return 252;
    case MSI_FMT_12BIT: return 336;
    case MSI_FMT_10BIT: return 384;
    case MSI_FMT_8BIT:  return 504;
    default:            return 0;
    }
}

msi_format_t msi_core_resolve_format(msi_format_t req, uint32_t rate)
{
    if (req != MSI_FMT_AUTO)
        return req;
    if (rate <= 6048000) return MSI_FMT_14BIT;
    if (rate <= 8064000) return MSI_FMT_12BIT;
    if (rate <= 9216000) return MSI_FMT_10BIT;
    return MSI_FMT_8BIT;
}

/* 3 blocks per 125 us microframe on the high-bandwidth isochronous endpoint */
uint32_t msi_core_format_max_rate(msi_format_t f)
{
    return msi_core_pairs_per_block(f) * 3U * 8000U;
}

/* ------------------------------------------------------------------------- */
/* MSi2500 ADC clock                                                          */

int msi_core_adc_regs(uint32_t rate, msi_format_t fmt, double fref, msi_adc_regs_t *o)
{
    uint32_t nibble;

    if (!o || rate < MSI_RATE_MIN || rate > MSI_RATE_MAX || fref <= 0)
        return MSI_ERR_ARG;

    switch (fmt) {
    case MSI_FMT_14BIT: o->reg7 = 0x000094; nibble = 0x1; break;
    case MSI_FMT_12BIT: o->reg7 = 0x000085; nibble = 0x5; break;
    case MSI_FMT_10BIT: o->reg7 = 0x0000a5; nibble = 0x9; break;
    case MSI_FMT_8BIT:  o->reg7 = 0x000c94; nibble = 0xd; break;
    default:            return MSI_ERR_ARG;
    }

    /* VCO = rate x div_out x 12 must reach 202 MHz; div_out in {4, 6, ..., 14} */
    unsigned div_out;
    double vco = 0;
    for (div_out = 4; div_out <= 14; div_out += 2) {
        vco = (double)rate * div_out * 12.0;
        if (vco >= 202e6)
            break;
    }
    if (div_out > 14)
        return MSI_ERR_ARG;

    const double cmp = 2.0 * fref;            /* comparison frequency, 48 MHz nominal */
    double nf = vco / cmp;
    uint32_t n = (uint32_t)floor(nf);
    uint32_t frac = (uint32_t)llround((nf - n) * 2097152.0);   /* 21-bit fraction */
    if (frac >= 2097152u) { frac -= 2097152u; n++; }
    if (n > 15)
        return MSI_ERR_ARG;

    o->reg3  = 0x3;                               /* [1:0]   enable */
    o->reg3 |= ((div_out / 2 - 1) & 0x7) << 2;    /* [4:2]   output divider */
    o->reg3 |= ((frac >> 20) & 0x1) << 7;         /* [7]     fraction MSB */
    o->reg3 |= (n & 0xf) << 8;                    /* [11:8]  integer N */
    o->reg3 |= nibble << 12;                      /* [15:12] format-linked (meaning open) */
    o->reg3 |= 1u << 16;                          /* [16]    always set */
    o->reg4  = frac & 0xfffff;                    /* [19:0]  fraction LSBs */

    o->actual_rate = (n + frac / 2097152.0) * cmp / (div_out * 12.0);
    return MSI_OK;
}

/* ------------------------------------------------------------------------- */
/* MSi001 tuner                                                               */

/* Band plan for MSi3101-style boards (reference design and common clones). */
static const msi_band_t bands[] = {
    /* upto              mode         div up reg8      LNA dB */
    {   12000000ULL, MSI_MODE_AM,  16, 1, 0x00f780, 24 },   /* AM path: not yet measured cleanly */
    {   30000000ULL, MSI_MODE_AM,  16, 1, 0x00ff80, 24 },
    {   50000000ULL, MSI_MODE_AM,  16, 1, 0x00f280, 24 },
    {  108000000ULL, MSI_MODE_VHF, 32, 0, 0x00f380, 24 },   /* measured 23-25 */
    {  MSI_GAP_LO,   MSI_MODE_B3,  16, 0, 0x00fa80, 24 },   /* measured 15-24 */
    /* MSI_GAP_LO..MSI_GAP_HI: unreachable, see msi_core_band_for() */
    {  960000000ULL, MSI_MODE_B45,  4, 0, 0x00f380,  7 },   /* measured 7-9 */
    { MSI_FREQ_MAX + 1, MSI_MODE_BL, 2, 0, 0x00fa80,  5 },   /* measured 1-5 */
};

const msi_band_t *msi_core_band_for(uint64_t f)
{
    if (f < MSI_FREQ_MIN || f > MSI_FREQ_MAX)
        return NULL;
    /*
     * The tuner's VCO locks only from about 1.66 to 4.0 GHz, and its LO
     * dividers are /16 (band 3) and /4 (bands 4/5), so 250-420 MHz cannot be
     * reached: measured with the receiver's own 24 MHz harmonics, research
     * log 2026-12-02. (Earlier versions accepted it and delivered noise.)
     */
    if (f >= MSI_GAP_LO && f < MSI_GAP_HI)
        return NULL;
    for (size_t i = 0; i < sizeof bands / sizeof bands[0]; i++)
        if (f < bands[i].upto)
            return &bands[i];
    return NULL;
}

static const struct { uint32_t hz; uint8_t code; } bw_table[] = {
    {  200000, 0 }, {  300000, 1 }, {  600000, 2 }, { 1536000, 3 },
    { 5000000, 4 }, { 6000000, 5 }, { 7000000, 6 }, { 8000000, 7 },
};
#define BW_COUNT (sizeof bw_table / sizeof bw_table[0])

/*
 * requested == 0: widest filter that fits inside the sample rate (anti-alias).
 * requested  > 0: narrowest filter at least as wide as requested.
 */
int msi_core_pick_bandwidth(uint32_t requested, uint32_t rate, uint8_t *code, uint32_t *hz)
{
    size_t best = 0;
    if (requested > bw_table[BW_COUNT - 1].hz)
        return MSI_ERR_ARG;
    for (size_t i = 0; i < BW_COUNT; i++) {
        if (requested) {
            best = i;
            if (bw_table[i].hz >= requested) break;
        } else if (bw_table[i].hz <= rate) {
            best = i;
        }
    }
    if (code) *code = bw_table[best].code;
    if (hz)   *hz   = bw_table[best].hz;
    return MSI_OK;
}

int msi_core_list_bandwidths(uint32_t *out, int max)
{
    for (int i = 0; i < (int)BW_COUNT && out && i < max; i++) out[i] = bw_table[i].hz;
    return (int)BW_COUNT;
}

/*
 * How long the tuner takes to settle after a retune, from the moment the
 * last register write completes (measured, research log 2026-12-02,
 * "retuning"). A jump within one band only moves the synthesizer; a change of
 * band also switches the LO divider and front end, and the VCO has further
 * to go.
 */
unsigned msi_core_settle_us(uint64_t from, uint64_t to)
{
    const msi_band_t *a = msi_core_band_for(from), *b = msi_core_band_for(to);
    if (!a || !b || a != b) return MSI_SETTLE_BAND_US;
    uint64_t jump = from > to ? from - to : to - from;
    return jump <= 2000000 ? MSI_SETTLE_NEAR_US : MSI_SETTLE_FAR_US;
}

int msi_core_tuner_regs(uint64_t freq, uint32_t bw_req, uint32_t rate, double fref, msi_tuner_regs_t *o)
{
    if (!o || fref <= 0)
        return MSI_ERR_ARG;
    const msi_band_t *b = msi_core_band_for(freq);
    if (!b)
        return MSI_ERR_ARG;
    if (msi_core_pick_bandwidth(bw_req, rate, &o->bw_code, &o->bw_hz) != MSI_OK)
        return MSI_ERR_ARG;

    /*
     * RF synthesizer: VCO = LO x lo_div, compared at 4 x Fref (96 MHz nominal).
     *   VCO / Fcmp = N + (frac + afc / 4096) / thresh
     * thresh is fixed; everything below one 'frac' step goes into the 12-bit
     * AFC field, giving sub-hertz resolution.
     */
    const double offset = b->upconvert ? 5.0 * fref : 0.0;
    const double cmp    = 4.0 * fref;
    const double unit   = (double)MSI_TUNER_THRESH * 4096.0;
    double vco = ((double)freq + offset) * b->lo_div;
    double nf  = vco / cmp;
    uint32_t n = (uint32_t)floor(nf);
    uint64_t x = (uint64_t)llround((nf - n) * unit);
    if (x >= (uint64_t)unit) { x -= (uint64_t)unit; n++; }
    if (n > 63)
        return MSI_ERR_ARG;
    uint32_t frac = (uint32_t)(x / 4096);
    uint32_t afc  = (uint32_t)(x % 4096);

    o->band = b;
    o->reg0  = 0x0;
    o->reg0 |= (uint32_t)b->mode << 4;
    if (b->upconvert)            o->reg0 |= 1u << 9;    /* up-convert mixer on */
    o->reg0 |= 1u << 10;                                 /* RF synthesizer on */
    if (b->mode == MSI_MODE_AM)  o->reg0 |= 1u << 11;   /* AM port 2 */
    o->reg0 |= 3u << 12;                                 /* zero IF */
    o->reg0 |= (uint32_t)o->bw_code << 14;
    o->reg0 |= 2u << 17;                                 /* 24 MHz crystal */

    o->reg5 = 0x5 | (MSI_TUNER_THRESH << 4) | (0x28u << 16);
    o->reg2 = 0x2 | (frac << 4) | (n << 16);
    o->reg3 = 0x3 | (afc << 4);

    o->actual_freq = (n + (double)x / unit) * cmp / b->lo_div - offset;
    return MSI_OK;
}

uint32_t msi_core_gain_reg(const msi_band_t *b, int lna_gr, int mixer_gr, int bb_gr)
{
    if (bb_gr < 0)  bb_gr = 0;
    if (bb_gr > 59) bb_gr = 59;
    uint32_t r = 0x1;
    r |= (uint32_t)bb_gr << 4;                                    /* baseband GR 0..59 dB */
    if (b && b->mode == MSI_MODE_AM)
        r |= (uint32_t)(lna_gr ? 0x3 : 0x0) << 10;                /* AM mix-buffer GR */
    r |= (uint32_t)(mixer_gr ? 1 : 0) << 12;                      /* mixer GR 19 dB */
    if (!b || b->mode != MSI_MODE_AM)
        r |= (uint32_t)(lna_gr ? 1 : 0) << 13;                    /* LNA GR 24 dB */
    r |= 4u << 14;                                                /* DC calibration mode */
    return r;
}

/* 0..102 dB total gain; reduction is spent on baseband first, then mixer, then LNA. */
void msi_core_gain_split(int gain, const msi_band_t *band, int *lna, int *mix, int *bb)
{
    int lna_db = band ? band->lna_db : 24;
    if (gain < 0)   gain = 0;
    if (gain > 102) gain = 102;
    int gr = 102 - gain, l = 0, m = 0;
    if (gr > 59) { m = 1; gr -= 19; }
    if (gr > 59) { l = 1; gr -= lna_db; }
    if (gr > 59) gr = 59;
    *lna = l; *mix = m; *bb = gr;
}

int msi_core_gain_total(const msi_band_t *band, int lna, int mix, int bb)
{
    return 102 - bb - 19 * (mix ? 1 : 0) - (band ? band->lna_db : 24) * (lna ? 1 : 0);
}

int msi_core_reference_spurs(double center, double rate, double fref, double *out, int max)
{
    if (rate <= 0 || fref <= 0) return 0;
    double lo = center - rate / 2, hi = center + rate / 2;
    int n = 0;
    for (long k = (long)ceil(lo / fref); (double)k * fref <= hi; k++) {
        if (k < 1) continue;
        if (out && n < max) out[n] = (double)k * fref;
        n++;
    }
    /*
     * Sample rates that are multiples of 2.048 MS/s also carry a pair of
     * digital tones at centre +/- 9/32 x rate (-49 dBFS at 2.048 MS/s even
     * with the RF gain off; research log 2026-12-02). Other rates measured
     * stay below -86 dBFS.
     */
    double m = rate / 2048000.0;
    if (m > 0.5 && fabs(m - floor(m + 0.5)) < 1e-4) {
        for (int sgn = -1; sgn <= 1; sgn += 2) {
            if (out && n < max) out[n] = center + sgn * rate * 9.0 / 32.0;
            n++;
        }
    }
    return n;
}

int msi_core_agc_step(int gain, float rms, float peak, float target)
{
    int g = gain;
    if (peak > -3.0f) {
        g -= 6;
    } else if (rms > target + 4.0f) {
        int step = (int)((rms - target) / 2.0f + 0.5f);
        g -= step < 1 ? 1 : step > 6 ? 6 : step;
    } else if (rms < target - 4.0f) {
        /* raise by half the shortfall (1..6 dB), but never push peaks past -6 dBFS */
        int step = (int)((target - rms) / 2.0f + 0.5f);
        step = step < 1 ? 1 : step > 6 ? 6 : step;
        if (peak + (float)step > -6.0f) step = (int)(-6.0f - peak);
        if (step > 0) g += step;
    }
    if (g < 0) g = 0;
    if (g > 102) g = 102;
    return g;
}

/*
 * Hot paths (every sample at up to 12 MS/s). Sums are kept in 64-bit integers,
 * which are exact and let the compiler and NEON work on many samples at once;
 * a double accumulator would force one long dependent chain.
 */
void msi_core_iq_accumulate(msi_iq_sums_t *s, const int16_t *v, size_t n)
{
    int64_t si = 0, sq = 0, sii = 0, sqq = 0, siq = 0;
    size_t k = 0;
#if defined(__ARM_NEON)
    int64x2_t asi = vdupq_n_s64(0), asq = asi, aii = asi, aqq = asi, aiq = asi;
    for (; k + 8 <= n; k += 8) {
        int16x8x2_t x = vld2q_s16(v + 2 * k);            /* val[0] = 8 x I, val[1] = 8 x Q */
        int16x8_t i = x.val[0], q = x.val[1];
        asi = vpadalq_s32(asi, vpaddlq_s16(i));
        asq = vpadalq_s32(asq, vpaddlq_s16(q));
        int16x4_t il = vget_low_s16(i), ih = vget_high_s16(i), ql = vget_low_s16(q), qh = vget_high_s16(q);
        aii = vpadalq_s32(aii, vmull_s16(il, il)); aii = vpadalq_s32(aii, vmull_s16(ih, ih));
        aqq = vpadalq_s32(aqq, vmull_s16(ql, ql)); aqq = vpadalq_s32(aqq, vmull_s16(qh, qh));
        aiq = vpadalq_s32(aiq, vmull_s16(il, ql)); aiq = vpadalq_s32(aiq, vmull_s16(ih, qh));
    }
    si = vaddvq_s64(asi); sq = vaddvq_s64(asq); sii = vaddvq_s64(aii); sqq = vaddvq_s64(aqq); siq = vaddvq_s64(aiq);
#endif
    for (; k < n; k++) {
        int64_t i = v[2 * k], q = v[2 * k + 1];
        si += i; sq += q; sii += i * i; sqq += q * q; siq += i * q;
    }
    s->n += (double)n; s->si += (double)si; s->sq += (double)sq;
    s->sii += (double)sii; s->sqq += (double)sqq; s->siq += (double)siq;
}

void msi_core_iq_update(msi_iq_corr_t *c, const msi_iq_sums_t *s, float smoothing)
{
    if (s->n < 1000) return;
    double mi = s->si / s->n, mq = s->sq / s->n;
    double cii = s->sii / s->n - mi * mi, cqq = s->sqq / s->n - mq * mq, ciq = s->siq / s->n - mi * mq;
    if (cii < 1.0 || cqq < 1.0) return;                  /* no signal to measure */
    double b = -ciq / cii;
    double resid = cqq - ciq * ciq / cii;
    if (resid <= 0) return;
    double a = sqrt(cii / resid);
    if (a < 0.5 || a > 2.0 || fabs(b) > 0.5) return;      /* implausible: leave the estimate alone */
    float w = c->valid ? smoothing : 0.0f;
    c->mi = w * c->mi + (1 - w) * (float)mi;
    c->mq = w * c->mq + (1 - w) * (float)mq;
    c->a  = w * c->a  + (1 - w) * (float)a;
    c->b  = w * c->b  + (1 - w) * (float)b;
    c->valid = 1;
}

static inline int16_t clamp16(float x)
{
    return x > 32767.0f ? 32767 : x < -32767.0f ? -32767 : (int16_t)lrintf(x);
}

void msi_core_iq_apply(const msi_iq_corr_t *c, int16_t *v, size_t n)
{
    if (!c->valid) return;
    const float mi = c->mi, mq = c->mq, a = c->a, b = c->b;
    size_t k = 0;
#if defined(__ARM_NEON)
    const float32x4_t vmi = vdupq_n_f32(mi), vmq = vdupq_n_f32(mq), va = vdupq_n_f32(a), vb = vdupq_n_f32(b);
    const int32x4_t lo = vdupq_n_s32(-32767), hi = vdupq_n_s32(32767);
    for (; k + 8 <= n; k += 8) {
        int16x8x2_t x = vld2q_s16(v + 2 * k);
        float32x4_t i0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(x.val[0]))), vmi);
        float32x4_t i1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(x.val[0]))), vmi);
        float32x4_t q0 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_low_s16(x.val[1]))), vmq);
        float32x4_t q1 = vsubq_f32(vcvtq_f32_s32(vmovl_s16(vget_high_s16(x.val[1]))), vmq);
        q0 = vmulq_f32(va, vfmaq_f32(q0, vb, i0));
        q1 = vmulq_f32(va, vfmaq_f32(q1, vb, i1));
        #define NARROW(f) vmovn_s32(vminq_s32(vmaxq_s32(vcvtnq_s32_f32(f), lo), hi))
        x.val[0] = vcombine_s16(NARROW(i0), NARROW(i1));
        x.val[1] = vcombine_s16(NARROW(q0), NARROW(q1));
        #undef NARROW
        vst2q_s16(v + 2 * k, x);
    }
#endif
    for (; k < n; k++) {
        float i = v[2 * k] - mi, q = v[2 * k + 1] - mq;
        v[2 * k]     = clamp16(i);
        v[2 * k + 1] = clamp16(a * (q + b * i));
    }
}

/* ------------------------------------------------------------------------- */
/* Sample unpacking                                                           */

static inline uint32_t le32(const uint8_t *p)
{
    return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

size_t msi_core_unpack_block(msi_format_t fmt, msi_seq_state_t *st, const uint8_t *blk, int16_t *out)
{
    unsigned pairs = msi_core_pairs_per_block(fmt);
    if (!pairs)
        return 0;

    uint32_t seq = le32(blk);

    /* Blocks still queued from a previous run carry a large count: drop them. */
    if (!st->have_seq && seq > MSI_STALE_SEQ) {
        st->stale_dropped++;
        return 0;
    }
    if (!st->have_seq) {
        /* first block of a run: start the warm-up count */
        st->have_seq = 1;
        st->warmup = MSI_WARMUP_BLOCKS;
        st->next_seq = seq + pairs;
        st->startup_dropped++;
        return 0;
    }
    if (st->warmup > 0) {
        if (seq != st->next_seq) st->warmup = MSI_WARMUP_BLOCKS;   /* start-up glitch: begin again */
        else                     st->warmup--;
        st->next_seq = seq + pairs;
        st->startup_dropped++;
        return 0;
    }
    if (seq != st->next_seq) {
        int32_t diff = (int32_t)(seq - st->next_seq);
        if (diff > 0) { st->lost += (uint64_t)diff; st->gaps++; }
        else          { st->resyncs++; }
    }
    st->next_seq = seq + pairs;

    const uint8_t *p = blk + MSI_BLOCK_HEADER;
    size_t k = 0;

    switch (fmt) {
    case MSI_FMT_8BIT:
        for (unsigned i = 0; i < 2 * pairs; i++)
            out[k++] = (int16_t)((int8_t)p[i] * 256);
        break;

    case MSI_FMT_14BIT:   /* 14-bit two's complement, low bits of a LE 16-bit word */
        for (unsigned i = 0; i < 2 * pairs; i++, p += 2)
            out[k++] = (int16_t)(uint16_t)((uint16_t)(p[0] | p[1] << 8) << 2);
        break;

    case MSI_FMT_12BIT:   /* I, Q as 2 x 12 bits in 3 bytes, I in the low bits */
        for (unsigned i = 0; i < pairs; i++, p += 3) {
            out[k++] = (int16_t)(uint16_t)((uint16_t)(p[0] | (p[1] & 0x0f) << 8) << 4);
            out[k++] = (int16_t)(uint16_t)((uint16_t)((p[1] >> 4) | p[2] << 4) << 4);
        }
        break;

    case MSI_FMT_10BIT:
        /*
         * 6 chunks of 16 groups x 10 bytes (8 x 10-bit values each), then a
         * 32-bit word of 2-bit scale codes, one per group. Code 0: >>2,
         * code 1: >>1, codes 2/3: unscaled (relative to a 16-bit placement).
         */
        for (int c = 0; c < 6; c++) {
            uint32_t codes = le32(p + 160);
            for (int g = 0; g < 16; g++, p += 10) {
                unsigned code = (codes >> (2 * g)) & 0x3;
                unsigned rshift = code == 0 ? 2 : code == 1 ? 1 : 0;
                for (int half = 0; half < 2; half++) {
                    uint64_t bits = 0;
                    for (int b = 0; b < 5; b++)
                        bits |= (uint64_t)p[5 * half + b] << (8 * b);
                    for (int s = 0; s < 4; s++) {
                        int16_t v = (int16_t)(uint16_t)(((bits >> (10 * s)) & 0x3ff) << 6);
                        out[k++] = (int16_t)(v >> rshift);
                    }
                }
            }
            p += 4;
        }
        break;

    default:
        return 0;
    }
    return k / 2;
}
