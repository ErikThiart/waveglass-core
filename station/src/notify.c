/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Phone alerts and the weekly Atlas upload. Both go out over HTTPS through the
 * curl program (present on every desktop and Raspberry Pi OS install), run with
 * an argument list, never a shell. Alerts are queued so the radio never waits.
 *
 *   Telegram  a bot token and chat id (from @BotFather and @userinfobot)
 *   ntfy      any ntfy topic URL, e.g. https://ntfy.sh/some-long-random-name
 */
#define _GNU_SOURCE
#include "station.h"

#include <dirent.h>
#include <errno.h>
#include <sys/stat.h>
#include <sys/timex.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define QMAX 32
static struct { char title[128], body[320]; } q[QMAX];
static int qhead, qtail;
static pthread_mutex_t qlk = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t  qcv = PTHREAD_COND_INITIALIZER;
static volatile int upload_requested;

/* Run curl with args; returns the HTTP status (0 if it couldn't run). Output to out. */
static int curl(char *const argv[], char *out, size_t outlen)
{
    int fd[2];
    if (pipe(fd) != 0) return 0;
    pid_t pid = fork();
    if (pid < 0) { close(fd[0]); close(fd[1]); return 0; }
    if (pid == 0) {
        dup2(fd[1], 1);
        close(fd[0]); close(fd[1]);
        execvp("curl", argv);
        _exit(127);
    }
    close(fd[1]);
    size_t got = 0;
    ssize_t n;
    char buf[1024];
    while ((n = read(fd[0], buf, sizeof buf)) > 0)
        if (out && got + 1 < outlen) {
            size_t c = (size_t)n < outlen - 1 - got ? (size_t)n : outlen - 1 - got;
            memcpy(out + got, buf, c); got += c;
        }
    close(fd[0]);
    if (out) out[got] = 0;
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) == 127) return 0;
    /* the last line of output is the status code (-w) */
    const char *nl = out ? strrchr(out, '\n') : NULL;
    return nl ? atoi(nl + 1) : out ? atoi(out) : 0;
}

/* Send to every configured service; returns a short error, or NULL. */
static const char *send_now(const char *title, const char *body, const settings_t *s)
{
    static char err[160];
    char out[2048];
    int any = 0, failed = 0;
    if (s->tg_token[0] && s->tg_chat[0]) {
        any = 1;
        char url[256], chat[80], text[512];
        snprintf(url, sizeof url, "https://api.telegram.org/bot%s/sendMessage", s->tg_token);
        snprintf(chat, sizeof chat, "chat_id=%s", s->tg_chat);
        snprintf(text, sizeof text, "text=%s\n%s", title, body);
        char *argv[] = { "curl", "-s", "-m", "20", "-o", "/dev/null", "-w", "\n%{http_code}", "--data-urlencode", chat,
                         "--data-urlencode", text, url, NULL };
        int code = curl(argv, out, sizeof out);
        if (code != 200) { failed = 1; snprintf(err, sizeof err, "Telegram didn't accept it (HTTP %d). Check the token and chat id.", code); }
    }
    if (s->ntfy_url[0]) {
        any = 1;
        char hdr[200];
        snprintf(hdr, sizeof hdr, "Title: %s", title);
        char *argv[] = { "curl", "-s", "-m", "20", "-o", "/dev/null", "-w", "\n%{http_code}", "-H", hdr, "-H", "Tags: radio",
                         "--data-binary", (char *)body, (char *)s->ntfy_url, NULL };
        int code = curl(argv, out, sizeof out);
        if (code < 200 || code >= 300) { failed = 1; snprintf(err, sizeof err, "The ntfy server didn't accept it (HTTP %d). Check the address.", code); }
    }
    if (!any) return "No alert service is set up yet.";
    return failed ? err : NULL;
}

void notify_send(const char *title, const char *body)
{
    pthread_mutex_lock(&qlk);
    if ((qtail + 1) % QMAX != qhead) {
        snprintf(q[qtail].title, sizeof q[qtail].title, "%s", title);
        snprintf(q[qtail].body, sizeof q[qtail].body, "%s", body);
        qtail = (qtail + 1) % QMAX;
        pthread_cond_signal(&qcv);
    }
    pthread_mutex_unlock(&qlk);
}

int notify_test(char *err, size_t n)
{
    pthread_mutex_lock(&S.lock);
    settings_t s = S.set;
    pthread_mutex_unlock(&S.lock);
    const char *e = send_now(APP_NAME, "Test alert: alerts from your radio will arrive like this.", &s);
    if (e) { snprintf(err, n, "%s", e); return -1; }
    return 0;
}

