// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * libmsi2500: USB layer.
 *
 * Register maths and sample unpacking live in core.c (pure, unit tested).
 * This file owns the libusb handle, the streaming thread, the stall watchdog
 * and recovery, and the public API. Protocol notes: docs/research/protocol.md.
 */
#include "msi2500.h"
#include "core.h"

#include <libusb.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#if defined(__APPLE__)
#include <pthread/qos.h>
#include <mach/mach.h>
#include <mach/thread_policy.h>
#include <mach/mach_time.h>
#elif defined(__linux__)
#include <sched.h>
#endif

#define MSI_VID 0x1df7
#define MSI_PID 0x2500

/* Vendor requests: host-to-device, vendor type, device recipient, no data stage */
#define REQ_WRITE_REG    0x41
#define REQ_START_STREAM 0x43
#define REQ_STOP_STREAM  0x45
#define REQTYPE_OUT      0x40   /* host-to-device | vendor | device */
#define CTRL_TIMEOUT_MS  1000

#define EP_RX            0x81
#define ISO_PACKETS_DEF  16     /* microframes per transfer: 2 ms (a dropped transfer costs less) */
#define NUM_XFERS_DEF    128    /* 256 ms in flight: macOS needs deep queues */
#define NUM_TRANSFERS    256    /* array capacity */
#define BULK_XFER_SIZE   (16 * MSI_BLOCK_SIZE)
#define XFER_TIMEOUT_MS  1000

#define DEFAULT_WATCHDOG_MS     1000
#define DEFAULT_MAX_RESTARTS    5
#define DRAIN_TIMEOUT_MS        2000

struct msi_dev {
    libusb_context       *ctx;
    libusb_device_handle *h;
    msi_device_info_t     info;
    pthread_mutex_t       lock;          /* configuration and control transfers */

    /* configuration (under lock) */
    uint32_t     rate;
    msi_format_t fmt_req, fmt;
    uint64_t     freq;
    uint32_t     bw_req, bw;
    int          lna_gr, mixer_gr, bb_gr;
    int          gain_req;           /* total gain asked for, re-split per band; -1 after msi_set_gain_reduction */
    double       ppm;
    msi_xfer_t   xfer_mode;
    double       actual_rate, actual_freq;

    /* research hooks, read once at open */
    long         reg8_override;          /* -1 = none */
    int          alt_override;           /* -1 = none */
    const char  *extra_regs;
    int          debug;

    /* streaming */
    pthread_t                thread;
    int                      thread_running;
    _Atomic int              state;
    atomic_int               stop_req;
    atomic_int               draining;       /* callbacks must not resubmit */
    atomic_int               accepting;      /* data before START is stale */
    atomic_int               device_lost;
    atomic_int               got_data;
    atomic_int               active;
    _Atomic uint64_t         last_data_ms;
    struct libusb_transfer  *xfers[NUM_TRANSFERS];
    uint8_t                 *bufs[NUM_TRANSFERS];
    size_t                   xfer_len;
    int                      iso_pkt;
    int16_t                 *out;
    uint8_t                  carry[MSI_BLOCK_SIZE];
    size_t                   carry_len;
    msi_seq_state_t          seq;
    msi_rx_cb                cb;
    void                    *cb_ctx;

    /* watchdog */
    unsigned                 wd_timeout_ms, wd_max_restarts, wd_consecutive;

    /* level metering and automatic gain (USB thread) */
    double                   lvl_sumsq, lvl_sum_i, lvl_sum_q;
    uint64_t                 lvl_count;
    int                      lvl_peak;
    uint64_t                 lvl_window_start;
    _Atomic float            lvl_rms_db, lvl_peak_db;
    atomic_int               agc_on;
    atomic_int               iqc_on;
    msi_iq_sums_t            iqc_sums;     /* USB thread only */
    msi_iq_corr_t            iqc;
    double                   agc_target;
    int                      iso_packets, num_xfers;
    int                      rt_policy;

    /* settle hold (msi_set_settle_hold) */
    atomic_int               hold_on;
    unsigned                 hold_us;        /* 0 = measured default for the jump */
    _Atomic uint64_t         hold_until_ns;  /* 0: not holding; UINT64_MAX: retune in progress */
    atomic_int               in_deliver;
    _Atomic uint64_t         st_held, st_retunes;

    /* when each block was captured, from the device's sample counter (USB thread) */
    uint64_t                 xfer_ns;        /* completion time of the transfer being delivered */
    uint64_t                 cap_last_ns;
    double                   cap_off;        /* host minus device time, lower envelope (s) */
    int                      cap_valid;
    uint32_t                 cap_seq_last;
    uint64_t                 cap_seq_hi;

    /* what the tuner holds now, so a retune writes only what changed */
    int                      tc_valid;
    uint32_t                 tc_reg8, tc_reg0;
    const msi_band_t        *tc_band;

    /* events */
    msi_event_cb             ev_cb;
    void                    *ev_ctx;

    /* stats */
    _Atomic uint64_t st_samples, st_usb_err, st_stalls, st_restarts;
    _Atomic uint64_t st_lost, st_gaps, st_resyncs, st_stale, st_startup;  /* mirrored from seq */
};

/* ------------------------------------------------------------------------- */
/* Utilities                                                                  */

static uint64_t now_ms(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000u + (uint64_t)ts.tv_nsec / 1000000u;
}

static uint64_t now_ns(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000u + (uint64_t)ts.tv_nsec;
}

static void dbg(const msi_dev *d, int level, const char *fmt, ...)
{
    if (!d || d->debug < level) return;
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "[msi2500] ");
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
}

static int map_usb_err(int r)
{
    switch (r) {
    case LIBUSB_SUCCESS:             return MSI_OK;
    case LIBUSB_ERROR_NO_DEVICE:     return MSI_ERR_NO_DEVICE;
    case LIBUSB_ERROR_ACCESS:
    case LIBUSB_ERROR_BUSY:          return MSI_ERR_ACCESS;
    case LIBUSB_ERROR_NOT_FOUND:     return MSI_ERR_NOT_FOUND;
    case LIBUSB_ERROR_NO_MEM:        return MSI_ERR_NOMEM;
    case LIBUSB_ERROR_NOT_SUPPORTED: return MSI_ERR_UNSUPPORTED;
    default:                         return r < 0 ? MSI_ERR_USB : MSI_OK;
    }
}

static double fref(const msi_dev *d)
{
    return MSI_F_REF_NOMINAL * (1.0 + d->ppm * 1e-6);
}

static void set_state(msi_dev *d, msi_state_t s) { atomic_store(&d->state, (int)s); }

static void fire(msi_dev *d, msi_event_t e)
{
    static const char *names[] = { "", "stall", "recovered", "failed", "disconnected" };
    dbg(d, 1, "event: %s", names[e]);
    if (d->ev_cb) d->ev_cb(d, e, d->ev_ctx);
}

/* ------------------------------------------------------------------------- */
/* Register access                                                            */

