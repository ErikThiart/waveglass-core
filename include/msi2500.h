// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/**
 * @file msi2500.h
 * libmsi2500 (Waveglass Core): userspace driver for Mirics MSi2500 / MSi001 USB SDR receivers
 * (USB 1df7:2500: SDRplay RSP1 and the "MSI.SDR" family of clones).
 *
 * The MSi2500 is a USB 2.0 bridge with a dual ADC; the MSi001 is the RF tuner
 * behind it, programmed through a serial bus that the MSi2500 exposes as a
 * register. The library talks to both through libusb, so it needs no kernel
 * driver on macOS, and detaches the in-tree driver on Linux.
 *
 * Samples are delivered as interleaved signed 16-bit I/Q, left-justified:
 * full scale is +/-32767 regardless of the wire format in use.
 *
 * Threading: every function may be called from any thread. A device handle
 * serialises its own calls internally. The receive and event callbacks run
 * on the library's USB thread; they must return quickly and must not call
 * msi_stop_rx() or msi_close() on the same device.
 *
 * API stability: from 1.0.0, functions and types in this header follow
 * semantic versioning. Additions bump the minor version; nothing is removed
 * or changed incompatibly without a major version bump.
 */
#ifndef MSI2500_H
#define MSI2500_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define MSI2500_VERSION_MAJOR 1
#define MSI2500_VERSION_MINOR 0
#define MSI2500_VERSION_PATCH 3
#define MSI2500_VERSION       "1.0.3"

#if defined(_WIN32)
#  define MSI_API __declspec(dllexport)
#elif defined(__GNUC__)
#  define MSI_API __attribute__((visibility("default")))
#else
#  define MSI_API
#endif

/** Opaque device handle. */
typedef struct msi_dev msi_dev;

/** Error codes. All are negative; 0 means success. */
enum {
    MSI_OK              =  0,
    MSI_ERR_USB         = -1,  /**< a USB operation failed */
    MSI_ERR_NOT_FOUND   = -2,  /**< no device at that index or path */
    MSI_ERR_ARG         = -3,  /**< argument out of range */
    MSI_ERR_BUSY        = -4,  /**< not allowed in the current streaming state */
    MSI_ERR_NOMEM       = -5,
    MSI_ERR_THREAD      = -6,
    MSI_ERR_NO_DEVICE   = -7,  /**< the device was unplugged */
    MSI_ERR_ACCESS      = -8,  /**< permission denied, or claimed by another process */
    MSI_ERR_UNSUPPORTED = -9,  /**< not supported by this hardware */
};

/** Transfer mode. */
typedef enum {
    MSI_XFER_ISOC = 0,  /**< isochronous, 3 x 1024 bytes per microframe (default, recommended) */
    MSI_XFER_BULK = 1,  /**< bulk. Not supported: msi_set_transfer() returns MSI_ERR_UNSUPPORTED (see docs/API.md) */
} msi_xfer_t;

/** ADC packing format on the wire. AUTO picks the deepest format the rate allows. */
typedef enum {
    MSI_FMT_AUTO = 0,
    MSI_FMT_14BIT,  /**< 252 IQ pairs per block, up to  6.048 MS/s */
    MSI_FMT_12BIT,  /**< 336 IQ pairs per block, up to  8.064 MS/s */
    MSI_FMT_10BIT,  /**< 384 IQ pairs per block (10 bit + 2 bit scale), up to 9.216 MS/s */
    MSI_FMT_8BIT,   /**< 504 IQ pairs per block, up to 12.096 MS/s */
} msi_format_t;

/** Streaming state of a handle. */
typedef enum {
    MSI_STATE_IDLE = 0,       /**< open, not streaming */
    MSI_STATE_STREAMING,      /**< samples flowing */
    MSI_STATE_RECOVERING,     /**< stream stalled; the library is restarting it */
    MSI_STATE_FAILED,         /**< streaming stopped after an unrecoverable error */
    MSI_STATE_DISCONNECTED,   /**< device unplugged; only msi_close() is useful now */
} msi_state_t;

/** Events reported to the event callback. */
typedef enum {
    MSI_EVENT_STALL = 1,      /**< no samples for the stall timeout; a restart follows */
    MSI_EVENT_RECOVERED,      /**< streaming resumed after a stall */
    MSI_EVENT_FAILED,         /**< recovery gave up; the state is MSI_STATE_FAILED */
    MSI_EVENT_DISCONNECTED,   /**< the device was unplugged */
} msi_event_t;

/** Counters for the current (or last) run; reset by msi_start_rx(). */
typedef struct {
    uint64_t samples;         /**< complex samples delivered */
    uint64_t samples_lost;    /**< gaps detected from the device's sample counter */
    uint64_t gap_events;      /**< number of gaps */
    uint64_t resyncs;         /**< sample counter jumped backwards (device restarted its count) */
    uint64_t stale_blocks;    /**< blocks dropped as left over from a previous run */
    uint64_t startup_blocks;  /**< blocks held back until the stream ran contiguously */
    uint64_t usb_errors;      /**< failed packets or transfers */
    uint64_t stalls;          /**< stall events */
    uint64_t restarts;        /**< successful automatic restarts */
} msi_stats_t;

