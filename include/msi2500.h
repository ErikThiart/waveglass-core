// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * libmsi2500 - userspace driver for Mirics MSi2500 / MSi001 USB SDR receivers.
 *
 * The MSi2500 is a USB 2.0 bridge with a dual ADC; the MSi001 is the RF tuner
 * behind it, programmed over an SPI bus that the MSi2500 exposes as register 9.
 * This library talks to both through libusb, so it needs no kernel driver.
 *
 * Samples are delivered as interleaved signed 16-bit I/Q, left-justified, so
 * full scale is +/-32767 regardless of the ADC packing format in use.
 */
#ifndef MSI2500_H
#define MSI2500_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MSI2500_VERSION "0.1.0"

typedef struct msi_dev msi_dev;

/* Error codes. All are negative; 0 means success. */
enum {
    MSI_OK            =  0,
    MSI_ERR_USB       = -1,  /* libusb call failed */
    MSI_ERR_NOT_FOUND = -2,  /* no device at that index */
    MSI_ERR_ARG       = -3,  /* argument out of range */
    MSI_ERR_BUSY      = -4,  /* streaming already running, or not running */
    MSI_ERR_NOMEM     = -5,
    MSI_ERR_THREAD    = -6,
};

/* How samples come off the device. */
typedef enum {
    MSI_XFER_ISOC = 0,  /* alt setting 1: isochronous, 3 x 1024 bytes per microframe */
    MSI_XFER_BULK = 1,  /* alt setting 3: bulk, 512 byte packets */
} msi_xfer_t;

/* ADC packing format on the wire. AUTO picks the deepest format the rate allows. */
typedef enum {
    MSI_FMT_AUTO = 0,
    MSI_FMT_14BIT,  /* 252 IQ pairs per 1024 byte block, max  6.048 MS/s */
    MSI_FMT_12BIT,  /* 336 IQ pairs per block,              max  8.064 MS/s */
    MSI_FMT_10BIT,  /* 384 IQ pairs per block (10 bit + 2 bit shift), max 9.216 MS/s */
    MSI_FMT_8BIT,   /* 504 IQ pairs per block,              max 12.096 MS/s */
} msi_format_t;

/* Running counters, updated by the streaming thread. */
typedef struct {
    uint64_t samples;         /* complex samples delivered */
    uint64_t samples_lost;    /* gaps detected from the block sequence counter */
    uint64_t gap_events;      /* how many gaps were seen */
    uint64_t usb_errors;      /* failed packets/transfers */
    uint64_t resyncs;         /* sequence counter jumped backwards (device restarted count) */
} msi_stats_t;

/*
 * Receive callback. Runs on the library's USB thread; keep it short.
 * iq points to 2*n int16 values (I0, Q0, I1, Q1, ...).
 */
typedef void (*msi_rx_cb)(const int16_t *iq, size_t n, void *ctx);

/* Discovery */
int         msi_device_count(void);

/* Lifetime */
int         msi_open(msi_dev **out, unsigned index);
void        msi_close(msi_dev *dev);

/*
 * Configuration. Frequency, bandwidth and gain can change while streaming.
 * Sample rate and format change the wire layout, so they return
 * MSI_ERR_BUSY while streaming: stop, change, start again.
 */
int         msi_set_sample_rate(msi_dev *dev, uint32_t rate_hz);  /* 1.3 - 12.096 MS/s */
uint32_t    msi_get_sample_rate(const msi_dev *dev);
int         msi_set_format(msi_dev *dev, msi_format_t fmt);
msi_format_t msi_get_format(const msi_dev *dev);       /* resolved format, never AUTO */

int         msi_set_frequency(msi_dev *dev, uint64_t freq_hz);   /* ~150 kHz - 2 GHz with gaps */
uint64_t    msi_get_frequency(const msi_dev *dev);    /* what the synthesizer actually hit */

int         msi_set_bandwidth(msi_dev *dev, uint32_t bw_hz);      /* 0 = follow sample rate */
uint32_t    msi_get_bandwidth(const msi_dev *dev);

/*
 * Gain. The MSi001 works in gain *reduction*: LNA (24 dB step), mixer
 * (19 dB step) and baseband (0..59 dB). msi_set_gain() maps a single figure
 * in dB (0 = everything attenuated, 102 = nothing attenuated) onto those.
 */
int         msi_set_gain_reduction(msi_dev *dev, int lna_on, int mixer_on, int baseband_db);
int         msi_set_gain(msi_dev *dev, int gain_db);
int         msi_get_gain(const msi_dev *dev);

int         msi_set_transfer(msi_dev *dev, msi_xfer_t mode);   /* only while stopped */

/* Streaming */
int         msi_start_rx(msi_dev *dev, msi_rx_cb cb, void *ctx);
int         msi_stop_rx(msi_dev *dev);
void        msi_get_stats(const msi_dev *dev, msi_stats_t *out);

const char *msi_strerror(int err);

#ifdef __cplusplus
}
#endif
#endif /* MSI2500_H */