static int wreg(msi_dev *d, uint8_t addr, uint32_t val)
{
    uint16_t wValue = (uint16_t)(addr | ((val & 0xff) << 8));
    uint16_t wIndex = (uint16_t)((val >> 8) & 0xffff);
    int r = libusb_control_transfer(d->h, REQTYPE_OUT, REQ_WRITE_REG, wValue, wIndex,
                                    NULL, 0, CTRL_TIMEOUT_MS);
    if (r < 0) {
        dbg(d, 1, "write reg %02x=%06x failed: %s", addr, val, libusb_error_name(r));
        if (r == LIBUSB_ERROR_NO_DEVICE) atomic_store(&d->device_lost, 1);
        return map_usb_err(r);
    }
    return MSI_OK;
}

static int tuner_write(msi_dev *d, uint32_t word) { return wreg(d, 0x09, word & 0xffffff); }

static int vendor_cmd(msi_dev *d, uint8_t req)
{
    int r = libusb_control_transfer(d->h, REQTYPE_OUT, req, 0, 0, NULL, 0, CTRL_TIMEOUT_MS);
    if (r == LIBUSB_ERROR_NO_DEVICE) atomic_store(&d->device_lost, 1);
    return r < 0 ? map_usb_err(r) : MSI_OK;
}

#define TRY(x) do { int _r = (x); if (_r) return _r; } while (0)

static int apply_adc(msi_dev *d)
{
    msi_adc_regs_t a;
    TRY(msi_core_adc_regs(d->rate, d->fmt, fref(d), &a));
    TRY(wreg(d, 0x08, 0x006080));
    TRY(wreg(d, 0x05, 0x00000c));
    TRY(wreg(d, 0x00, 0x000200));
    TRY(wreg(d, 0x02, 0x004801));
    TRY(wreg(d, 0x08, 0x00f380));
    TRY(wreg(d, 0x07, a.reg7));
    TRY(wreg(d, 0x04, a.reg4));
    TRY(wreg(d, 0x03, a.reg3));
    d->actual_rate = a.actual_rate;

    for (const char *p = d->extra_regs; p && *p; ) {     /* research hook */
        unsigned ad, v;
        if (sscanf(p, "%x:%x", &ad, &v) == 2) TRY(wreg(d, (uint8_t)ad, v));
        p = strchr(p, ',');
        if (p) p++;
    }
    return MSI_OK;
}

static int apply_gain(msi_dev *d, const msi_band_t *b)
{
    if (d->gain_req >= 0) msi_core_gain_split(d->gain_req, b, &d->lna_gr, &d->mixer_gr, &d->bb_gr);
    TRY(tuner_write(d, msi_core_gain_reg(b, d->lna_gr, d->mixer_gr, d->bb_gr)));
    TRY(tuner_write(d, 0x6 | (63u << 4) | (4095u << 10)));   /* DC tracking parameters */
    return MSI_OK;
}

/*
 * Program the tuner for d->freq. A retune within the same band changes only
 * the synthesizer words (reg3, reg5, reg2 between the two strobes): the
 * front-end switches, mode/filter word and gain are written only when they
 * differ from what the tuner already holds. That cuts a retune from nine
 * control transfers to five (research log 2026-12-02, "retuning").
 */
static int apply_tuner(msi_dev *d)
{
    msi_tuner_regs_t t;
    TRY(msi_core_tuner_regs(d->freq, d->bw_req, d->rate, fref(d), &t));
    uint32_t reg8 = d->reg8_override >= 0 ? (uint32_t)d->reg8_override : t.band->reg8;
    {   /* research hook: MSI_IF_MODE=0..3 overrides reg0[13:12] (3 = zero IF) */
        const char *e = getenv("MSI_IF_MODE");
        if (e) t.reg0 = (t.reg0 & ~(3u << 12)) | ((uint32_t)(atoi(e) & 3) << 12);
        const char *b = getenv("MSI_IF_BW");
        if (b) t.reg0 = (t.reg0 & ~(7u << 14)) | ((uint32_t)(atoi(b) & 7) << 14);
    }
    int full = !d->tc_valid || d->debug >= 3;
    d->tc_valid = 0;                     /* until every write below has gone through */
    if (full || reg8 != d->tc_reg8) TRY(wreg(d, 0x08, reg8));
    TRY(tuner_write(d, 0x00000e));
    TRY(tuner_write(d, t.reg3));
    if (full || t.reg0 != d->tc_reg0) TRY(tuner_write(d, t.reg0));
    TRY(tuner_write(d, t.reg5));
    TRY(tuner_write(d, t.reg2));
    TRY(tuner_write(d, 0x00000d));
    if (full || t.band != d->tc_band) TRY(apply_gain(d, t.band));
    d->tc_reg8 = reg8; d->tc_reg0 = t.reg0; d->tc_band = t.band;
    d->tc_valid = 1;
    d->actual_freq = t.actual_freq;
    d->bw = t.bw_hz;
    return MSI_OK;
}

/* Recompute derived values without touching hardware. */
static void refresh_derived(msi_dev *d)
{
    msi_adc_regs_t a;
    msi_tuner_regs_t t;
    if (msi_core_adc_regs(d->rate, d->fmt, fref(d), &a) == MSI_OK) d->actual_rate = a.actual_rate;
    if (msi_core_tuner_regs(d->freq, d->bw_req, d->rate, fref(d), &t) == MSI_OK) {
        d->actual_freq = t.actual_freq;
        d->bw = t.bw_hz;
    }
}

static int is_streaming(msi_dev *d)
{
    int s = atomic_load(&d->state);
    return s == MSI_STATE_STREAMING || s == MSI_STATE_RECOVERING;
}

/* ------------------------------------------------------------------------- */
/* Data path (runs on the USB thread)                                         */

/*
 * When the last sample of a block was captured, on the host's monotonic
 * clock. The block header counts samples since START, so device time is
 * count / rate; the offset to host time is the lower envelope of (transfer
 * completion time - device time), which the last block of each transfer
 * brings to within a fraction of a millisecond of the true capture time. The
 * envelope may rise by 50 us per second to follow the two clocks' drift.
 */
static uint64_t block_capture_ns(msi_dev *d, const uint8_t *blk)
{
    uint32_t seq = (uint32_t)blk[0] | (uint32_t)blk[1] << 8 | (uint32_t)blk[2] << 16 | (uint32_t)blk[3] << 24;
    if (d->cap_valid && seq < d->cap_seq_last && d->cap_seq_last - seq > 0x80000000u)
        d->cap_seq_hi += 1ull << 32;
    d->cap_seq_last = seq;
    double rate = d->actual_rate > 0 ? d->actual_rate : d->rate;
    double dev_t = (double)(d->cap_seq_hi + seq + msi_core_pairs_per_block(d->fmt)) / rate;
    double host_t = (double)d->xfer_ns * 1e-9;
    double cand = host_t - dev_t;
    if (!d->cap_valid) {
        d->cap_off = cand;
        d->cap_valid = 1;
    } else {
        double leak = (double)(d->xfer_ns - d->cap_last_ns) * 1e-9 * 50e-6;
        d->cap_off = fmin(cand, d->cap_off + leak);
    }
    d->cap_last_ns = d->xfer_ns;
    double t = dev_t + d->cap_off;
    return t > 0 ? (uint64_t)(t * 1e9) : 0;
}

