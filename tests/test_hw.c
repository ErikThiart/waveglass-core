// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
#define _DEFAULT_SOURCE   /* usleep, getopt, clock_gettime with -std=c11 on glibc */
/*
 * Hardware integration tests. Needs one receiver attached.
 *
 *   build/test_hw                 standard suite (~1 minute)
 *   MSI_SOAK_MIN=60 build/test_hw add a 60-minute soak at 8 MS/s
 *   MSI_UNPLUG=1 build/test_hw    interactive: asks you to unplug the receiver
 */
#include "msi2500.h"

#include <math.h>
#if defined(__APPLE__)
#include <mach/mach.h>
#endif
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static int failures, checks;
#define CHECK(cond, ...) do { checks++; if (!(cond)) { failures++; \
    fprintf(stderr, "  FAIL %s:%d: ", __FILE__, __LINE__); fprintf(stderr, __VA_ARGS__); fputc('\n', stderr); } } while (0)

static _Atomic uint64_t got;
static void count_cb(const int16_t *iq, size_t n, void *ctx) { (void)iq; (void)ctx; got += n; }

static _Atomic int ev_stall, ev_recovered, ev_failed, ev_disconnected;
static void event_cb(msi_dev *d, msi_event_t e, void *ctx)
{
    (void)d; (void)ctx;
    switch (e) {
    case MSI_EVENT_STALL:        ev_stall++; break;
    case MSI_EVENT_RECOVERED:    ev_recovered++; break;
    case MSI_EVENT_FAILED:       ev_failed++; break;
    case MSI_EVENT_DISCONNECTED: ev_disconnected++; break;
    }
}

static _Atomic int arrivals;
static void plug_cb(int arrived, const msi_device_info_t *info, void *ctx)
{
    (void)info; (void)ctx;
    if (arrived) arrivals++;
}

static double now_s(void)
{
    struct timespec t;
    clock_gettime(CLOCK_MONOTONIC, &t);
    return (double)t.tv_sec + t.tv_nsec / 1e9;
}

static size_t rss_kb(void)
{
#if defined(__APPLE__)
    mach_task_basic_info_data_t info;
    mach_msg_type_number_t n = MACH_TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO, (task_info_t)&info, &n) != KERN_SUCCESS) return 0;
    return (size_t)(info.resident_size / 1024);
#else
    /* Linux: resident pages from /proc/self/statm */
    long pages = 0, resident = 0;
    FILE *f = fopen("/proc/self/statm", "r");
    if (!f) return 0;
    int ok = fscanf(f, "%ld %ld", &pages, &resident) == 2;
    fclose(f);
    return ok ? (size_t)resident * (size_t)sysconf(_SC_PAGESIZE) / 1024 : 0;
#endif
}

static msi_dev *open_dev(void)
{
    msi_dev *d = NULL;
    int r = msi_open(&d, 0);
    CHECK(r == MSI_OK, "open: %s", msi_strerror(r));
    return d;
}

/* Stream for secs at rate; check delivered rate and losses. */
static void stream_check(msi_dev *d, uint32_t rate, double secs, double max_loss_frac)
{
    msi_stats_t st;
    CHECK(msi_set_sample_rate(d, rate) == MSI_OK, "set rate %u", rate);
    got = 0;
    double t0 = now_s();
    CHECK(msi_start_rx(d, count_cb, NULL) == MSI_OK, "start at %u", rate);
    while (now_s() - t0 < secs) usleep(50000);
    msi_get_stats(d, &st);
    CHECK(msi_stop_rx(d) == MSI_OK, "stop");
    double measured = (double)got / (now_s() - t0);
    double loss = st.samples_lost / (double)(st.samples + st.samples_lost + 1);
    printf("    %5.2f MS/s: %llu samples, %.3f MS/s delivered, lost %.4f%% (%llu gaps), usb errors %llu, start-up blocks %llu\n",
           rate / 1e6, (unsigned long long)st.samples, measured / 1e6, 100 * loss,
           (unsigned long long)st.gap_events, (unsigned long long)st.usb_errors,
           (unsigned long long)st.startup_blocks);
    CHECK(measured > rate * 0.95 * (secs / (secs + 0.1)), "delivered rate %.0f for %u", measured, rate);
    CHECK(loss <= max_loss_frac, "loss %.5f above %.5f at %u", loss, max_loss_frac, rate);
    CHECK(msi_get_state(d) == MSI_STATE_IDLE, "idle after stop");
}

