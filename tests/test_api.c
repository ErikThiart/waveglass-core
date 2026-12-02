// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * Public API contract tests that need no hardware: version, error strings,
 * NULL-handle safety, discovery and argument validation.
 */
#include "msi2500.h"

#include <stdio.h>
#include <string.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

int main(void)
{
    /* version */
    CHECK(strcmp(msi_version(), MSI2500_VERSION) == 0, "runtime version %s matches header", msi_version());

    /* every error code has its own text */
    const int codes[] = { MSI_OK, MSI_ERR_USB, MSI_ERR_NOT_FOUND, MSI_ERR_ARG, MSI_ERR_BUSY, MSI_ERR_NOMEM,
                          MSI_ERR_THREAD, MSI_ERR_NO_DEVICE, MSI_ERR_ACCESS, MSI_ERR_UNSUPPORTED };
    for (size_t i = 0; i < sizeof codes / sizeof codes[0]; i++) {
        CHECK(strcmp(msi_strerror(codes[i]), "unknown error") != 0, "code %d has text", codes[i]);
        for (size_t j = 0; j < i; j++)
            CHECK(strcmp(msi_strerror(codes[i]), msi_strerror(codes[j])) != 0, "codes %d/%d distinct", codes[i], codes[j]);
    }
    CHECK(strcmp(msi_strerror(-999), "unknown error") == 0, "unknown code");

    /* NULL handle safety: nothing may crash */
    msi_stats_t st;
    msi_device_info_t info;
    CHECK(msi_set_sample_rate(NULL, 2048000) == MSI_ERR_ARG, "NULL set_sample_rate");
    CHECK(msi_set_frequency(NULL, 100000000) == MSI_ERR_ARG, "NULL set_frequency");
    CHECK(msi_set_bandwidth(NULL, 0) == MSI_ERR_ARG, "NULL set_bandwidth");
    CHECK(msi_set_settle_hold(NULL, 1, 0) == MSI_ERR_ARG, "NULL set_settle_hold");
    msi_get_retune_stats(NULL, NULL, NULL);
    CHECK(msi_monitor_start(NULL, NULL, NULL) == MSI_ERR_ARG, "monitor needs out and cb");
    msi_monitor_stop(NULL);
    {
        uint32_t bw[8];
        CHECK(msi_list_bandwidths(bw, 8) == 8 && bw[0] == 200000 && bw[7] == 8000000, "public filter list");
    }
    CHECK(msi_set_gain(NULL, 40) == MSI_ERR_ARG, "NULL set_gain");
    CHECK(msi_set_gain_reduction(NULL, 0, 0, 0) == MSI_ERR_ARG, "NULL set_gain_reduction");
    CHECK(msi_set_ppm(NULL, 1) == MSI_ERR_ARG, "NULL set_ppm");
    CHECK(msi_set_format(NULL, MSI_FMT_AUTO) == MSI_ERR_ARG, "NULL set_format");
    CHECK(msi_set_transfer(NULL, MSI_XFER_ISOC) == MSI_ERR_ARG, "NULL set_transfer");
    CHECK(msi_set_watchdog(NULL, 1000, 5) == MSI_ERR_ARG, "NULL set_watchdog");
    CHECK(msi_start_rx(NULL, NULL, NULL) == MSI_ERR_ARG, "NULL start_rx");
    CHECK(msi_stop_rx(NULL) == MSI_ERR_ARG, "NULL stop_rx");
    CHECK(msi_get_device_info(NULL, &info) == MSI_ERR_ARG, "NULL get_device_info");
    CHECK(msi_get_sample_rate(NULL) == 0 && msi_get_frequency(NULL) == 0 && msi_get_gain(NULL) == 0, "NULL getters");
    CHECK(msi_get_state(NULL) == MSI_STATE_IDLE, "NULL state");
    CHECK(msi_get_reference_spurs(NULL, NULL, 0) == MSI_ERR_ARG, "NULL get_reference_spurs");
    CHECK(msi_set_agc(NULL, 1, -30) == MSI_ERR_ARG && msi_get_agc(NULL) == 0, "NULL agc");
    msi_get_level(NULL, NULL, NULL);
    CHECK(msi_frequency_supported(100000000) && msi_frequency_supported(446000000), "FM and PMR tunable");
    CHECK(!msi_frequency_supported(300000000) && !msi_frequency_supported(50000) && !msi_frequency_supported(3000000000ULL), "gap and out of range rejected");
    CHECK(msi_set_iq_correction(NULL, 1) == MSI_ERR_ARG && msi_get_iq_correction(NULL) == 0, "NULL iq correction");
    msi_get_stats(NULL, &st);
    msi_set_event_callback(NULL, NULL, NULL);
    msi_close(NULL);

    /* discovery and open argument handling */
    CHECK(msi_open(NULL, 0) == MSI_ERR_ARG, "open NULL out");
    msi_dev *d = (msi_dev *)&d;
    CHECK(msi_open_path(&d, NULL) == MSI_ERR_ARG, "open_path NULL path");
    CHECK(msi_open_path(&d, "250-9.9.9.9") == MSI_ERR_NOT_FOUND && d == NULL, "open_path bogus path");
    CHECK(msi_open(&d, 1000) == MSI_ERR_NOT_FOUND && d == NULL, "open index out of range");
    int n = msi_list_devices(NULL, 0);
    CHECK(n >= 0, "list_devices count %d", n);
    CHECK(msi_device_count() == n, "device_count agrees with list");

    printf("%d checks, %d failures (%d receiver(s) attached)\n", checks, failures, n);
    return failures ? 1 : 0;
}