/* Unpack one block to d->out + 2n; returns the samples to keep (0 while a retune settles). */
static size_t take_block(msi_dev *d, const uint8_t *blk, size_t n)
{
    uint64_t hold = atomic_load(&d->hold_until_ns);
    uint64_t cap = (hold || d->debug >= 2) ? block_capture_ns(d, blk) : 0;
    if (d->debug >= 2) {
        uint32_t s = (uint32_t)blk[0] | (uint32_t)blk[1] << 8 | (uint32_t)blk[2] << 16 | (uint32_t)blk[3] << 24;
        if (d->seq.have_seq && s != d->seq.next_seq)
            dbg(d, 2, "block seq %08x expected %08x (diff %d)", s, d->seq.next_seq, (int)(s - d->seq.next_seq));
    }
    size_t got = msi_core_unpack_block(d->fmt, &d->seq, blk, d->out + 2 * n);
    if (hold && got) {
        if (cap < hold) { d->st_held += got; return 0; }
        atomic_compare_exchange_strong(&d->hold_until_ns, &hold, 0);   /* settled */
    }
    return got;
}

static void deliver(msi_dev *d, const uint8_t *buf, size_t len)
{
    size_t n = 0;
    atomic_store(&d->in_deliver, 1);
    if (!atomic_load(&d->accepting)) {
        atomic_store(&d->in_deliver, 0);
        return;
    }

    if (d->carry_len) {
        size_t take = MSI_BLOCK_SIZE - d->carry_len;
        if (take > len) take = len;
        memcpy(d->carry + d->carry_len, buf, take);
        d->carry_len += take; buf += take; len -= take;
        if (d->carry_len == MSI_BLOCK_SIZE) {
            n += take_block(d, d->carry, n);
            d->carry_len = 0;
        }
    }
    for (; len >= MSI_BLOCK_SIZE; buf += MSI_BLOCK_SIZE, len -= MSI_BLOCK_SIZE)
        n += take_block(d, buf, n);
    if (len) {
        memcpy(d->carry, buf, len);
        d->carry_len = len;
    }

    d->st_lost = d->seq.lost;
    d->st_gaps = d->seq.gaps;
    d->st_resyncs = d->seq.resyncs;
    d->st_stale = d->seq.stale_dropped;
    d->st_startup = d->seq.startup_dropped;

    if (n && atomic_load(&d->iqc_on)) {
        msi_core_iq_accumulate(&d->iqc_sums, d->out, n);   /* learn from raw samples */
        if (d->iqc_sums.n >= 262144) {
            msi_core_iq_update(&d->iqc, &d->iqc_sums, 0.8f);
            memset(&d->iqc_sums, 0, sizeof d->iqc_sums);
        }
        msi_core_iq_apply(&d->iqc, d->out, n);
    }

    if (n) {
        /* level metering for msi_get_level() and automatic gain */
        const int16_t *v = d->out;
        double ss = 0, si = 0, sq = 0;
        int pk = d->lvl_peak;
        for (size_t i = 0; i < 2 * n; i += 2) {
            int a = v[i] < 0 ? -v[i] : v[i], b = v[i+1] < 0 ? -v[i+1] : v[i+1];
            if (a > pk) pk = a;
            if (b > pk) pk = b;
            si += v[i]; sq += v[i+1];
            ss += (double)v[i] * v[i] + (double)v[i+1] * v[i+1];
        }
        d->lvl_peak = pk;
        d->lvl_sumsq += ss; d->lvl_sum_i += si; d->lvl_sum_q += sq;
        d->lvl_count += 2 * n;

        d->st_samples += n;
        atomic_store(&d->last_data_ms, now_ms());
        atomic_store(&d->got_data, 1);
        if (d->cb) d->cb(d->out, n, d->cb_ctx);
    }
    atomic_store(&d->in_deliver, 0);
}

static void LIBUSB_CALL xfer_done(struct libusb_transfer *t)
{
    msi_dev *d = t->user_data;
    d->xfer_ns = now_ns();

    switch (t->status) {
    case LIBUSB_TRANSFER_COMPLETED:
        if (t->type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS) {
            for (int i = 0; i < t->num_iso_packets; i++) {
                struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[i];
                if (pd->status != LIBUSB_TRANSFER_COMPLETED) {
                    d->st_usb_err++;
                    if (d->debug >= 1 && d->st_usb_err <= 20)
                        dbg(d, 1, "iso packet %d/%d status %d (%s), actual %u",
                            i, t->num_iso_packets, pd->status, libusb_error_name(pd->status), pd->actual_length);
                    continue;
                }
                if (pd->actual_length)
                    deliver(d, libusb_get_iso_packet_buffer_simple(t, (unsigned)i), pd->actual_length);
            }
        } else if (t->actual_length > 0) {
            deliver(d, t->buffer, (size_t)t->actual_length);
        }
        break;
    case LIBUSB_TRANSFER_NO_DEVICE:
        atomic_store(&d->device_lost, 1);
        break;
    case LIBUSB_TRANSFER_CANCELLED:
        break;
    default:   /* TIMED_OUT, ERROR, STALL, OVERFLOW: the watchdog handles persistent failure */
        d->st_usb_err++;
        if (d->debug >= 1 && d->st_usb_err <= 20)
            dbg(d, 1, "transfer status %d, actual %d", t->status, t->actual_length);
        break;
    }

    if (t->status != LIBUSB_TRANSFER_CANCELLED && t->status != LIBUSB_TRANSFER_NO_DEVICE &&
        !atomic_load(&d->draining) && !atomic_load(&d->stop_req) && !atomic_load(&d->device_lost)) {
        int r = libusb_submit_transfer(t);
        if (r == 0) return;
        if (r == LIBUSB_ERROR_NO_DEVICE) atomic_store(&d->device_lost, 1);
        d->st_usb_err++;
    }
    atomic_fetch_sub(&d->active, 1);
}

/* ------------------------------------------------------------------------- */
/* Transfer management                                                        */

static int endpoint_packet_size(msi_dev *d, int alt)
{
    struct libusb_config_descriptor *cfg;
    int size = -1;
    if (libusb_get_active_config_descriptor(libusb_get_device(d->h), &cfg) != 0)
        return -1;
    if (cfg->bNumInterfaces > 0 && alt < cfg->interface[0].num_altsetting) {
        const struct libusb_interface_descriptor *id = &cfg->interface[0].altsetting[alt];
        for (int e = 0; e < id->bNumEndpoints; e++) {
            if (id->endpoint[e].bEndpointAddress == EP_RX) {
                uint16_t w = id->endpoint[e].wMaxPacketSize;
                size = (w & 0x7ff) * (((w >> 11) & 3) + 1);
            }
        }
    }
    libusb_free_config_descriptor(cfg);
    return size;
}

static void free_xfers(msi_dev *d)
{
    for (int i = 0; i < NUM_TRANSFERS; i++) {
        if (d->xfers[i]) libusb_free_transfer(d->xfers[i]);
        free(d->bufs[i]);
        d->xfers[i] = NULL;
        d->bufs[i] = NULL;
    }
    free(d->out);
    d->out = NULL;
}

