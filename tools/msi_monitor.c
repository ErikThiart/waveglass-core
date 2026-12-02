// SPDX-License-Identifier: MIT
// Copyright (c) 2026 Erik Thiart
/*
 * msi_monitor: print receivers as they are plugged in and unplugged, with
 * timestamps, until interrupted (or for -t seconds).
 */
#define _DEFAULT_SOURCE
#include "msi2500.h"

#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <unistd.h>

static volatile sig_atomic_t done;
static void on_sig(int s) { (void)s; done = 1; }

static void on_plug(int arrived, const msi_device_info_t *info, void *ctx)
{
    (void)ctx;
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    struct tm tm;
    localtime_r(&ts.tv_sec, &tm);
    printf("%02d:%02d:%02d.%03ld  %s  %04x:%04x at %s (bus %u, address %u)\n",
           tm.tm_hour, tm.tm_min, tm.tm_sec, ts.tv_nsec / 1000000,
           arrived ? "plugged in" : "unplugged ", info->vid, info->pid, info->path, info->bus, info->address);
    fflush(stdout);
}

int main(int argc, char **argv)
{
    int secs = 0, c;
    while ((c = getopt(argc, argv, "t:")) != -1)
        if (c == 't') secs = atoi(optarg);
    signal(SIGINT, on_sig);
    signal(SIGTERM, on_sig);
    msi_monitor *m;
    int r = msi_monitor_start(&m, on_plug, NULL);
    if (r) { fprintf(stderr, "monitor: %s\n", msi_strerror(r)); return 1; }
    for (int t = 0; !done && (!secs || t < secs * 10); t++) usleep(100000);
    msi_monitor_stop(m);
    return 0;
}
