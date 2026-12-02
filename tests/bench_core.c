// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/* Throughput of the per-sample hot paths, in nanoseconds per complex sample. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "../src/core.h"

static double now(void) { struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t); return t.tv_sec + t.tv_nsec * 1e-9; }

int main(void)
{
    enum { N = 1 << 20, REPS = 200 };
    int16_t *v = malloc(N * 4), *w = malloc(N * 4);
    for (int k = 0; k < 2 * N; k++) v[k] = (int16_t)((rand() % 20000) - 10000);
    msi_iq_sums_t s; memset(&s, 0, sizeof s);
    double t0 = now();
    for (int r = 0; r < REPS; r++) msi_core_iq_accumulate(&s, v, N);
    double t1 = now();
    msi_iq_corr_t c = { .mi = 3.5f, .mq = -2.0f, .a = 1.02f, .b = 0.03f, .valid = 1 };
    for (int r = 0; r < REPS; r++) { memcpy(w, v, N * 4); msi_core_iq_apply(&c, w, N); }
    double t2 = now();
    for (int r = 0; r < REPS; r++) memcpy(w, v, N * 4);
    double t3 = now();
    /* unpack: 8-bit and 12-bit blocks */
    uint8_t blk[MSI_BLOCK_SIZE]; for (int i = 0; i < MSI_BLOCK_SIZE; i++) blk[i] = (uint8_t)rand();
    int16_t out[2048];
    msi_seq_state_t st; double tu[2]; msi_format_t f[2] = { MSI_FMT_8BIT, MSI_FMT_12BIT };
    for (int j = 0; j < 2; j++) {
        unsigned pairs = msi_core_pairs_per_block(f[j]); long total = 0;
        double a = now();
        for (int r = 0; r < 200000; r++) {
            memset(&st, 0, sizeof st); st.have_seq = 1; st.next_seq = r * pairs;
            blk[0] = (uint8_t)(r * pairs); blk[1] = (uint8_t)((r * pairs) >> 8); blk[2] = (uint8_t)((r * pairs) >> 16); blk[3] = (uint8_t)((r * pairs) >> 24);
            total += (long)msi_core_unpack_block(f[j], &st, blk, out);
        }
        tu[j] = (now() - a) * 1e9 / (double)total;
    }
    printf("iq_accumulate  %.3f ns/sample\n", (t1 - t0) * 1e9 / ((double)N * REPS));
    printf("iq_apply       %.3f ns/sample\n", ((t2 - t1) - (t3 - t2)) * 1e9 / ((double)N * REPS));
    printf("unpack 8-bit   %.3f ns/sample\nunpack 12-bit  %.3f ns/sample\n", tu[0], tu[1]);
    printf("(sums %.0f %.0f %.0f)\n", s.sii / s.n, s.sqq / s.n, s.siq / s.n);
    return 0;
}
