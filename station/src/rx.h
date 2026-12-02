/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Receivers. The station talks to hardware only through this table, so other
 * receivers can be added next to the msi2500:
 *
 *   msi2500  this repository's driver (SDRplay RSP1, MSI.SDR clones)
 *   rtlsdr   RTL2832U dongles through librtlsdr, loaded at run time (no build dependency)
 *   sim      a built-in simulator with known transmitters, for tests and demos
 *
 * Samples from every receiver go into one ring as interleaved int16 I/Q (full
 * scale +/-32767); the radio thread reads them as float.
 */
#ifndef STATION_RX_H
#define STATION_RX_H

#include <stddef.h>
#include <stdint.h>

typedef struct {
    const char *id;            /* "msi2500" */
    const char *label;         /* shown to people */
    const char *hardware;      /* for the Atlas summary */
    /* scanning: sample rate, FFT size and frames averaged per hop */
    double scan_rate;
    int    fft, averages;
    double light_rate;         /* lighter scanning for small computers (0 = same) */
    double adsb_rate;          /* 6e6 native; anything else is resampled to 6 MS/s */
    int    gain_max;           /* dB */

    int      (*count)(void);                 /* receivers attached */
    int      (*open)(char *err, size_t errlen);
    void     (*close)(void);
    int      (*start)(double rate);          /* 0 = ok */
    void     (*stop)(void);
    /* Retune. When it returns, samples still to come from the old frequency or
       from the tuner settling are dropped before they reach the ring. */
    void     (*tune)(double hz);
    void     (*gain)(int db);
    void     (*agc)(int on);
    void     (*ppm)(double ppm);
    int      (*ok)(void);                    /* 0 once unplugged or failed */
    void     (*level)(float *rms, float *peak);
    uint64_t (*lost)(void);
    int      (*supported)(double hz);
} rx_backend;

extern const rx_backend RX_MSI, RX_RTL, RX_SIM;

/* "auto" picks the first kind with a receiver attached (msi2500, then rtlsdr). */
const rx_backend *rx_find(const char *id);
const rx_backend *rx_auto(void);

/* ring */
void   rx_ring_init(void);
void   rx_push_i16(const int16_t *iq, size_t n);       /* n complex samples */
void   rx_push_u8(const uint8_t *iq, size_t n);        /* RTL-SDR: offset binary */
void   rx_skip(size_t n);                              /* drop the next n complex samples pushed */
void   rx_discard(void);                               /* drop everything buffered */
int    rx_read(float *out, size_t n, double timeout_s);/* exactly n complex samples, or 0 */
extern volatile int rx_running;

#endif
