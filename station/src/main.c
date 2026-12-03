/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
#define _GNU_SOURCE
#include "station.h"

#include <errno.h>
#include <signal.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "msi2500.h"

station_t S;
volatile int g_quit;
const char *g_webdir;
const char *g_receiver;         /* -r: use this receiver whatever the settings say */

double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    return (double)ts.tv_sec + ts.tv_nsec * 1e-9;
}

void logmsg(const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
    fflush(stderr);
}

static void on_signal(int sig) { (void)sig; g_quit = 1; }

static int mkdirs(const char *path)
{
    char tmp[1024];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p != '/') continue;
        *p = 0;
        if (mkdir(tmp, 0755) != 0 && errno != EEXIST) return -1;
        *p = '/';
    }
    return mkdir(tmp, 0755) != 0 && errno != EEXIST ? -1 : 0;
}

static void usage(void)
{
    printf(APP_NAME " %s: an always-on radio logger with a web dashboard\n\n"
           "  -p PORT     dashboard port (default 8457)\n"
           "  -l ADDR     address to listen on (default 0.0.0.0: this computer and the local network;\n"
           "              127.0.0.1 keeps it to this computer)\n"
           "  -d DIR      where the history is kept (default ~/.local/share/" APP_ID ")\n"
           "  -T WAV      transcribe one recording the way the station does, print JSON, and exit\n"
           "  -r RX       receiver: auto, msi2500, rtlsdr or sim (a built-in simulator, for trying it out)\n"
           "  -w DIR      serve the dashboard files from DIR instead of the built-in copy (development)\n"
           "  -V          version\n", STATION_VERSION);
}

int main(int argc, char **argv)
{
    int port = 8457;
    const char *addr = "0.0.0.0", *dir = NULL;
    int c;
    const char *transcribe_only = NULL;
    while ((c = getopt(argc, argv, "p:l:d:w:r:T:Vh")) != -1) {
        switch (c) {
        case 'p': port = atoi(optarg); break;
        case 'l': addr = optarg; break;
        case 'd': dir = optarg; break;
        case 'w': g_webdir = optarg; break;
        case 'r': g_receiver = optarg; break;
        case 'T': transcribe_only = optarg; break;
        case 'V': printf(APP_NAME " %s (driver %s)\n", STATION_VERSION, msi_version()); return 0;
        default: usage(); return c == 'h' ? 0 : 2;
        }
    }

    pthread_mutex_init(&S.lock, NULL);
    if (dir) snprintf(S.dir, sizeof S.dir, "%s", dir);
    else {
        const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
        char base[900];
        if (xdg && *xdg) snprintf(base, sizeof base, "%s", xdg);
        else snprintf(base, sizeof base, "%s/.local/share", home ? home : ".");
        snprintf(S.dir, sizeof S.dir, "%s/" APP_ID, base);
        /* carry the history over from the station's earlier name */
        char old[1024];
        snprintf(old, sizeof old, "%s/wavedesk-station", base);
        struct stat st;
        if (stat(S.dir, &st) != 0 && stat(old, &st) == 0 && rename(old, S.dir) == 0)
            logmsg("moved the history from %s to %s", old, S.dir);
    }
    umask(077);                     /* the history, recordings and alert tokens are private */
    if (mkdirs(S.dir) != 0) { logmsg("can't create %s: %s", S.dir, strerror(errno)); return 1; }

    chmod(S.dir, 0700);
    if (transcribe_only) {           /* research: -T file.wav prints what the station would make of it */
        voice_stats_t vs; double secs = 0;
        char *t = clips_transcribe_file(transcribe_only, &vs, &secs);
        sbuf b; sb_init(&b);
        sb_puts(&b, "{\"file\":"); sb_jstr(&b, transcribe_only);
        sb_printf(&b, ",\"rnnoise\":%d,\"rnSpeech\":%.3f,\"rnVad\":%.3f,\"gainDb\":%.1f,\"seconds\":%.2f,\"text\":",
                  vs.rnnoise, vs.rn_speech, vs.rn_vad_mean, vs.gain_db, secs);
        sb_jstr(&b, t ? t : ""); sb_puts(&b, "}\n");
        fputs(b.s, stdout);
        sb_free(&b); free(t);
        return t ? 0 : 1;
    }
    week_hour_init();
    S.started = now_s();
    S.activity = ACT_STARTING;
    snprintf(S.detail, sizeof S.detail, "Starting");
    logbook_load();
    logmsg(APP_NAME " %s, driver %s, data in %s", STATION_VERSION, msi_version(), S.dir);

    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_signal;
    sigaction(SIGINT, &sa, NULL);
    sigaction(SIGTERM, &sa, NULL);
    signal(SIGPIPE, SIG_IGN);

    clips_init();
    notify_start();
    radio_start();
    int r = web_serve(addr, port);
    g_quit = 1;
    radio_stop();
    pthread_mutex_lock(&S.lock);
    logbook_save(1);
    pthread_mutex_unlock(&S.lock);
    logmsg("stopped, history saved");
    return r == 0 ? 0 : 1;
}