static int alloc_xfers(msi_dev *d, int alt)
{
    int iso = d->xfer_mode == MSI_XFER_ISOC;
    if (iso) {
        d->iso_pkt = endpoint_packet_size(d, alt);
        if (d->iso_pkt <= 0) return MSI_ERR_USB;
        d->xfer_len = (size_t)d->iso_pkt * (size_t)d->iso_packets;
    } else {
        d->xfer_len = BULK_XFER_SIZE;
    }
    d->out = malloc((d->xfer_len + MSI_BLOCK_SIZE) * sizeof(int16_t));
    if (!d->out) return MSI_ERR_NOMEM;
    for (int i = 0; i < d->num_xfers; i++) {
        d->bufs[i]  = malloc(d->xfer_len);
        d->xfers[i] = libusb_alloc_transfer(iso ? d->iso_packets : 0);
        if (!d->bufs[i] || !d->xfers[i]) { free_xfers(d); return MSI_ERR_NOMEM; }
        if (iso) {
            libusb_fill_iso_transfer(d->xfers[i], d->h, EP_RX, d->bufs[i], (int)d->xfer_len,
                                     d->iso_packets, xfer_done, d, XFER_TIMEOUT_MS);
            libusb_set_iso_packet_lengths(d->xfers[i], (unsigned)d->iso_pkt);
        } else {
            libusb_fill_bulk_transfer(d->xfers[i], d->h, EP_RX, d->bufs[i], (int)d->xfer_len,
                                      xfer_done, d, XFER_TIMEOUT_MS);
        }
    }
    return MSI_OK;
}

static int submit_all(msi_dev *d)
{
    atomic_store(&d->draining, 0);
    for (int i = 0; i < d->num_xfers; i++) {
        int r = libusb_submit_transfer(d->xfers[i]);
        if (r == 0) atomic_fetch_add(&d->active, 1);
        else if (r == LIBUSB_ERROR_NO_DEVICE) { atomic_store(&d->device_lost, 1); break; }
    }
    if (atomic_load(&d->active) > 0) return MSI_OK;
    return atomic_load(&d->device_lost) ? MSI_ERR_NO_DEVICE : MSI_ERR_USB;
}

/* Cancel everything in flight and wait (bounded) for the callbacks. */
static void drain(msi_dev *d)
{
    atomic_store(&d->draining, 1);
    for (int i = 0; i < NUM_TRANSFERS; i++)
        if (d->xfers[i]) libusb_cancel_transfer(d->xfers[i]);
    uint64_t t0 = now_ms();
    while (atomic_load(&d->active) > 0 && now_ms() - t0 < DRAIN_TIMEOUT_MS) {
        struct timeval tv = { 0, 50000 };
        libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
    }
    if (atomic_load(&d->active) > 0)
        dbg(d, 1, "drain timed out with %d transfers outstanding", atomic_load(&d->active));
}

static void reset_stream_state(msi_dev *d)
{
    d->carry_len = 0;
    memset(&d->seq, 0, sizeof d->seq);
    memset(&d->iqc_sums, 0, sizeof d->iqc_sums);   /* the learned correction itself carries over */
    d->cap_valid = 0;
    d->cap_seq_hi = 0;
    atomic_store(&d->hold_until_ns, 0);
    atomic_store(&d->got_data, 0);
    atomic_store(&d->last_data_ms, now_ms());
}

static int stream_alt(const msi_dev *d)
{
    if (d->alt_override >= 0) return d->alt_override;
    return d->xfer_mode == MSI_XFER_BULK ? 3 : 1;
}

/* Bring the hardware from idle to streaming-ready. Caller holds d->lock. */
static int hw_start(msi_dev *d)
{
    TRY(apply_adc(d));            /* configure while idle (alt 0) */
    TRY(apply_tuner(d));
    TRY(map_usb_err(libusb_set_interface_alt_setting(d->h, 0, stream_alt(d))));
    return MSI_OK;
}

/* Bring the hardware back to idle; errors are ignored (the device may be gone). */
static void hw_stop(msi_dev *d)
{
    if (atomic_load(&d->device_lost)) return;
    usleep(20000);                          /* the device wants a pause before STOP */
    vendor_cmd(d, REQ_STOP_STREAM);
    wreg(d, 0x03, 0x010000);                /* sleep the USB interface / ADC */
    tuner_write(d, 0x000000);               /* tuner standby: synthesizer, LNA and mixers off */
    d->tc_valid = 0;
    libusb_set_interface_alt_setting(d->h, 0, 0);
}

/* ------------------------------------------------------------------------- */
/* USB thread: events, watchdog, recovery                                     */

static int restart_stream(msi_dev *d)
{
    atomic_store(&d->accepting, 0);
    drain(d);
    if (atomic_load(&d->device_lost)) return MSI_ERR_NO_DEVICE;

    pthread_mutex_lock(&d->lock);
    hw_stop(d);
    int r = hw_start(d);
    pthread_mutex_unlock(&d->lock);
    if (r) return r;

    reset_stream_state(d);
    TRY(submit_all(d));
    atomic_store(&d->accepting, 1);
    pthread_mutex_lock(&d->lock);
    r = vendor_cmd(d, REQ_START_STREAM);
    pthread_mutex_unlock(&d->lock);
    return r;
}

/*
 * The USB thread must resubmit isochronous transfers on time even when the
 * host is busy, otherwise the controller drops whole transfers ("not sent").
 * Ask the OS for the most responsive scheduling it will give an unprivileged
 * process.
 */
static void raise_thread_priority(msi_dev *d)
{
#if defined(__APPLE__)
    int r = pthread_set_qos_class_self_np(QOS_CLASS_USER_INTERACTIVE, 0);
    if (d->rt_policy) {
        /* time-constraint (real-time) policy: period 2 ms, up to 1 ms of work */
        mach_timebase_info_data_t tb;
        mach_timebase_info(&tb);
        double ms = 1e6 * (double)tb.denom / (double)tb.numer;
        thread_time_constraint_policy_data_t pol = {
            .period = (uint32_t)(2 * ms), .computation = (uint32_t)(0.5 * ms),
            .constraint = (uint32_t)(1 * ms), .preemptible = 1 };
        kern_return_t kr = thread_policy_set(mach_thread_self(), THREAD_TIME_CONSTRAINT_POLICY,
                                             (thread_policy_t)&pol, THREAD_TIME_CONSTRAINT_POLICY_COUNT);
        dbg(d, 1, "USB thread: QoS %d, real-time policy %s", r, kr == KERN_SUCCESS ? "on" : "refused");
    } else {
        dbg(d, 1, "USB thread: QoS user-interactive (%d)", r);
    }
#elif defined(__linux__)
    struct sched_param sp = { .sched_priority = 10 };
    int r = pthread_setschedparam(pthread_self(), SCHED_FIFO, &sp);
    dbg(d, 1, "USB thread: SCHED_FIFO %s", r == 0 ? "on" : "refused (needs CAP_SYS_NICE)");
#else
    (void)d;
#endif
}

