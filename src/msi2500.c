// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * libmsi2500 - userspace driver for Mirics MSi2500 / MSi001 USB SDR receivers.
 *
 * Protocol notes live in docs/research/protocol.md. In short:
 *   - Everything is configured with one vendor control request (0x41) that
 *     writes a 24-bit value into an 8-bit MSi2500 register address.
 *   - Register 9 is a pass-through to the MSi001 tuner's 3-wire bus; the
 *     tuner word is 4 bits of address and 20 bits of data.
 *   - Samples arrive on EP 0x81 in 1024-byte blocks: a 16-byte header whose
 *     first 4 bytes count samples, then 1008 bytes of packed IQ.
 */
#include "msi2500.h"

#include <libusb.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define MSI_VID 0x1df7
#define MSI_PID 0x2500

/* Vendor requests (bRequest), host-to-device, vendor type, device recipient */
#define REQ_WRITE_REG    0x41
#define REQ_START_STREAM 0x43
#define REQ_STOP_STREAM  0x45
#define REQTYPE_OUT      (LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_VENDOR | LIBUSB_RECIPIENT_DEVICE)
#define CTRL_TIMEOUT_MS  1000

#define EP_RX            0x81
#define BLOCK_SIZE       1024
#define BLOCK_HEADER     16
#define BLOCK_PAYLOAD    (BLOCK_SIZE - BLOCK_HEADER)

#define ISO_PACKETS      64    /* packets (microframes) per transfer: 8 ms */
#define NUM_TRANSFERS    32
#define BULK_XFER_SIZE   (16 * BLOCK_SIZE)

#define STALE_SEQ_LIMIT  1000000U      /* first count after START is far below this */

#define F_REF            24000000ULL   /* shared 24 MHz reference */
#define RATE_MIN         1300000U
#define RATE_MAX         12096000U

/* MSi001 band modes (tuner register 0, bits 4..8) */
#define MODE_AM   0x01
#define MODE_VHF  0x02
#define MODE_B3   0x04
#define MODE_B45  0x08
#define MODE_BL   0x10

/* Fixed fractional-N modulus for the tuner synthesizer, see set_tuner(). */
#define TUNER_THRESH 3000U

struct msi_dev {
    libusb_context       *ctx;
    libusb_device_handle *h;

    /* configuration */
    uint32_t     rate;
    msi_format_t fmt_req;     /* what the caller asked for (may be AUTO) */
    msi_format_t fmt;         /* resolved */
    uint64_t     freq_req;
    uint64_t     freq_actual;
    uint32_t     bw_req;      /* 0 = auto */
    uint32_t     bw;
    int          lna_gr, mixer_gr, bb_gr;
    msi_xfer_t   xfer_mode;

    /* streaming */
    pthread_t                 thread;
    atomic_int                running;
    atomic_int                active_xfers;
    struct libusb_transfer   *xfers[NUM_TRANSFERS];
    uint8_t                  *bufs[NUM_TRANSFERS];
    msi_rx_cb                 cb;
    void                     *cb_ctx;
    int16_t                  *out;          /* converted samples for one transfer */
    uint8_t                   carry[BLOCK_SIZE]; /* partial block (bulk mode) */
    size_t                    carry_len;
    uint32_t                  next_seq;
    int                       have_seq;

    int                       debug_seq;    /* MSI_DEBUG_SEQ set: log block headers */
    atomic_int                accepting;    /* 0 until START has been sent */
    _Atomic uint64_t st_samples, st_lost, st_gaps, st_usb_err, st_resyncs;
};

/* ------------------------------------------------------------------------- */
/* Register access                                                            */

static int wreg(msi_dev *d, uint8_t addr, uint32_t val)
{
    uint16_t wValue = (uint16_t)(addr | ((val & 0xff) << 8));
    uint16_t wIndex = (uint16_t)((val >> 8) & 0xffff);
    int r = libusb_control_transfer(d->h, REQTYPE_OUT, REQ_WRITE_REG,
                                    wValue, wIndex, NULL, 0, CTRL_TIMEOUT_MS);
    return r < 0 ? MSI_ERR_USB : MSI_OK;
}