/** Identity of an attached device. */
typedef struct {
    char     path[32];        /**< stable USB topology path, e.g. "1-1.2" (bus-port.port) */
    uint8_t  bus;
    uint8_t  address;
    uint16_t vid, pid;
} msi_device_info_t;

/**
 * Receive callback: iq points to 2*n int16 values (I0, Q0, I1, Q1, ...).
 * Valid only for the duration of the call.
 */
typedef void (*msi_rx_cb)(const int16_t *iq, size_t n, void *ctx);

/** Event callback. */
typedef void (*msi_event_cb)(msi_dev *dev, msi_event_t event, void *ctx);

/* ---- library ------------------------------------------------------------ */

/** Version string of the library that is actually loaded. */
MSI_API const char *msi_version(void);
/** Human-readable text for an error code. */
MSI_API const char *msi_strerror(int err);

/* ---- discovery ---------------------------------------------------------- */

/** Number of attached receivers. */
MSI_API int msi_device_count(void);
/**
 * Fill up to max entries; returns the number of devices found (which may be
 * larger than max) or a negative error.
 */
MSI_API int msi_list_devices(msi_device_info_t *list, int max);

/**
 * Plug and unplug monitor. cb runs on the monitor's own thread as receivers
 * arrive (arrived = 1) and leave (arrived = 0); receivers already attached
 * are reported as arrivals when the monitor starts. Uses the platform's
 * hotplug events where libusb has them (macOS, Linux) and otherwise compares
 * the device list twice a second. A receiver that has just arrived may need a
 * moment before msi_open() succeeds. The callback may call msi_list_devices()
 * and msi_open(), but not msi_monitor_stop().
 */
typedef struct msi_monitor msi_monitor;
typedef void (*msi_hotplug_cb)(int arrived, const msi_device_info_t *info, void *ctx);
MSI_API int  msi_monitor_start(msi_monitor **out, msi_hotplug_cb cb, void *ctx);
MSI_API void msi_monitor_stop(msi_monitor *m);

/* ---- lifetime ----------------------------------------------------------- */

/** Open the index-th receiver (0-based, order of msi_list_devices). */
MSI_API int  msi_open(msi_dev **out, unsigned index);
/** Open a receiver by its USB topology path (see msi_device_info_t.path). */
MSI_API int  msi_open_path(msi_dev **out, const char *path);
/**
 * Stop streaming if needed, put the hardware to sleep and free the handle.
 * Whenever a handle is not streaming (after msi_open() and msi_stop_rx() too)
 * the tuner is in standby and the ADC asleep; msi_start_rx() wakes them.
 */
MSI_API void msi_close(msi_dev *dev);
/** Device information for an open handle. */
MSI_API int  msi_get_device_info(msi_dev *dev, msi_device_info_t *info);

/* ---- configuration ------------------------------------------------------ */
/*
 * Frequency, bandwidth, gain and ppm can change while streaming. Sample rate,
 * format and transfer mode change the wire layout and return MSI_ERR_BUSY
 * while streaming: stop, change, start again.
 */

MSI_API int          msi_set_sample_rate(msi_dev *dev, uint32_t rate_hz);   /**< 1.3 - 12.096 MS/s */
MSI_API uint32_t     msi_get_sample_rate(msi_dev *dev);                      /**< as requested */
MSI_API double       msi_get_actual_sample_rate(msi_dev *dev);               /**< as synthesized, ppm-corrected */
MSI_API int          msi_set_format(msi_dev *dev, msi_format_t fmt);
MSI_API msi_format_t msi_get_format(msi_dev *dev);                           /**< resolved, never AUTO */

/**
 * 100 kHz - 2 GHz, except 250 - 420 MHz, which the MSi001 cannot tune
 * (MSI_ERR_UNSUPPORTED). msi_frequency_supported() checks without a device.
 */
MSI_API int          msi_set_frequency(msi_dev *dev, uint64_t freq_hz);
MSI_API int          msi_frequency_supported(uint64_t freq_hz);              /**< 1 if tunable, else 0 */
MSI_API uint64_t     msi_get_frequency(msi_dev *dev);                        /**< as requested */
MSI_API double       msi_get_actual_frequency(msi_dev *dev);                 /**< as synthesized */

/**
 * Crystal error correction in parts per million (positive: the crystal runs
 * fast). Corrects both tuning and sample rate. Range +/-200.
 */
MSI_API int          msi_set_ppm(msi_dev *dev, double ppm);
MSI_API double       msi_get_ppm(msi_dev *dev);