static void *usb_thread(void *arg)
{
    msi_dev *d = arg;
    raise_thread_priority(d);

    while (!atomic_load(&d->stop_req)) {
        struct timeval tv = { 0, 100000 };
        libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);

        if (atomic_load(&d->device_lost)) {
            set_state(d, MSI_STATE_DISCONNECTED);
            fire(d, MSI_EVENT_DISCONNECTED);
            break;
        }

        int st = atomic_load(&d->state);
        if (atomic_load(&d->got_data)) {
            if (st == MSI_STATE_RECOVERING) {
                set_state(d, MSI_STATE_STREAMING);
                d->st_restarts++;
                fire(d, MSI_EVENT_RECOVERED);
            }
            d->wd_consecutive = 0;
        }

        /* every 250 ms: publish the level, and let the AGC act on it */
        if (d->lvl_count && now_ms() - d->lvl_window_start >= 250) {
            /* signal power with the receiver's DC offset removed: the offset
               is constant whatever the gain and would otherwise pin the
               measurement near -33 dBFS on quiet bands */
            double nn = (double)d->lvl_count, mi = d->lvl_sum_i / (nn / 2), mq = d->lvl_sum_q / (nn / 2);
            double pw = d->lvl_sumsq / nn - (mi * mi + mq * mq) / 2;
            float rms = (float)(10.0 * log10((pw > 0 ? pw : 0) / (32768.0 * 32768.0) + 1e-20));
            float peak = (float)(20.0 * log10(d->lvl_peak / 32768.0 + 1e-10));
            atomic_store(&d->lvl_rms_db, rms);
            atomic_store(&d->lvl_peak_db, peak);
            d->lvl_sumsq = d->lvl_sum_i = d->lvl_sum_q = 0; d->lvl_count = 0; d->lvl_peak = 0;
            d->lvl_window_start = now_ms();
            if (atomic_load(&d->agc_on) && atomic_load(&d->state) == MSI_STATE_STREAMING) {
                pthread_mutex_lock(&d->lock);
                const msi_band_t *band = msi_core_band_for(d->freq);
                int cur = msi_core_gain_total(band, d->lna_gr, d->mixer_gr, d->bb_gr);
                int next = msi_core_agc_step(cur, rms, peak, (float)d->agc_target);
                int nl, nm, nb;
                msi_core_gain_split(next, band, &nl, &nm, &nb);
                if (msi_core_gain_total(band, nl, nm, nb) != cur) {
                    d->gain_req = next;
                    apply_gain(d, band);
                    dbg(d, 1, "agc: rms %.1f peak %.1f dBFS -> gain %d dB", rms, peak, next);
                }
                pthread_mutex_unlock(&d->lock);
            }
        }

        if (d->wd_timeout_ms && now_ms() - atomic_load(&d->last_data_ms) > d->wd_timeout_ms) {
            d->st_stalls++;
            if (d->wd_consecutive >= d->wd_max_restarts) {
                set_state(d, MSI_STATE_FAILED);
                fire(d, MSI_EVENT_FAILED);
                break;
            }
            d->wd_consecutive++;
            set_state(d, MSI_STATE_RECOVERING);
            fire(d, MSI_EVENT_STALL);
            int r = restart_stream(d);
            dbg(d, 1, "restart %u/%u: %s", d->wd_consecutive, d->wd_max_restarts, msi_strerror(r));
            if (r == MSI_ERR_NO_DEVICE) {
                set_state(d, MSI_STATE_DISCONNECTED);
                fire(d, MSI_EVENT_DISCONNECTED);
                break;
            }
        }
    }

    atomic_store(&d->accepting, 0);
    drain(d);
    return NULL;
}

/* ------------------------------------------------------------------------- */
/* Streaming API                                                              */

int msi_start_rx(msi_dev *d, msi_rx_cb cb, void *ctx)
{
    if (!d) return MSI_ERR_ARG;
    pthread_mutex_lock(&d->lock);
    int r = MSI_OK;
    if (atomic_load(&d->state) == MSI_STATE_DISCONNECTED || atomic_load(&d->device_lost)) {
        r = MSI_ERR_NO_DEVICE;
        goto out;
    }
    if (d->thread_running) { r = MSI_ERR_BUSY; goto out; }

    if ((r = hw_start(d)) != MSI_OK) goto out;
    if ((r = alloc_xfers(d, stream_alt(d))) != MSI_OK) { hw_stop(d); goto out; }

    d->cb = cb;
    d->cb_ctx = ctx;
    d->wd_consecutive = 0;
    d->st_samples = d->st_usb_err = d->st_stalls = d->st_restarts = 0;   /* stats are per run */
    d->st_held = d->st_retunes = 0;
    d->st_lost = d->st_gaps = d->st_resyncs = d->st_stale = d->st_startup = 0;
    reset_stream_state(d);
    atomic_store(&d->stop_req, 0);
    atomic_store(&d->accepting, 0);
    atomic_store(&d->active, 0);

    if ((r = submit_all(d)) != MSI_OK) { drain(d); free_xfers(d); hw_stop(d); goto out; }
    set_state(d, MSI_STATE_STREAMING);
    if (pthread_create(&d->thread, NULL, usb_thread, d) != 0) {
        drain(d); free_xfers(d); hw_stop(d);
        set_state(d, MSI_STATE_IDLE);
        r = MSI_ERR_THREAD;
        goto out;
    }
    d->thread_running = 1;

    atomic_store(&d->accepting, 1);
    if ((r = vendor_cmd(d, REQ_START_STREAM)) != MSI_OK) {
        pthread_mutex_unlock(&d->lock);
        msi_stop_rx(d);
        return r;
    }
out:
    pthread_mutex_unlock(&d->lock);
    return r;
}

int msi_stop_rx(msi_dev *d)
{
    if (!d) return MSI_ERR_ARG;
    if (!d->thread_running) return MSI_OK;

    atomic_store(&d->stop_req, 1);
    pthread_join(d->thread, NULL);
    d->thread_running = 0;

    pthread_mutex_lock(&d->lock);
    free_xfers(d);
    hw_stop(d);
    set_state(d, atomic_load(&d->device_lost) ? MSI_STATE_DISCONNECTED : MSI_STATE_IDLE);
    pthread_mutex_unlock(&d->lock);
    return MSI_OK;
}

msi_state_t msi_get_state(msi_dev *d) { return d ? (msi_state_t)atomic_load(&d->state) : MSI_STATE_IDLE; }

void msi_get_stats(msi_dev *d, msi_stats_t *s)
{
    if (!d || !s) return;
    s->samples      = d->st_samples;
    s->samples_lost = d->st_lost;
    s->gap_events   = d->st_gaps;
    s->resyncs      = d->st_resyncs;
    s->stale_blocks = d->st_stale;
    s->startup_blocks = d->st_startup;
    s->usb_errors   = d->st_usb_err;
    s->stalls       = d->st_stalls;
    s->restarts     = d->st_restarts;
}