/* Write one 24-bit word to the MSi001 through the MSi2500's register 9. */
static int tuner_write(msi_dev *d, uint32_t word)
{
    return wreg(d, 0x09, word & 0xffffff);
}

static int vendor_cmd(msi_dev *d, uint8_t req)
{
    int r = libusb_control_transfer(d->h, REQTYPE_OUT, req, 0, 0, NULL, 0, CTRL_TIMEOUT_MS);
    return r < 0 ? MSI_ERR_USB : MSI_OK;
}

/* ------------------------------------------------------------------------- */
/* MSi2500: ADC clock and wire format                                         */

static unsigned fmt_pairs_per_block(msi_format_t f)
{
    switch (f) {
    case MSI_FMT_14BIT: return 252;
    case MSI_FMT_12BIT: return 336;
    case MSI_FMT_10BIT: return 384;
    default:            return 504;
    }
}

static msi_format_t resolve_format(msi_format_t req, uint32_t rate)
{
    if (req != MSI_FMT_AUTO)
        return req;
    if (rate <= 6048000)  return MSI_FMT_14BIT;
    if (rate <= 8064000)  return MSI_FMT_12BIT;
    if (rate <= 9216000)  return MSI_FMT_10BIT;
    return MSI_FMT_8BIT;
}

/* Max rate a format can carry: 3 blocks per 125 us microframe. */
static uint32_t fmt_max_rate(msi_format_t f)
{
    return fmt_pairs_per_block(f) * 3U * 8000U;
}

static int set_adc(msi_dev *d)
{
    uint32_t reg7, reg3, reg4, nibble;

    switch (d->fmt) {
    case MSI_FMT_14BIT: reg7 = 0x000094; nibble = 0x1; break;
    case MSI_FMT_12BIT: reg7 = 0x000085; nibble = 0x5; break;
    case MSI_FMT_10BIT: reg7 = 0x0000a5; nibble = 0x9; break;
    default:            reg7 = 0x000c94; nibble = 0xd; break;
    }

    /*
     * ADC clock synthesizer: VCO = rate * div_out * 12, VCO must be >= 202 MHz,
     * div_out in {4,6,...,14}. VCO is compared against 2 * F_REF = 48 MHz:
     * N = VCO / 48 MHz with a 21-bit fraction.
     */
    unsigned div_out;
    uint64_t vco = 0;
    for (div_out = 4; div_out <= 14; div_out += 2) {
        vco = (uint64_t)d->rate * div_out * 12;
        if (vco >= 202000000ULL)
            break;
    }
    if (div_out > 14)
        return MSI_ERR_ARG;

    uint64_t cmp  = 2 * F_REF;
    uint64_t n    = vco / cmp;
    uint64_t frac = ((vco % cmp) << 21) / cmp;   /* 21 bits */

    reg3  = 0x3;                               /* [1:0]  power/enable bits */
    reg3 |= ((div_out / 2 - 1) & 0x7) << 2;    /* [4:2]  output divider */
    reg3 |= ((frac >> 20) & 0x1) << 7;         /* [7]    fraction MSB */
    reg3 |= (n & 0xf) << 8;                    /* [11:8] integer N */
    reg3 |= nibble << 12;                      /* [15:12] format-linked, meaning unknown */
    reg3 |= 1u << 16;                          /* [16]   always set */
    reg4  = frac & 0xfffff;                    /* [19:0] fraction LSBs */

    int r = 0;
    r |= wreg(d, 0x08, 0x006080);
    r |= wreg(d, 0x05, 0x00000c);
    r |= wreg(d, 0x00, 0x000200);
    r |= wreg(d, 0x02, 0x004801);
    r |= wreg(d, 0x08, 0x00f380);
    r |= wreg(d, 0x07, reg7);
    r |= wreg(d, 0x04, reg4);
    r |= wreg(d, 0x03, reg3);
    return r ? MSI_ERR_USB : MSI_OK;
}

/* ------------------------------------------------------------------------- */
/* MSi001 tuner                                                               */

struct band {
    uint64_t upto;      /* use this band while freq < upto */
    uint8_t  mode;
    uint8_t  lo_div;
    uint8_t  upconvert; /* AM path: mixed up by 5 * F_REF = 120 MHz first */
    uint32_t reg8;      /* MSi2500 GPIO word that drives the front-end switches */
};

