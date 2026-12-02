// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * Hardware-independent core: register maths and sample unpacking.
 *
 * Everything here is pure (no USB, no globals) so it can be unit tested
 * without a device. The USB layer in msi2500.c calls into these functions.
 */
#ifndef MSI2500_CORE_H
#define MSI2500_CORE_H

#include <stddef.h>
#include <stdint.h>

#include "msi2500.h"

#define MSI_BLOCK_SIZE    1024
#define MSI_BLOCK_HEADER  16
#define MSI_F_REF_NOMINAL 24000000.0
#define MSI_RATE_MIN      1300000U
#define MSI_RATE_MAX      12096000U
#define MSI_FREQ_MIN      100000ULL
#define MSI_FREQ_MAX      2000000000ULL
#define MSI_STALE_SEQ     1000000U   /* first sample count after START is far below this */

/* MSi001 band modes (tuner register 0, bits 4..8) */
enum { MSI_MODE_AM = 0x01, MSI_MODE_VHF = 0x02, MSI_MODE_B3 = 0x04, MSI_MODE_B45 = 0x08, MSI_MODE_BL = 0x10 };

typedef struct {
    uint64_t upto;       /* band applies while freq < upto */
    uint8_t  mode;
    uint8_t  lo_div;
    uint8_t  upconvert;  /* AM path: mixed up by 5 x Fref first */
    uint32_t reg8;       /* MSi2500 GPIO word for front-end switches */
} msi_band_t;

/* ---- format ------------------------------------------------------------- */
unsigned     msi_core_pairs_per_block(msi_format_t f);
msi_format_t msi_core_resolve_format(msi_format_t req, uint32_t rate);
uint32_t     msi_core_format_max_rate(msi_format_t f);

/* ---- MSi2500 ADC clock --------------------------------------------------- */
typedef struct {
    uint32_t reg3, reg4, reg7;
    double   actual_rate;    /* what the programmed synthesizer produces, given fref */
} msi_adc_regs_t;

/* fref: true reference frequency the synthesizer will see (ppm-corrected). */
int msi_core_adc_regs(uint32_t rate, msi_format_t fmt, double fref, msi_adc_regs_t *out);

/* ---- MSi001 tuner -------------------------------------------------------- */
typedef struct {
    const msi_band_t *band;
    uint32_t reg0, reg2, reg3, reg5;   /* tuner words, register address in bits [3:0] */
    uint8_t  bw_code;
    uint32_t bw_hz;
    double   actual_freq;              /* resulting LO-referred RF frequency, given fref */
} msi_tuner_regs_t;

#define MSI_TUNER_THRESH 3000U

const msi_band_t *msi_core_band_for(uint64_t freq);
int  msi_core_pick_bandwidth(uint32_t requested, uint32_t rate, uint8_t *code, uint32_t *hz);
int  msi_core_tuner_regs(uint64_t freq, uint32_t bw_req, uint32_t rate, double fref, msi_tuner_regs_t *out);
uint32_t msi_core_gain_reg(const msi_band_t *band, int lna_gr, int mixer_gr, int bb_gr);
void msi_core_gain_split(int gain_db, int *lna_gr, int *mixer_gr, int *bb_gr);

/*
 * Harmonics of the 24 MHz reference that fall inside [center - rate/2,
 * center + rate/2]. The receiver leaks them into its own front end
 * (docs/research/log.md); applications can notch them. Returns the count
 * found, filling up to max entries.
 */
int msi_core_reference_spurs(double center, double rate, double fref, double *out, int max);

/* ---- automatic gain ---------------------------------------------------- */
/*
 * One AGC decision, made every few hundred milliseconds from the signal level
 * measured at the ADC. Returns the new total gain (0..102 dB). The rules:
 *   - peak above -3 dBFS (about to clip): drop 6 dB at once
 *   - average more than 4 dB above target: drop by half the excess (max 6 dB)
 *   - average more than 4 dB below target: raise by half the shortfall
 *     (max 6 dB), as far as the peaks allow without passing -6 dBFS
 * The 8 dB dead band stops it hunting on normal programme level changes.
 */
int msi_core_agc_step(int gain, float rms_dbfs, float peak_dbfs, float target_dbfs);

/* ---- stream -------------------------------------------------------------- */
/*
 * Blocks that must arrive back to back before samples are delivered. The
 * first fraction of a second after START can contain a discontinuity (stale
 * FIFO data, and on macOS a gap the length of the isochronous queue when a
 * handle is restarted); holding delivery until the counter runs contiguously
 * means callers never see a jump at the beginning of a stream.
 */
#define MSI_WARMUP_BLOCKS 32

typedef struct {
    uint32_t next_seq;
    int      have_seq;
    int      warmup;            /* contiguous blocks still required before delivery */
    uint64_t lost, gaps, resyncs, stale_dropped, startup_dropped;
} msi_seq_state_t;

/*
 * Unpack one 1024-byte block into interleaved int16 I/Q.
 * Returns the number of complex samples written (0 if the block was dropped
 * as stale or during warm-up). out must hold 2 * pairs_per_block values.
 * A zero-initialised state starts in warm-up.
 */
size_t msi_core_unpack_block(msi_format_t fmt, msi_seq_state_t *st,
                             const uint8_t *blk, int16_t *out);

#endif /* MSI2500_CORE_H */