void msi_set_event_callback(msi_dev *d, msi_event_cb cb, void *ctx)
{
    if (!d) return;
    pthread_mutex_lock(&d->lock);
    d->ev_cb = cb;
    d->ev_ctx = ctx;
    pthread_mutex_unlock(&d->lock);
}

int msi_set_watchdog(msi_dev *d, unsigned timeout_ms, unsigned max_restarts)
{
    if (!d || (timeout_ms && timeout_ms < 100)) return MSI_ERR_ARG;
    pthread_mutex_lock(&d->lock);
    d->wd_timeout_ms = timeout_ms;
    d->wd_max_restarts = max_restarts;
    pthread_mutex_unlock(&d->lock);
    return MSI_OK;
}

/* ------------------------------------------------------------------------- */
/* Configuration API                                                          */

int msi_set_sample_rate(msi_dev *d, uint32_t rate)
{
    if (!d || rate < MSI_RATE_MIN || rate > MSI_RATE_MAX) return MSI_ERR_ARG;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    msi_format_t f = msi_core_resolve_format(d->fmt_req, rate);
    if (is_streaming(d))                          r = MSI_ERR_BUSY;
    else if (rate > msi_core_format_max_rate(f))  r = MSI_ERR_ARG;
    else { d->rate = rate; d->fmt = f; refresh_derived(d); }
    pthread_mutex_unlock(&d->lock);
    return r;
}

uint32_t msi_get_sample_rate(msi_dev *d) { return d ? d->rate : 0; }
double   msi_get_actual_sample_rate(msi_dev *d) { return d ? d->actual_rate : 0; }

int msi_set_format(msi_dev *d, msi_format_t fmt)
{
    if (!d || fmt < MSI_FMT_AUTO || fmt > MSI_FMT_8BIT) return MSI_ERR_ARG;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    msi_format_t f = msi_core_resolve_format(fmt, d->rate);
    if (is_streaming(d))                              r = MSI_ERR_BUSY;
    else if (d->rate > msi_core_format_max_rate(f))   r = MSI_ERR_ARG;
    else { d->fmt_req = fmt; d->fmt = f; refresh_derived(d); }
    pthread_mutex_unlock(&d->lock);
    return r;
}

msi_format_t msi_get_format(msi_dev *d) { return d ? d->fmt : MSI_FMT_AUTO; }

int msi_set_frequency(msi_dev *d, uint64_t f)
{
    if (!d || f < MSI_FREQ_MIN || f > MSI_FREQ_MAX) return MSI_ERR_ARG;
    if (!msi_core_band_for(f)) return MSI_ERR_UNSUPPORTED;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    uint64_t old = d->freq;
    d->freq = f;
    if (is_streaming(d)) {
        int hold = atomic_load(&d->hold_on) && f != old;
        if (hold) {
            /* from here no block is delivered until the tuner has settled; wait
               out a delivery already under way so none of the old frequency
               reaches the callback after this function returns */
            atomic_store(&d->hold_until_ns, UINT64_MAX);
            for (int i = 0; i < 20000 && atomic_load(&d->in_deliver); i++) usleep(5);
        }
        r = apply_tuner(d);
        if (hold) {
            unsigned us = d->hold_us ? d->hold_us : msi_core_settle_us(old, f);
            atomic_store(&d->hold_until_ns, r ? 0 : now_ns() + (uint64_t)us * 1000u);
            d->st_retunes++;
        }
    } else {
        refresh_derived(d);
    }
    if (r) d->freq = old;
    pthread_mutex_unlock(&d->lock);
    return r;
}

int msi_set_settle_hold(msi_dev *d, int enabled, unsigned settle_us)
{
    if (!d || settle_us > 1000000) return MSI_ERR_ARG;
    pthread_mutex_lock(&d->lock);
    d->hold_us = settle_us;
    atomic_store(&d->hold_on, enabled ? 1 : 0);
    if (!enabled) atomic_store(&d->hold_until_ns, 0);
    pthread_mutex_unlock(&d->lock);
    return MSI_OK;
}

void msi_get_retune_stats(msi_dev *d, uint64_t *retunes, uint64_t *held_samples)
{
    if (!d) return;
    if (retunes) *retunes = d->st_retunes;
    if (held_samples) *held_samples = d->st_held;
}

int msi_list_bandwidths(uint32_t *out, int max)
{
    return msi_core_list_bandwidths(out, max);
}

uint64_t msi_get_frequency(msi_dev *d) { return d ? d->freq : 0; }
int      msi_frequency_supported(uint64_t f) { return msi_core_band_for(f) != NULL; }
double   msi_get_actual_frequency(msi_dev *d) { return d ? d->actual_freq : 0; }

int msi_set_ppm(msi_dev *d, double ppm)
{
    if (!d || !(ppm >= -200 && ppm <= 200)) return MSI_ERR_ARG;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    d->ppm = ppm;
    /* tuning follows immediately; the ADC clock change applies at the next start */
    if (is_streaming(d)) r = apply_tuner(d);
    refresh_derived(d);
    pthread_mutex_unlock(&d->lock);
    return r;
}

double msi_get_ppm(msi_dev *d) { return d ? d->ppm : 0; }

int msi_set_bandwidth(msi_dev *d, uint32_t bw)
{
    if (!d || msi_core_pick_bandwidth(bw, 0, NULL, NULL) != MSI_OK) return MSI_ERR_ARG;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    d->bw_req = bw;
    if (is_streaming(d)) r = apply_tuner(d);
    else                 refresh_derived(d);
    pthread_mutex_unlock(&d->lock);
    return r;
}

uint32_t msi_get_bandwidth(msi_dev *d) { return d ? d->bw : 0; }

int msi_set_gain_reduction(msi_dev *d, int lna_on, int mixer_on, int bb)
{
    if (!d || bb < 0 || bb > 59) return MSI_ERR_ARG;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    d->gain_req = -1;
    d->lna_gr = lna_on ? 1 : 0;
    d->mixer_gr = mixer_on ? 1 : 0;
    d->bb_gr = bb;
    if (is_streaming(d)) r = apply_gain(d, msi_core_band_for(d->freq));
    pthread_mutex_unlock(&d->lock);
    return r;
}

int msi_set_gain(msi_dev *d, int gain)
{
    if (!d) return MSI_ERR_ARG;
    atomic_store(&d->agc_on, 0);
    if (gain < 0) gain = 0;
    if (gain > 102) gain = 102;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    const msi_band_t *band = msi_core_band_for(d->freq);
    d->gain_req = gain;
    msi_core_gain_split(gain, band, &d->lna_gr, &d->mixer_gr, &d->bb_gr);
    if (is_streaming(d)) r = apply_gain(d, band);
    pthread_mutex_unlock(&d->lock);
    return r;
}

int msi_get_gain(msi_dev *d)
{
    if (!d) return 0;
    pthread_mutex_lock(&d->lock);
    int g = msi_core_gain_total(msi_core_band_for(d->freq), d->lna_gr, d->mixer_gr, d->bb_gr);
    pthread_mutex_unlock(&d->lock);
    return g;
}