void atlas_upload_now(void)
{
    upload_requested = 1;
    pthread_cond_signal(&qcv);
}

/* ---- Waveglass Atlas: a weekly summary, stored and forwarded ----
 *
 * A station may be on a hill with solar power and internet only now and then. So the
 * weekly summary is not sent straight away: it goes into the outbox folder, and the
 * outbox is emptied oldest first whenever the map server can be reached. The server
 * keeps one summary per station per day, so sending one twice never counts twice.
 */

#define OUTBOX_MAX 120                    /* about two years of weekly summaries */

int clock_synced(void)
{
    struct timex tx = { 0 };
    int st = adjtimex(&tx);
    return st != TIME_ERROR && !(tx.status & STA_UNSYNC);
}

static void outbox_dir(char *p, size_t n, const char *sub) { snprintf(p, n, "%s/outbox%s", S.dir, sub); }

static int name_cmp(const void *a, const void *b) { return strcmp(*(char *const *)a, *(char *const *)b); }

/* The outbox's files, oldest first (named by date). Returns the count; frees with outbox_free. */
static int outbox_list(char ***out)
{
    char d[1100]; outbox_dir(d, sizeof d, "");
    DIR *dir = opendir(d);
    int n = 0, cap = 0; char **v = NULL;
    if (dir) {
        struct dirent *e;
        while ((e = readdir(dir))) {
            size_t l = strlen(e->d_name);
            if (l < 6 || strcmp(e->d_name + l - 5, ".json")) continue;
            if (n == cap) { cap = cap ? cap * 2 : 16; v = realloc(v, sizeof *v * (size_t)cap); }
            v[n++] = strdup(e->d_name);
        }
        closedir(dir);
    }
    if (n) qsort(v, (size_t)n, sizeof *v, name_cmp);
    *out = v;
    return n;
}
static void outbox_free(char **v, int n) { for (int i = 0; i < n; i++) free(v[i]); free(v); }

int atlas_queued(void) { char **v; int n = outbox_list(&v); outbox_free(v, n); return n; }

/* Put this week's summary in the outbox (called with S.lock held). */
static void snapshot(double now)
{
    char d[1100], path[1300], day[11];
    outbox_dir(d, sizeof d, "");
    mkdir(d, 0700);
    day_utc(now, day);
    snprintf(path, sizeof path, "%s/%s.json", d, day);
    sbuf b; sb_init(&b);
    export_summary(&b);
    if (write_file_atomic(path, b.s, b.len) == 0) {
        S.set.share_snap = now;
        logmsg("Atlas summary for %s is in the outbox", day);
    } else logmsg("could not write %s", path);
    sb_free(&b);
    /* keep the outbox to size: the oldest go first (the newest summary has all the history) */
    char **v; int n = outbox_list(&v);
    for (int i = 0; i + OUTBOX_MAX < n; i++) { snprintf(path, sizeof path, "%s/%s", d, v[i]); unlink(path); }
    outbox_free(v, n);
    settings_save();
}

/* A default route that appeared or changed: a network came up, so try now. */
static int network_changed(void)
{
    static unsigned long last = 1;
    unsigned long h = 0;
    FILE *f = fopen("/proc/net/route", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof line, f)) {
            char ifc[32]; unsigned long dst, gw;
            if (sscanf(line, "%31s %lx %lx", ifc, &dst, &gw) == 3 && dst == 0)
                for (const char *p = line; *p; p++) h = h * 31 + (unsigned char)*p;
        }
        fclose(f);
    }
    int changed = h && h != last && last != 1;
    last = h;
    return changed;
}