/* Band plan for MSi3101-style boards (reference design / common clones). */
static const struct band bands[] = {
    {  12000000ULL, MODE_AM,  16, 1, 0x00f780 },
    {  30000000ULL, MODE_AM,  16, 1, 0x00ff80 },
    {  50000000ULL, MODE_AM,  16, 1, 0x00f280 },
    { 108000000ULL, MODE_VHF, 32, 0, 0x00f380 },
    { 250000000ULL, MODE_B3,  16, 0, 0x00fa80 },
    { 330000000ULL, MODE_B3,  16, 0, 0x00f680 },
    { 960000000ULL, MODE_B45,  4, 0, 0x00f380 },
    {2000000001ULL, MODE_BL,   2, 0, 0x00fa80 },
};

static const struct { uint32_t hz; uint8_t code; } bw_table[] = {
    {  200000, 0 }, {  300000, 1 }, {  600000, 2 }, { 1536000, 3 },
    { 5000000, 4 }, { 6000000, 5 }, { 7000000, 6 }, { 8000000, 7 },
};

static uint8_t pick_bw(msi_dev *d)
{
    uint32_t want = d->bw_req ? d->bw_req : d->rate;
    /* auto: widest filter that still fits inside the sample rate */
    size_t i, best = 0;
    for (i = 0; i < sizeof bw_table / sizeof bw_table[0]; i++) {
        if (d->bw_req) {
            if (bw_table[i].hz >= want) { best = i; break; }
            best = i;
        } else if (bw_table[i].hz <= want) {
            best = i;
        }
    }
    d->bw = bw_table[best].hz;
    return bw_table[best].code;
}

static int set_gain_regs(msi_dev *d, const struct band *b)
{
    uint32_t reg1 = 0x1;
    reg1 |= (uint32_t)(d->bb_gr & 0x3f) << 4;               /* baseband GR, 0..59 dB */
    if (b->mode == MODE_AM)
        reg1 |= (uint32_t)(d->lna_gr ? 0x3 : 0x0) << 10;    /* AM mix-buffer GR */
    reg1 |= (uint32_t)(d->mixer_gr & 1) << 12;              /* mixer GR, 19 dB */
    if (b->mode != MODE_AM)
        reg1 |= (uint32_t)(d->lna_gr & 1) << 13;            /* LNA GR, 24 dB */
    reg1 |= 4u << 14;                                       /* DC offset calibration mode */

    uint32_t reg6 = 0x6 | (63u << 4) | (4095u << 10);       /* DC tracking params */

    int r = tuner_write(d, reg1) | tuner_write(d, reg6);
    return r ? MSI_ERR_USB : MSI_OK;
}

static const struct band *band_for(uint64_t f)
{
    for (size_t i = 0; i < sizeof bands / sizeof bands[0]; i++)
        if (f < bands[i].upto)
            return &bands[i];
    return NULL;
}