int msi_get_reference_spurs(msi_dev *d, double *freqs, int max)
{
    if (!d || max < 0) return MSI_ERR_ARG;
    pthread_mutex_lock(&d->lock);
    int n = msi_core_reference_spurs(d->actual_freq, d->actual_rate, fref(d), freqs, max);
    pthread_mutex_unlock(&d->lock);
    return n;
}

int msi_set_agc(msi_dev *d, int enabled, double target)
{
    if (!d || !(target <= -6 && target >= -60)) return MSI_ERR_ARG;
    pthread_mutex_lock(&d->lock);
    d->agc_target = target;
    pthread_mutex_unlock(&d->lock);
    atomic_store(&d->agc_on, enabled ? 1 : 0);
    return MSI_OK;
}

int msi_get_agc(msi_dev *d) { return d ? atomic_load(&d->agc_on) : 0; }

int msi_set_iq_correction(msi_dev *d, int enabled)
{
    if (!d) return MSI_ERR_ARG;
    atomic_store(&d->iqc_on, enabled ? 1 : 0);
    return MSI_OK;
}

int msi_get_iq_correction(msi_dev *d) { return d ? atomic_load(&d->iqc_on) : 0; }

void msi_get_level(msi_dev *d, float *rms, float *peak)
{
    if (!d) return;
    if (rms) *rms = atomic_load(&d->lvl_rms_db);
    if (peak) *peak = atomic_load(&d->lvl_peak_db);
}

int msi_set_transfer(msi_dev *d, msi_xfer_t mode)
{
    if (!d || (mode != MSI_XFER_ISOC && mode != MSI_XFER_BULK)) return MSI_ERR_ARG;
    /* Bulk (alternate setting 3) has never delivered a sample on any unit tested,
       and on some hosts selecting it makes the receiver drop off the bus. It stays
       reachable for research only (research log, "retuning"). */
    if (mode == MSI_XFER_BULK && !getenv("MSI_EXPERIMENTAL_BULK")) return MSI_ERR_UNSUPPORTED;
    int r = MSI_OK;
    pthread_mutex_lock(&d->lock);
    if (is_streaming(d)) r = MSI_ERR_BUSY;
    else d->xfer_mode = mode;
    pthread_mutex_unlock(&d->lock);
    return r;
}

/* ------------------------------------------------------------------------- */
/* Discovery and lifetime                                                     */

static int is_msi(libusb_device *dev)
{
    struct libusb_device_descriptor dd;
    return libusb_get_device_descriptor(dev, &dd) == 0 && dd.idVendor == MSI_VID && dd.idProduct == MSI_PID;
}

static void describe(libusb_device *dev, msi_device_info_t *info)
{
    uint8_t ports[8];
    memset(info, 0, sizeof *info);
    info->bus = libusb_get_bus_number(dev);
    info->address = libusb_get_device_address(dev);
    info->vid = MSI_VID;
    info->pid = MSI_PID;
    int n = libusb_get_port_numbers(dev, ports, (int)sizeof ports);
    int off = snprintf(info->path, sizeof info->path, "%u", info->bus);
    for (int i = 0; i < n && off > 0 && off < (int)sizeof info->path; i++)
        off += snprintf(info->path + off, sizeof info->path - (size_t)off, "%c%u", i ? '.' : '-', ports[i]);
}

int msi_list_devices(msi_device_info_t *list, int max)
{
    libusb_context *ctx;
    libusb_device **devs;
    int count = 0;
    if (libusb_init(&ctx) != 0) return MSI_ERR_USB;
    ssize_t n = libusb_get_device_list(ctx, &devs);
    for (ssize_t i = 0; i < n; i++) {
        if (!is_msi(devs[i])) continue;
        if (list && count < max) describe(devs[i], &list[count]);
        count++;
    }
    if (n >= 0) libusb_free_device_list(devs, 1);
    libusb_exit(ctx);
    return n < 0 ? MSI_ERR_USB : count;
}

int msi_device_count(void)
{
    int n = msi_list_devices(NULL, 0);
    return n < 0 ? 0 : n;
}

static void destroy(msi_dev *d)
{
    if (d->h) libusb_close(d->h);
    if (d->ctx) libusb_exit(d->ctx);
    pthread_mutex_destroy(&d->lock);
    free(d);
}

/* Open by index (path == NULL) or by topology path. */
static int open_common(msi_dev **out, unsigned index, const char *path, int attempt)
{
    if (!out) return MSI_ERR_ARG;
    *out = NULL;

    msi_dev *d = calloc(1, sizeof *d);
    if (!d) return MSI_ERR_NOMEM;
    pthread_mutex_init(&d->lock, NULL);
    if (libusb_init(&d->ctx) != 0) { d->ctx = NULL; destroy(d); return MSI_ERR_USB; }

    libusb_device **devs;
    libusb_device *found = NULL;
    unsigned seen = 0;
    ssize_t n = libusb_get_device_list(d->ctx, &devs);
    for (ssize_t i = 0; i < n && !found; i++) {
        if (!is_msi(devs[i])) continue;
        msi_device_info_t info;
        describe(devs[i], &info);
        if (path ? strcmp(path, info.path) == 0 : seen == index) { found = devs[i]; d->info = info; }
        seen++;
    }
    int r = MSI_ERR_NOT_FOUND;
    if (found) r = map_usb_err(libusb_open(found, &d->h));
    if (n >= 0) libusb_free_device_list(devs, 1);
    if (r) { d->h = NULL; destroy(d); return r; }

    libusb_set_auto_detach_kernel_driver(d->h, 1);   /* Linux: in-tree msi2500 module */
    if ((r = map_usb_err(libusb_claim_interface(d->h, 0))) != MSI_OK) { destroy(d); return r; }
    libusb_set_interface_alt_setting(d->h, 0, 0);

    const char *e;
    d->debug         = (e = getenv("MSI_DEBUG")) ? atoi(e) : 0;
    d->reg8_override = (e = getenv("MSI_REG8")) ? strtol(e, NULL, 16) : -1;
    d->alt_override  = (e = getenv("MSI_ALT")) ? atoi(e) : -1;
    d->extra_regs    = getenv("MSI_EXTRA_REGS");
    d->iso_packets   = (e = getenv("MSI_ISO_PACKETS")) ? atoi(e) : ISO_PACKETS_DEF;
    d->num_xfers     = (e = getenv("MSI_NUM_XFERS")) ? atoi(e) : NUM_XFERS_DEF;
    d->rt_policy     = (e = getenv("MSI_RT")) ? atoi(e) : 1;
    if (d->iso_packets < 1 || d->iso_packets > 512) d->iso_packets = ISO_PACKETS_DEF;
    if (d->num_xfers < 2 || d->num_xfers > NUM_TRANSFERS) d->num_xfers = NUM_XFERS_DEF;

    /*
     * Health check with a harmless write (ADC sleep). A wedged control
     * endpoint gets one USB reset; if the device re-enumerates instead, it is
     * opened again from scratch.
     */
    if (wreg(d, 0x03, 0x010000) != MSI_OK) {
        dbg(d, 1, "control endpoint not responding, resetting device");
        libusb_release_interface(d->h, 0);
        int rr = libusb_reset_device(d->h);
        if (rr == 0 && libusb_claim_interface(d->h, 0) == 0 &&
            libusb_set_interface_alt_setting(d->h, 0, 0) == 0 &&
            wreg(d, 0x03, 0x010000) == MSI_OK) {
            dbg(d, 1, "device recovered after reset");
        } else {
            destroy(d);
            if (attempt < 1) {
                usleep(1000000);   /* allow re-enumeration */
                return open_common(out, index, path, attempt + 1);
            }
            return MSI_ERR_USB;
        }
    }

    tuner_write(d, 0x000000);   /* idle in standby until streaming starts */

    d->fmt_req   = MSI_FMT_AUTO;
    d->rate      = 2048000;
    d->fmt       = msi_core_resolve_format(d->fmt_req, d->rate);
    d->freq      = 100000000ULL;
    d->xfer_mode = MSI_XFER_ISOC;
    d->wd_timeout_ms   = DEFAULT_WATCHDOG_MS;
    d->agc_target      = -30.0;
    atomic_store(&d->lvl_rms_db, -120.0f);
    atomic_store(&d->lvl_peak_db, -120.0f);
    d->wd_max_restarts = DEFAULT_MAX_RESTARTS;
    d->gain_req = 50;
    msi_core_gain_split(50, msi_core_band_for(d->freq), &d->lna_gr, &d->mixer_gr, &d->bb_gr);
    refresh_derived(d);
    set_state(d, MSI_STATE_IDLE);

    *out = d;
    return MSI_OK;
}