int main(void)
{
    int n = msi_device_count();
    printf("libmsi2500 %s hardware tests, %d receiver(s)\n", msi_version(), n);
    if (n < 1) { fprintf(stderr, "no receiver attached\n"); return 2; }

    int only_unplug = getenv("MSI_ONLY_UNPLUG") != NULL;
    int only_soak = getenv("MSI_ONLY_SOAK") != NULL;
    msi_device_info_t list[4];
    msi_list_devices(list, 4);
    if (!only_unplug && !only_soak) {
    printf("[1] open by path %s\n", list[0].path);
    {
        msi_dev *d = NULL;
        CHECK(msi_open_path(&d, list[0].path) == MSI_OK, "open_path");
        msi_device_info_t info;
        CHECK(d && msi_get_device_info(d, &info) == MSI_OK && strcmp(info.path, list[0].path) == 0, "info path");
        msi_close(d);
    }

    printf("[2] open/close cycling x30 (leak check)\n");
    {
        msi_dev *d = open_dev(); msi_close(d);       /* warm up allocators */
        size_t before = rss_kb();
        for (int i = 0; i < 30; i++) { d = open_dev(); if (!d) break; msi_close(d); }
        size_t after = rss_kb();
        printf("    RSS %zu kB -> %zu kB\n", before, after);
        CHECK(after < before + 2048, "RSS grew by %zu kB over 30 cycles", after - before);
    }

    }
    msi_dev *d = open_dev();
    if (!d) return 1;
    msi_set_event_callback(d, event_cb, NULL);
    msi_set_frequency(d, 100000000);
    msi_set_gain(d, 50);
    if (!only_unplug && !only_soak) {

    printf("[3] streaming at every wire format (5 s each)\n");
    stream_check(d, 2048000, 5, 0.005);
    stream_check(d, 6000000, 5, 0.005);
    stream_check(d, 8000000, 5, 0.005);
    stream_check(d, 9000000, 5, 0.005);
    stream_check(d, 12000000, 5, 0.005);

    printf("[4] live retune, gain and bandwidth changes while streaming\n");
    {
        CHECK(msi_set_sample_rate(d, 2400000) == MSI_OK, "rate");
        got = 0;
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_OK, "start");
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_ERR_BUSY, "second start is BUSY");
        CHECK(msi_set_sample_rate(d, 3000000) == MSI_ERR_BUSY, "rate change BUSY while streaming");
        CHECK(msi_set_format(d, MSI_FMT_8BIT) == MSI_ERR_BUSY, "format change BUSY while streaming");
        int bad = 0;
        double t0 = now_s();
        for (int i = 0; i < 200; i++) {
            uint64_t f = 88000000 + (uint64_t)(i % 40) * 500000;
            if (msi_set_frequency(d, f) != MSI_OK) bad++;
            if (msi_set_gain(d, 20 + i % 60) != MSI_OK) bad++;
            if (i % 20 == 0 && msi_set_bandwidth(d, i % 40 ? 600000 : 0) != MSI_OK) bad++;
        }
        double ms = (now_s() - t0) * 1000 / 200;
        uint64_t before = got;
        usleep(500000);
        printf("    200 retune+gain cycles, %.2f ms each, %d errors\n", ms, bad);
        CHECK(bad == 0, "control errors while streaming: %d", bad);
        CHECK(got > before, "still streaming after retunes");
        CHECK(fabs(msi_get_actual_frequency(d) - (double)msi_get_frequency(d)) < 1.0, "actual frequency tracks request");
        msi_stop_rx(d);
    }

    printf("[4b] settle hold: 100 retunes within and across bands\n");
    {
        CHECK(msi_set_settle_hold(d, 1, 0) == MSI_OK, "hold on");
        msi_set_bandwidth(d, 0);
        got = 0;
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_OK, "start with hold");
        usleep(300000);
        static const uint64_t fs[] = { 95800000, 95900000, 144200000, 432200000, 72200000 };
        int bad = 0;
        double t0 = now_s();
        for (int i = 0; i < 100; i++) {
            if (msi_set_frequency(d, fs[i % 5]) != MSI_OK) bad++;
            usleep(10000);
        }
        double ms = (now_s() - t0) * 1000 / 100 - 10;
        uint64_t rt = 0, held = 0, before = got;
        msi_get_retune_stats(d, &rt, &held);
        usleep(300000);
        msi_stats_t st;
        msi_get_stats(d, &st);
        printf("    %.2f ms per retune call, %.2f ms held per retune, %llu lost\n", ms,
               rt ? held / 2048000.0 / rt * 1000 : 0, (unsigned long long)st.samples_lost);
        CHECK(bad == 0, "retune errors with hold: %d", bad);
        CHECK(rt == 100, "retunes counted: %llu", (unsigned long long)rt);
        CHECK(held > 0 && held / 2048000.0 / rt < 0.02, "held per retune under 20 ms");
        CHECK(got > before, "streaming resumes after the hold");
        CHECK(st.samples_lost == 0, "nothing lost with the hold");
        msi_stop_rx(d);
        CHECK(msi_set_settle_hold(d, 0, 0) == MSI_OK, "hold off");
        CHECK(msi_set_settle_hold(d, 1, 2000000) == MSI_ERR_ARG, "settle above 1 s rejected");
    }

    printf("[4c] plug monitor reports the attached receiver\n");
    {
        msi_monitor *m = NULL;
        atomic_store(&arrivals, 0);
        CHECK(msi_monitor_start(&m, plug_cb, NULL) == MSI_OK, "monitor start");
        for (int i = 0; i < 100 && atomic_load(&arrivals) < n; i++) usleep(10000);
        CHECK(atomic_load(&arrivals) == n, "arrivals %d for %d attached", atomic_load(&arrivals), n);
        msi_monitor_stop(m);
    }

    printf("[5] start/stop cycling x25\n");
    {
        int bad = 0;
        double first = 0;
        for (int i = 0; i < 25; i++) {
            got = 0;
            double t0 = now_s();
            if (msi_start_rx(d, count_cb, NULL) != MSI_OK) { bad++; continue; }
            while (got == 0 && now_s() - t0 < 2) usleep(1000);
            first += now_s() - t0;
            if (got == 0) bad++;
            if (msi_stop_rx(d) != MSI_OK) bad++;
        }
        printf("    first samples %.0f ms after start (tuner wakes from standby each time)\n", first / 25 * 1000);
        CHECK(bad == 0, "start/stop failures: %d", bad);
        CHECK(msi_stop_rx(d) == MSI_OK, "stop when idle is a no-op");
    }

    printf("[6] bulk mode (never delivers on this hardware): it fails cleanly, or the receiver re-enumerates\n");
    {
        ev_stall = ev_failed = ev_recovered = 0;
        msi_set_transfer(d, MSI_XFER_BULK);
        msi_set_watchdog(d, 300, 2);
        int r = msi_start_rx(d, count_cb, NULL);
        double t0 = now_s();
        while (r == MSI_OK && msi_get_state(d) != MSI_STATE_FAILED && msi_get_state(d) != MSI_STATE_DISCONNECTED &&
               now_s() - t0 < 10) usleep(20000);
        msi_state_t st = msi_get_state(d);
        printf("    start %s, state %d after %.1f s, stalls %d, failed %d\n", msi_strerror(r), st, now_s() - t0, ev_stall, ev_failed);
        if (r == MSI_ERR_NO_DEVICE || st == MSI_STATE_DISCONNECTED) {
            /* Since early December 2026 this host re-enumerates the receiver when the
               bulk alternate setting is selected (research log, "retuning"). The
               handle must then report the loss, and a fresh open must work. */
            printf("    the receiver re-enumerated; reopening\n");
            CHECK(msi_stop_rx(d) == MSI_OK && msi_get_state(d) == MSI_STATE_DISCONNECTED, "handle reports the loss");
            msi_close(d);
            d = NULL;
            for (int i = 0; i < 30 && !d; i++) {
                usleep(200000);
                if (msi_open(&d, 0) != MSI_OK) d = NULL;
            }
            CHECK(d != NULL, "reopen after re-enumeration");
            if (!d) return 1;
            msi_set_event_callback(d, event_cb, NULL);
            msi_set_frequency(d, 100000000);
            msi_set_gain(d, 50);
        } else {
            CHECK(r == MSI_OK, "start bulk");
            CHECK(st == MSI_STATE_FAILED, "bulk ends FAILED");
            CHECK(ev_stall == 2 && ev_failed == 1, "events: %d stall/restart, %d failed", ev_stall, ev_failed);
            CHECK(msi_stop_rx(d) == MSI_OK && msi_get_state(d) == MSI_STATE_IDLE, "stop after failure");
        }
        msi_set_transfer(d, MSI_XFER_ISOC);
        msi_set_watchdog(d, 1000, 5);
        got = 0;
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_OK, "isoc works again after a failed bulk run");
        usleep(500000);
        CHECK(got > 0, "isoc delivering");
        msi_stop_rx(d);
    }

    }
    const char *soak = getenv("MSI_SOAK_MIN");
    if (soak && atoi(soak) > 0) {
        int mins = atoi(soak);
        printf("[7] soak: %d minutes at 8 MS/s\n", mins);
        msi_stats_t st;
        msi_set_sample_rate(d, 8000000);
        got = 0;
        size_t rss0 = rss_kb();
        double t0 = now_s(), next = t0 + 60;
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_OK, "start soak");
        while (now_s() - t0 < mins * 60.0) {
            usleep(200000);
            if (now_s() >= next) {
                msi_get_stats(d, &st);
                printf("    %5.1f min: %llu samples, lost %llu in %llu gaps, usb errors %llu, stalls %llu, RSS %zu kB, state %d\n",
                       (now_s() - t0) / 60, (unsigned long long)st.samples, (unsigned long long)st.samples_lost,
                       (unsigned long long)st.gap_events, (unsigned long long)st.usb_errors,
                       (unsigned long long)st.stalls, rss_kb(), msi_get_state(d));
                fflush(stdout);
                next += 60;
            }
        }
        msi_get_stats(d, &st);
        msi_stop_rx(d);
        double loss = st.samples_lost / (double)(st.samples + st.samples_lost + 1);
        printf("    total loss %.5f%%, RSS %zu -> %zu kB\n", 100 * loss, rss0, rss_kb());
        CHECK(loss < 0.001, "soak loss %.5f", loss);
        CHECK(rss_kb() < rss0 + 4096, "soak RSS growth");
    }

    if (getenv("MSI_UNPLUG") || only_unplug) {
        double wait = getenv("MSI_UNPLUG_WAIT") ? atof(getenv("MSI_UNPLUG_WAIT")) : 30;
        printf("[8] unplug: start streaming, then UNPLUG the receiver within %.0f s\n", wait);
        fflush(stdout);
        ev_disconnected = 0;
        got = 0;
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_OK, "start");
        double t0 = now_s();
        while (msi_get_state(d) != MSI_STATE_DISCONNECTED && now_s() - t0 < wait) usleep(50000);
        msi_stats_t st;
        msi_get_stats(d, &st);
        printf("    streamed %llu samples before the unplug (lost %llu)\n",
               (unsigned long long)st.samples, (unsigned long long)st.samples_lost);
        printf("    state %d, disconnect events %d, after %.1f s\n", msi_get_state(d), ev_disconnected, now_s() - t0);
        CHECK(msi_get_state(d) == MSI_STATE_DISCONNECTED && ev_disconnected == 1, "disconnect detected");
        CHECK(msi_stop_rx(d) == MSI_OK, "stop after unplug");
        CHECK(msi_start_rx(d, count_cb, NULL) == MSI_ERR_NO_DEVICE, "start after unplug reports NO_DEVICE");
        CHECK(msi_set_frequency(d, 100000000) == MSI_OK || 1, "setters do not crash");
    }

    msi_close(d);
    printf("%d checks, %d failures\n", checks, failures);
    return failures ? 1 : 0;
}