static int set_tuner(msi_dev *d)
{
    const struct band *b = band_for(d->freq_req);
    if (!b)
        return MSI_ERR_ARG;

    uint64_t offset = b->upconvert ? 5 * F_REF : 0;
    uint64_t lo     = d->freq_req + offset;

    /*
     * RF synthesizer: VCO = LO * lo_div, compared against 4 * F_REF = 96 MHz.
     *   VCO / 96 MHz = N + (frac + afc / 4096) / thresh
     * We keep thresh fixed and resolve everything below one 'frac' step with
     * the 12-bit AFC field, which gives sub-hertz tuning resolution.
     */
    const uint64_t cmp = 4 * F_REF;
    uint64_t vco  = lo * b->lo_div;
    uint64_t n    = vco / cmp;
    uint64_t rem  = vco % cmp;
    uint64_t unit = (uint64_t)TUNER_THRESH * 4096;            /* steps per comparison period */
    uint64_t x    = (rem * unit + cmp / 2) / cmp;              /* rounded */
    if (x >= unit) { x -= unit; n++; }
    uint64_t frac = x / 4096;
    uint64_t afc  = x % 4096;

    if (n > 63)
        return MSI_ERR_ARG;

    /* what we actually tuned to */
    uint64_t vco_act = n * cmp + (x * cmp) / unit;
    d->freq_actual   = vco_act / b->lo_div - offset;

    uint8_t bwcode = pick_bw(d);

    uint32_t reg0 = 0x0;
    reg0 |= (uint32_t)b->mode << 4;
    if (b->upconvert)
        reg0 |= 1u << 9;           /* up-convert mixer on */
    reg0 |= 1u << 10;              /* RF synthesizer on */
    if (b->mode == MODE_AM)
        reg0 |= 1u << 11;          /* AM port 2 */
    reg0 |= 3u << 12;              /* IF mode: zero IF */
    reg0 |= (uint32_t)bwcode << 14;
    reg0 |= 2u << 17;              /* crystal: 24 MHz */

    uint32_t reg5 = 0x5 | ((uint32_t)TUNER_THRESH << 4) | (0x28u << 16);
    uint32_t reg2 = 0x2 | ((uint32_t)frac << 4) | ((uint32_t)n << 16);
    uint32_t reg3 = 0x3 | ((uint32_t)afc << 4);

    int r = 0;
    uint32_t reg8 = b->reg8;
    const char *ov = getenv("MSI_REG8");          /* research override for front-end GPIO word */
    if (ov) reg8 = (uint32_t)strtoul(ov, NULL, 16);
    r |= wreg(d, 0x08, reg8);
    r |= tuner_write(d, 0x00000e);
    r |= tuner_write(d, reg3);
    r |= tuner_write(d, reg0);
    r |= tuner_write(d, reg5);
    r |= tuner_write(d, reg2);
    r |= tuner_write(d, 0x00000d);
    if (r)
        return MSI_ERR_USB;
    return set_gain_regs(d, b);
}

/* ------------------------------------------------------------------------- */
/* Sample unpacking                                                           */

/* Convert one 1024-byte block; returns complex samples written to out. */
static size_t unpack_block(msi_dev *d, const uint8_t *blk, int16_t *out)
{
    uint32_t seq = (uint32_t)blk[0] | (uint32_t)blk[1] << 8 |
                   (uint32_t)blk[2] << 16 | (uint32_t)blk[3] << 24;
    unsigned pairs = fmt_pairs_per_block(d->fmt);

    /*
     * The device restarts its sample counter at START. Blocks still queued
     * from a previous run carry a large count (and possibly another format),
     * so drop everything until a freshly started counter shows up.
     */
    if (!d->have_seq && seq > STALE_SEQ_LIMIT)
        return 0;

    if (d->debug_seq) {
        static unsigned dbg_count;
        if (dbg_count++ < 400 || (d->have_seq && seq != d->next_seq))
            fprintf(stderr, "blk seq=%08x expect=%08x diff=%d hdr=%02x%02x%02x%02x %02x%02x%02x%02x%02x%02x%02x%02x\n",
                    seq, d->next_seq, (int)(seq - d->next_seq), blk[4], blk[5], blk[6], blk[7],
                    blk[8], blk[9], blk[10], blk[11], blk[12], blk[13], blk[14], blk[15]);
    }
    if (d->have_seq && seq != d->next_seq) {
        int32_t diff = (int32_t)(seq - d->next_seq);
        if (diff > 0) {
            d->st_lost += (uint64_t)diff;
            d->st_gaps++;
        } else {
            d->st_resyncs++;   /* counter went backwards: the device restarted its count */
        }
    }
    d->next_seq = seq + pairs;
    d->have_seq = 1;

    const uint8_t *p = blk + BLOCK_HEADER;
    size_t k = 0;

    switch (d->fmt) {
    case MSI_FMT_8BIT:
        for (unsigned i = 0; i < 2 * pairs; i++)
            out[k++] = (int16_t)((int8_t)p[i] * 256);
        break;

    case MSI_FMT_14BIT:
        /* 14-bit two's complement in the low bits of a little-endian 16-bit word */
        for (unsigned i = 0; i < 2 * pairs; i++, p += 2) {
            uint16_t raw = (uint16_t)(p[0] | p[1] << 8);
            out[k++] = (int16_t)(uint16_t)(raw << 2);
        }
        break;

    case MSI_FMT_12BIT:
        /* I and Q packed as 2 x 12 bits in 3 bytes */
        for (unsigned i = 0; i < pairs; i++, p += 3) {
            uint16_t iv = (uint16_t)(p[0] | (p[1] & 0x0f) << 8);
            uint16_t qv = (uint16_t)((p[1] >> 4) | p[2] << 4);
            out[k++] = (int16_t)(uint16_t)(iv << 4);
            out[k++] = (int16_t)(uint16_t)(qv << 4);
        }
        break;

    case MSI_FMT_10BIT:
        /*
         * 6 chunks of: 16 groups x 10 bytes (8 x 10-bit values per group),
         * then a 32-bit word holding a 2-bit scale code per group.
         * Code 0: value is at the top of a 12-bit range scaled down by 4,
         * code 1: by 2, code 2/3: unscaled. Net effect: extra dynamic range.
         */
        for (int c = 0; c < 6; c++) {
            const uint8_t *ctl = p + 160;
            uint32_t codes = (uint32_t)ctl[0] | (uint32_t)ctl[1] << 8 |
                             (uint32_t)ctl[2] << 16 | (uint32_t)ctl[3] << 24;
            for (int g = 0; g < 16; g++, p += 10) {
                unsigned code = (codes >> (2 * g)) & 0x3;
                unsigned shift = code == 0 ? 4 : code == 1 ? 5 : 6;
                uint64_t bits = 0;
                for (int b = 0; b < 5; b++)
                    bits |= (uint64_t)p[b] << (8 * b);
                for (int s = 0; s < 4; s++) {
                    uint16_t v = (uint16_t)((bits >> (10 * s)) & 0x3ff);
                    out[k++] = (int16_t)((int16_t)(uint16_t)(v << 6) >> (6 - shift));
                }
                bits = 0;
                for (int b = 0; b < 5; b++)
                    bits |= (uint64_t)p[5 + b] << (8 * b);
                for (int s = 0; s < 4; s++) {
                    uint16_t v = (uint16_t)((bits >> (10 * s)) & 0x3ff);
                    out[k++] = (int16_t)((int16_t)(uint16_t)(v << 6) >> (6 - shift));
                }
            }
            p += 4;
        }
        break;

    default:
        break;
    }
    return k / 2;
}