int msi_open(msi_dev **out, unsigned index) { return open_common(out, index, NULL, 0); }

int msi_open_path(msi_dev **out, const char *path)
{
    if (!path) return MSI_ERR_ARG;
    return open_common(out, 0, path, 0);
}

int msi_get_device_info(msi_dev *d, msi_device_info_t *info)
{
    if (!d || !info) return MSI_ERR_ARG;
    *info = d->info;
    return MSI_OK;
}

void msi_close(msi_dev *d)
{
    if (!d) return;
    msi_stop_rx(d);
    if (!atomic_load(&d->device_lost)) {
        tuner_write(d, 0x000000);   /* tuner standby */
        libusb_release_interface(d->h, 0);
    }
    destroy(d);
}

/* ------------------------------------------------------------------------- */
/* Plug and unplug monitor                                                    */

struct msi_monitor {
    libusb_context                 *ctx;
    libusb_hotplug_callback_handle  handle;
    int                             hotplug;    /* 0: polling fallback */
    pthread_t                       thread;
    atomic_int                      stop;
    msi_hotplug_cb                  cb;
    void                           *cb_ctx;
    msi_device_info_t               known[16];  /* polling fallback */
    int                             nknown;
};

static int LIBUSB_CALL hotplug_event(libusb_context *ctx, libusb_device *dev,
                                     libusb_hotplug_event ev, void *user)
{
    (void)ctx;
    msi_monitor *m = user;
    msi_device_info_t info;
    describe(dev, &info);
    m->cb(ev == LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED, &info, m->cb_ctx);
    return 0;
}

/* Where the platform has no hotplug events (Windows), compare lists twice a second. */
static void poll_devices(msi_monitor *m)
{
    msi_device_info_t now[16];
    int n = msi_list_devices(now, 16);
    if (n < 0) return;
    if (n > 16) n = 16;
    for (int i = 0; i < m->nknown; i++) {
        int still = 0;
        for (int j = 0; j < n; j++) still |= strcmp(m->known[i].path, now[j].path) == 0;
        if (!still) m->cb(0, &m->known[i], m->cb_ctx);
    }
    for (int j = 0; j < n; j++) {
        int seen = 0;
        for (int i = 0; i < m->nknown; i++) seen |= strcmp(m->known[i].path, now[j].path) == 0;
        if (!seen) m->cb(1, &now[j], m->cb_ctx);
    }
    memcpy(m->known, now, sizeof now[0] * (size_t)n);
    m->nknown = n;
}

static void *monitor_thread(void *arg)
{
    msi_monitor *m = arg;
    while (!atomic_load(&m->stop)) {
        if (m->hotplug) {
            struct timeval tv = { 0, 200000 };
            libusb_handle_events_timeout_completed(m->ctx, &tv, NULL);
        } else {
            poll_devices(m);
            for (int i = 0; i < 10 && !atomic_load(&m->stop); i++) usleep(50000);
        }
    }
    return NULL;
}

int msi_monitor_start(msi_monitor **out, msi_hotplug_cb cb, void *ctx)
{
    if (!out || !cb) return MSI_ERR_ARG;
    *out = NULL;
    msi_monitor *m = calloc(1, sizeof *m);
    if (!m) return MSI_ERR_NOMEM;
    m->cb = cb;
    m->cb_ctx = ctx;
    if (libusb_init(&m->ctx) != 0) { free(m); return MSI_ERR_USB; }
    m->hotplug = libusb_has_capability(LIBUSB_CAP_HAS_HOTPLUG) && !getenv("MSI_NO_HOTPLUG");
    if (m->hotplug) {
        /* ENUMERATE: receivers already attached are reported first, as arrivals */
        int r = libusb_hotplug_register_callback(m->ctx,
                    LIBUSB_HOTPLUG_EVENT_DEVICE_ARRIVED | LIBUSB_HOTPLUG_EVENT_DEVICE_LEFT,
                    LIBUSB_HOTPLUG_ENUMERATE, MSI_VID, MSI_PID, LIBUSB_HOTPLUG_MATCH_ANY,
                    hotplug_event, m, &m->handle);
        if (r != LIBUSB_SUCCESS) m->hotplug = 0;
    }
    if (pthread_create(&m->thread, NULL, monitor_thread, m) != 0) {
        if (m->hotplug) libusb_hotplug_deregister_callback(m->ctx, m->handle);
        libusb_exit(m->ctx);
        free(m);
        return MSI_ERR_THREAD;
    }
    *out = m;
    return MSI_OK;
}

void msi_monitor_stop(msi_monitor *m)
{
    if (!m) return;
    atomic_store(&m->stop, 1);
    if (m->hotplug) libusb_hotplug_deregister_callback(m->ctx, m->handle);  /* wakes the event loop */
    pthread_join(m->thread, NULL);
    libusb_exit(m->ctx);
    free(m);
}

/* ------------------------------------------------------------------------- */

const char *msi_version(void) { return MSI2500_VERSION; }

const char *msi_strerror(int e)
{
    switch (e) {
    case MSI_OK:              return "success";
    case MSI_ERR_USB:         return "USB operation failed";
    case MSI_ERR_NOT_FOUND:   return "device not found";
    case MSI_ERR_ARG:         return "argument out of range";
    case MSI_ERR_BUSY:        return "not allowed while streaming";
    case MSI_ERR_NOMEM:       return "out of memory";
    case MSI_ERR_THREAD:      return "could not start USB thread";
    case MSI_ERR_NO_DEVICE:   return "device disconnected";
    case MSI_ERR_ACCESS:      return "access denied or device in use";
    case MSI_ERR_UNSUPPORTED: return "not supported by this hardware";
    default:                  return "unknown error";
    }
}