/**
 * Analogue IF filter in the tuner, ahead of the ADC. 0 (the default) picks the
 * widest filter that fits the sample rate. Otherwise the narrowest filter at
 * least bw_hz wide is used: 200 kHz, 300 kHz, 600 kHz, 1.536, 5, 6, 7 or 8 MHz.
 * A narrow filter keeps strong signals outside the channel of interest away
 * from the ADC, so the gain can go higher before it clips; the spectrum
 * outside the filter then shows only its skirts. Can change while streaming.
 */
MSI_API int          msi_set_bandwidth(msi_dev *dev, uint32_t bw_hz);
MSI_API uint32_t     msi_get_bandwidth(msi_dev *dev);
/** The filter widths the tuner offers, narrowest first. Returns the count (8). */
MSI_API int          msi_list_bandwidths(uint32_t *bw_hz, int max);

/**
 * Settle hold for fast retuning (off by default). When on, msi_set_frequency()
 * withholds samples from the moment it is called until the tuner has settled
 * on the new frequency, so every sample the callback receives after it
 * returns belongs to the new frequency: a scanner can retune, discard what it
 * had buffered and use the next samples at once, with no guessed sleep. Each
 * block's capture time comes from the device's sample counter. settle_us 0
 * uses the measured settle time for the size of the jump (about 1 ms within a
 * band, 20 ms across bands); other values override it. Withheld samples are
 * counted by msi_get_retune_stats(), not as lost.
 */
MSI_API int          msi_set_settle_hold(msi_dev *dev, int enabled, unsigned settle_us);
/** Retunes and samples withheld by the settle hold during this run. Either pointer may be NULL. */
MSI_API void         msi_get_retune_stats(msi_dev *dev, uint64_t *retunes, uint64_t *held_samples);

/**
 * The MSi001 works in gain reduction: LNA (24 dB step), mixer (19 dB step)
 * and baseband (0..59 dB). msi_set_gain() maps a total 0..102 dB onto them.
 */
MSI_API int          msi_set_gain_reduction(msi_dev *dev, int lna_on, int mixer_on, int baseband_db);
MSI_API int          msi_set_gain(msi_dev *dev, int gain_db);
MSI_API int          msi_get_gain(msi_dev *dev);

/**
 * Automatic gain. While streaming, the library measures the level at the ADC
 * and adjusts the total gain to keep the average near target_dbfs (default
 * -30 dBFS) without clipping. msi_set_gain() or msi_set_gain_reduction()
 * turn it off. msi_get_gain() reports the gain it chose.
 */
MSI_API int          msi_set_agc(msi_dev *dev, int enabled, double target_dbfs);
MSI_API int          msi_get_agc(msi_dev *dev);
/** Average and peak input level of the last measurement window, in dBFS. */
MSI_API void         msi_get_level(msi_dev *dev, float *rms_dbfs, float *peak_dbfs);

/**
 * DC and IQ-imbalance correction (off by default). Removes the receiver's DC
 * offset and the mirror images that unequal I and Q paths leave on the other
 * side of the centre frequency. The correction is learned continuously from
 * the signal itself and converges within about a second of starting.
 */
MSI_API int          msi_set_iq_correction(msi_dev *dev, int enabled);
MSI_API int          msi_get_iq_correction(msi_dev *dev);

/**
 * Transfer mode. Only MSI_XFER_ISOC is supported; MSI_XFER_BULK returns
 * MSI_ERR_UNSUPPORTED. It never delivered data on any unit tested and can make
 * the receiver re-enumerate. MSI_EXPERIMENTAL_BULK=1 in the environment
 * re-enables it for research.
 */
MSI_API int          msi_set_transfer(msi_dev *dev, msi_xfer_t mode);

/**
 * Absolute frequencies (Hz) of 24 MHz reference harmonics inside the current
 * passband. The MSi001/MSi2500 boards tested leak these into their own
 * front end at up to -18 dBFS (gain 50); applications may notch them.
 * Returns the number found, filling up to max entries of freqs.
 */
MSI_API int          msi_get_reference_spurs(msi_dev *dev, double *freqs, int max);

/* ---- streaming ---------------------------------------------------------- */

/** Start streaming; samples go to cb on the library's USB thread. */
MSI_API int          msi_start_rx(msi_dev *dev, msi_rx_cb cb, void *ctx);
/** Stop streaming. Safe to call in any state, including after an unplug. */
MSI_API int          msi_stop_rx(msi_dev *dev);
MSI_API msi_state_t  msi_get_state(msi_dev *dev);
MSI_API void         msi_get_stats(msi_dev *dev, msi_stats_t *out);
/** Register an event callback (NULL to remove). */
MSI_API void         msi_set_event_callback(msi_dev *dev, msi_event_cb cb, void *ctx);
/**
 * Stall handling: if no samples arrive for timeout_ms while streaming, the
 * stream is restarted, up to max_restarts times in a row before giving up.
 * Defaults: 1000 ms, 5 restarts. timeout_ms 0 disables the watchdog.
 */
MSI_API int          msi_set_watchdog(msi_dev *dev, unsigned timeout_ms, unsigned max_restarts);

#ifdef __cplusplus
}
#endif
#endif /* MSI2500_H */