/* Feed raw bytes (any length); full blocks are unpacked and delivered. */
static void consume(msi_dev *d, const uint8_t *buf, size_t len)
{
    size_t n = 0;

    /* Anything that arrives before START is stale FIFO content from a previous run. */
    if (!atomic_load(&d->accepting))
        return;

    if (d->carry_len) {
        size_t need = BLOCK_SIZE - d->carry_len;
        size_t take = len < need ? len : need;
        memcpy(d->carry + d->carry_len, buf, take);
        d->carry_len += take;
        buf += take;
        len -= take;
        if (d->carry_len == BLOCK_SIZE) {
            n += unpack_block(d, d->carry, d->out + 2 * n);
            d->carry_len = 0;
        }
    }
    while (len >= BLOCK_SIZE) {
        n += unpack_block(d, buf, d->out + 2 * n);
        buf += BLOCK_SIZE;
        len -= BLOCK_SIZE;
    }
    if (len) {
        memcpy(d->carry, buf, len);
        d->carry_len = len;
    }
    if (n) {
        d->st_samples += n;
        if (d->cb)
            d->cb(d->out, n, d->cb_ctx);
    }
}

/* ------------------------------------------------------------------------- */
/* Streaming                                                                  */

static void LIBUSB_CALL xfer_done(struct libusb_transfer *t)
{
    msi_dev *d = t->user_data;

    if (t->status == LIBUSB_TRANSFER_COMPLETED) {
        if (t->type == LIBUSB_TRANSFER_TYPE_ISOCHRONOUS) {
            for (int i = 0; i < t->num_iso_packets; i++) {
                struct libusb_iso_packet_descriptor *pd = &t->iso_packet_desc[i];
                if (pd->status != LIBUSB_TRANSFER_COMPLETED) {
                    d->st_usb_err++;
                    continue;
                }
                if (pd->actual_length)
                    consume(d, libusb_get_iso_packet_buffer_simple(t, (unsigned)i),
                            pd->actual_length);
            }
        } else {
            consume(d, t->buffer, (size_t)t->actual_length);
        }
    } else if (t->status != LIBUSB_TRANSFER_CANCELLED) {
        d->st_usb_err++;
    }

    if (atomic_load(&d->running) && t->status != LIBUSB_TRANSFER_CANCELLED &&
        t->status != LIBUSB_TRANSFER_NO_DEVICE) {
        if (libusb_submit_transfer(t) == 0)
            return;
        d->st_usb_err++;
    }
    atomic_fetch_sub(&d->active_xfers, 1);
}