static void atlas_work(int forced)
{
    pthread_mutex_lock(&S.lock);
    settings_t s = S.set;
    double now = now_s();
    if (S.simulated) {
        if (forced) snprintf(S.set.share_status, sizeof S.set.share_status, "Not sent: the simulated receiver's traffic stays on this computer.");
        pthread_mutex_unlock(&S.lock);
        return;
    }
    if (!s.share || !s.grid[0] || !s.share_url[0]) {
        if (forced && !s.grid[0]) snprintf(S.set.share_status, sizeof S.set.share_status, "Set the grid square first.");
        pthread_mutex_unlock(&S.lock);
        return;
    }
    /* a week of listening (or "Send now") makes a summary, internet or not */
    if ((S.nch || S.nbands) && (forced || now - s.share_snap >= 7 * 86400)) snapshot(now);
    pthread_mutex_unlock(&S.lock);

    if (!forced && now < s.share_next && !network_changed()) return;

    char **v; int n = outbox_list(&v);
    char d[1100]; outbox_dir(d, sizeof d, "");
    int sent = 0;
    for (int i = 0; i < n; i++) {
        char path[1300], data[1320], out[2048];
        snprintf(path, sizeof path, "%s/%s", d, v[i]);
        snprintf(data, sizeof data, "@%s", path);
        char *argv[] = { "curl", "-s", "-m", "30", "--connect-timeout", "10", "-o", "/dev/null", "-w", "\n%{http_code}",
                         "-H", "Content-Type: application/json", "-H", "X-Waveglass-Schema: waveglass.spectrum-summary/1",
                         "--data-binary", data, s.share_url, NULL };
        int code = curl(argv, out, sizeof out);
        pthread_mutex_lock(&S.lock);
        if (code >= 200 && code < 300) {
            unlink(path);
            sent++;
            S.set.share_last = now_s();
            S.set.share_fails = 0;
            S.set.share_next = 0;
            snprintf(S.set.share_status, sizeof S.set.share_status, "Sent");
        } else if (code >= 400 && code < 500 && code != 408 && code != 429) {
            /* refused as it is: set it aside, so it can't hold up the ones behind it */
            char rej[1100], to[1400];
            outbox_dir(rej, sizeof rej, "/refused");
            mkdir(rej, 0700);
            snprintf(to, sizeof to, "%s/%s", rej, v[i]);
            rename(path, to);
            snprintf(S.set.share_status, sizeof S.set.share_status, "The map server refused a summary (HTTP %d); it was set aside.", code);
            logmsg("Atlas summary %s refused (HTTP %d), moved to outbox/refused", v[i], code);
        } else {
            /* no connection: try again by itself, waiting longer each time (5 min, 10, 20 ...
               at most 6 hours), and at once when a network comes up */
            S.set.share_fails++;
            double wait = 300 * pow(2, S.set.share_fails - 1 > 10 ? 10 : S.set.share_fails - 1);
            if (wait > 6 * 3600) wait = 6 * 3600;
            S.set.share_next = now_s() + wait;
            int left = n - i;
            if (code == 0) snprintf(S.set.share_status, sizeof S.set.share_status, "No internet right now. %d summar%s waiting; it sends them by itself.", left, left == 1 ? "y is" : "ies are");
            else snprintf(S.set.share_status, sizeof S.set.share_status, "The map server didn't answer properly (HTTP %d). It will try again.", code);
            logmsg("Atlas: %d waiting, not sent (HTTP %d); next try in %.0f minutes", left, code, wait / 60);
            settings_save();
            pthread_mutex_unlock(&S.lock);
            break;
        }
        settings_save();
        pthread_mutex_unlock(&S.lock);
    }
    if (sent) logmsg("Atlas: %d summar%s sent", sent, sent == 1 ? "y" : "ies");
    outbox_free(v, n);
}

static void *notify_main(void *a)
{
    (void)a;
    double last_check = 0;
    for (;;) {
        char title[128] = "", body[320] = "";
        pthread_mutex_lock(&qlk);
        if (qhead == qtail && !upload_requested) {
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 60;
            pthread_cond_timedwait(&qcv, &qlk, &ts);
        }
        if (qhead != qtail) {
            memcpy(title, q[qhead].title, sizeof title);
            memcpy(body, q[qhead].body, sizeof body);
            qhead = (qhead + 1) % QMAX;
        }
        pthread_mutex_unlock(&qlk);

        if (title[0]) {
            pthread_mutex_lock(&S.lock);
            settings_t s = S.set;
            pthread_mutex_unlock(&S.lock);
            const char *e = send_now(title, body, &s);
            if (e && strcmp(e, "No alert service is set up yet.")) logmsg("alert not sent: %s", e);
        }
        if (upload_requested) { upload_requested = 0; atlas_work(1); }
        else if (now_s() - last_check >= 60) {
            double now = now_s();
            /* listening time with no correct clock, reported with the summary */
            if (last_check > 0 && !clock_synced() && S.receiver_present) {
                pthread_mutex_lock(&S.lock); S.set.clock_unsynced += now - last_check; pthread_mutex_unlock(&S.lock);
            }
            last_check = now;
            atlas_work(0);
        }
    }
    return NULL;
}

void notify_start(void)
{
    pthread_t t;
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&t, &at, notify_main, NULL);
    pthread_attr_destroy(&at);
}