static void *event_thread(void *arg)
{
    msi_dev *d = arg;
    struct timeval tv = { 0, 100000 };
    while (atomic_load(&d->running) || atomic_load(&d->active_xfers) > 0)
        libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
    return NULL;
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

int msi_start_rx(msi_dev *d, msi_rx_cb cb, void *ctx)
{
    if (!d) return MSI_ERR_ARG;
    if (atomic_load(&d->running)) return MSI_ERR_BUSY;

    int alt = d->xfer_mode == MSI_XFER_BULK ? 3 : 1;
    if (libusb_set_interface_alt_setting(d->h, 0, alt) != 0)
        return MSI_ERR_USB;

    int r = set_adc(d);
    if (!r) r = set_tuner(d);
    if (r) return r;

    size_t xfer_len;
    int iso_pkt = 0;
    if (d->xfer_mode == MSI_XFER_ISOC) {
        iso_pkt = libusb_get_max_iso_packet_size(libusb_get_device(d->h), EP_RX);
        if (iso_pkt <= 0) iso_pkt = 3 * BLOCK_SIZE;
        xfer_len = (size_t)iso_pkt * ISO_PACKETS;
    } else {
        xfer_len = BULK_XFER_SIZE;
    }

    /* worst case: every byte is payload of 8-bit samples -> 1 int16 per byte, plus one carried block */
    d->out = malloc((xfer_len + BLOCK_SIZE) * sizeof(int16_t));
    if (!d->out) return MSI_ERR_NOMEM;

    for (int i = 0; i < NUM_TRANSFERS; i++) {
        d->bufs[i]  = malloc(xfer_len);
        d->xfers[i] = libusb_alloc_transfer(d->xfer_mode == MSI_XFER_ISOC ? ISO_PACKETS : 0);
        if (!d->bufs[i] || !d->xfers[i]) { free_xfers(d); return MSI_ERR_NOMEM; }
        if (d->xfer_mode == MSI_XFER_ISOC) {
            libusb_fill_iso_transfer(d->xfers[i], d->h, EP_RX, d->bufs[i], (int)xfer_len,
                                     ISO_PACKETS, xfer_done, d, 1000);
            libusb_set_iso_packet_lengths(d->xfers[i], (unsigned)iso_pkt);
        } else {
            libusb_fill_bulk_transfer(d->xfers[i], d->h, EP_RX, d->bufs[i], (int)xfer_len,
                                      xfer_done, d, 1000);
        }
    }

    d->cb = cb;
    d->cb_ctx = ctx;
    d->carry_len = 0;
    d->have_seq = 0;
    atomic_store(&d->running, 1);
    atomic_store(&d->active_xfers, 0);

    for (int i = 0; i < NUM_TRANSFERS; i++) {
        if (libusb_submit_transfer(d->xfers[i]) == 0)
            atomic_fetch_add(&d->active_xfers, 1);
    }
    if (atomic_load(&d->active_xfers) == 0) {
        atomic_store(&d->running, 0);
        free_xfers(d);
        return MSI_ERR_USB;
    }

    if (pthread_create(&d->thread, NULL, event_thread, d) != 0) {
        atomic_store(&d->running, 0);
        for (int i = 0; i < NUM_TRANSFERS; i++) libusb_cancel_transfer(d->xfers[i]);
        while (atomic_load(&d->active_xfers) > 0) {
            struct timeval tv = { 0, 100000 };
            libusb_handle_events_timeout_completed(d->ctx, &tv, NULL);
        }
        free_xfers(d);
        return MSI_ERR_THREAD;
    }

    atomic_store(&d->accepting, 1);
    if (vendor_cmd(d, REQ_START_STREAM) != MSI_OK) {
        msi_stop_rx(d);
        return MSI_ERR_USB;
    }
    return MSI_OK;
}

int msi_stop_rx(msi_dev *d)
{
    if (!d) return MSI_ERR_ARG;
    if (!atomic_load(&d->running)) return MSI_ERR_BUSY;

    atomic_store(&d->running, 0);
    atomic_store(&d->accepting, 0);
    for (int i = 0; i < NUM_TRANSFERS; i++)
        if (d->xfers[i]) libusb_cancel_transfer(d->xfers[i]);
    pthread_join(d->thread, NULL);
    free_xfers(d);

    usleep(20000);  /* the device needs a moment before it accepts STOP */
    vendor_cmd(d, REQ_STOP_STREAM);
    wreg(d, 0x03, 0x010000);  /* put the USB interface / ADC to sleep */
    libusb_set_interface_alt_setting(d->h, 0, 0);
    return MSI_OK;
}

void msi_get_stats(const msi_dev *d, msi_stats_t *s)
{
    if (!d || !s) return;
    s->samples      = d->st_samples;
    s->samples_lost = d->st_lost;
    s->gap_events   = d->st_gaps;
    s->usb_errors   = d->st_usb_err;
    s->resyncs      = d->st_resyncs;
}

/* ------------------------------------------------------------------------- */
/* Public configuration                                                       */

int msi_set_sample_rate(msi_dev *d, uint32_t rate)
{
    if (!d || rate < RATE_MIN || rate > RATE_MAX) return MSI_ERR_ARG;
    if (atomic_load(&d->running)) return MSI_ERR_BUSY;
    msi_format_t f = resolve_format(d->fmt_req, rate);
    if (rate > fmt_max_rate(f)) return MSI_ERR_ARG;
    d->rate = rate;
    d->fmt = f;
    return MSI_OK;
}

uint32_t msi_get_sample_rate(const msi_dev *d) { return d ? d->rate : 0; }

int msi_set_format(msi_dev *d, msi_format_t fmt)
{
    if (!d || fmt < MSI_FMT_AUTO || fmt > MSI_FMT_8BIT) return MSI_ERR_ARG;
    if (atomic_load(&d->running)) return MSI_ERR_BUSY;
    msi_format_t f = resolve_format(fmt, d->rate);
    if (d->rate > fmt_max_rate(f)) return MSI_ERR_ARG;
    d->fmt_req = fmt;
    d->fmt = f;
    return MSI_OK;
}

msi_format_t msi_get_format(const msi_dev *d) { return d ? d->fmt : MSI_FMT_AUTO; }

int msi_set_frequency(msi_dev *d, uint64_t f)
{
    if (!d || !band_for(f) || f < 100000) return MSI_ERR_ARG;
    uint64_t old = d->freq_req;
    d->freq_req = f;
    if (!atomic_load(&d->running))
        return MSI_OK;   /* applied on start */
    int r = set_tuner(d);
    if (r) d->freq_req = old;
    return r;
}

uint64_t msi_get_frequency(const msi_dev *d) { return d ? d->freq_actual : 0; }

int msi_set_bandwidth(msi_dev *d, uint32_t bw)
{
    if (!d || bw > 8000000) return MSI_ERR_ARG;
    d->bw_req = bw;
    if (!atomic_load(&d->running)) { pick_bw(d); return MSI_OK; }
    return set_tuner(d);
}

uint32_t msi_get_bandwidth(const msi_dev *d) { return d ? d->bw : 0; }

int msi_set_gain_reduction(msi_dev *d, int lna_on, int mixer_on, int bb)
{
    if (!d || bb < 0 || bb > 59) return MSI_ERR_ARG;
    d->lna_gr = lna_on ? 1 : 0;
    d->mixer_gr = mixer_on ? 1 : 0;
    d->bb_gr = bb;
    if (!atomic_load(&d->running)) return MSI_OK;
    const struct band *b = band_for(d->freq_req);
    return b ? set_gain_regs(d, b) : MSI_ERR_ARG;
}

/* 0..102 dB; spend baseband first, then mixer, then LNA. */
int msi_set_gain(msi_dev *d, int gain)
{
    if (!d) return MSI_ERR_ARG;
    if (gain < 0) gain = 0;
    if (gain > 102) gain = 102;
    int gr = 102 - gain, lna = 0, mix = 0;
    if (gr > 59) { mix = 1; gr -= 19; }
    if (gr > 59) { lna = 1; gr -= 24; }
    if (gr > 59) gr = 59;
    return msi_set_gain_reduction(d, lna, mix, gr);
}

int msi_get_gain(const msi_dev *d)
{
    if (!d) return 0;
    return 102 - d->bb_gr - 19 * d->mixer_gr - 24 * d->lna_gr;
}

int msi_set_transfer(msi_dev *d, msi_xfer_t mode)
{
    if (!d || (mode != MSI_XFER_ISOC && mode != MSI_XFER_BULK)) return MSI_ERR_ARG;
    if (atomic_load(&d->running)) return MSI_ERR_BUSY;
    d->xfer_mode = mode;
    return MSI_OK;
}

/* ------------------------------------------------------------------------- */
/* Discovery and lifetime                                                     */

int msi_device_count(void)
{
    libusb_context *ctx;
    libusb_device **list;
    int count = 0;
    if (libusb_init(&ctx) != 0) return 0;
    ssize_t n = libusb_get_device_list(ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) == 0 &&
            dd.idVendor == MSI_VID && dd.idProduct == MSI_PID)
            count++;
    }
    if (n >= 0) libusb_free_device_list(list, 1);
    libusb_exit(ctx);
    return count;
}

int msi_open(msi_dev **out, unsigned index)
{
    if (!out) return MSI_ERR_ARG;
    *out = NULL;

    msi_dev *d = calloc(1, sizeof *d);
    if (!d) return MSI_ERR_NOMEM;
    if (libusb_init(&d->ctx) != 0) { free(d); return MSI_ERR_USB; }

    libusb_device **list;
    libusb_device *found = NULL;
    unsigned seen = 0;
    ssize_t n = libusb_get_device_list(d->ctx, &list);
    for (ssize_t i = 0; i < n; i++) {
        struct libusb_device_descriptor dd;
        if (libusb_get_device_descriptor(list[i], &dd) == 0 &&
            dd.idVendor == MSI_VID && dd.idProduct == MSI_PID) {
            if (seen++ == index) { found = list[i]; break; }
        }
    }
    int r = MSI_ERR_NOT_FOUND;
    if (found)
        r = libusb_open(found, &d->h) == 0 ? MSI_OK : MSI_ERR_USB;
    if (n >= 0) libusb_free_device_list(list, 1);
    if (r) { libusb_exit(d->ctx); free(d); return r; }

    if (libusb_kernel_driver_active(d->h, 0) == 1)
        libusb_detach_kernel_driver(d->h, 0);
    if (libusb_claim_interface(d->h, 0) != 0) {
        libusb_close(d->h);
        libusb_exit(d->ctx);
        free(d);
        return MSI_ERR_USB;
    }
    libusb_set_interface_alt_setting(d->h, 0, 0);

    d->debug_seq = getenv("MSI_DEBUG_SEQ") != NULL;
    d->fmt_req   = MSI_FMT_AUTO;
    d->rate      = 2048000;
    d->fmt       = resolve_format(d->fmt_req, d->rate);
    d->freq_req  = 100000000ULL;
    d->xfer_mode = MSI_XFER_ISOC;
    msi_set_gain(d, 50);
    pick_bw(d);

    *out = d;
    return MSI_OK;
}

void msi_close(msi_dev *d)
{
    if (!d) return;
    if (atomic_load(&d->running))
        msi_stop_rx(d);
    tuner_write(d, 0x000000);  /* tuner standby */
    libusb_release_interface(d->h, 0);
    libusb_close(d->h);
    libusb_exit(d->ctx);
    free(d);
}

const char *msi_strerror(int e)
{
    switch (e) {
    case MSI_OK:            return "ok";
    case MSI_ERR_USB:       return "USB transfer failed";
    case MSI_ERR_NOT_FOUND: return "device not found";
    case MSI_ERR_ARG:       return "argument out of range";
    case MSI_ERR_BUSY:      return "invalid while streaming state";
    case MSI_ERR_NOMEM:     return "out of memory";
    case MSI_ERR_THREAD:    return "could not start USB thread";
    default:                return "unknown error";
    }
}
