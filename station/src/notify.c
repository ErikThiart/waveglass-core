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

#include <errno.h>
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

static void atlas_upload(int forced)
{
    pthread_mutex_lock(&S.lock);
    settings_t s = S.set;
    double now = now_s();
    if (S.simulated) {
        if (forced) snprintf(S.set.share_status, sizeof S.set.share_status, "Not sent: the simulated receiver's traffic stays on this computer.");
        pthread_mutex_unlock(&S.lock);
        return;
    }
    if (!s.share || !s.grid[0] || !s.share_url[0] || (!S.nch && !S.nbands) ||
        (!forced && (now - s.share_last < 7 * 86400 || now < s.share_next))) {
        if (forced && !s.grid[0]) snprintf(S.set.share_status, sizeof S.set.share_status, "Set the grid square first.");
        pthread_mutex_unlock(&S.lock);
        return;
    }
    sbuf b; sb_init(&b);
    export_summary(&b);
    char path[1100];
    snprintf(path, sizeof path, "%s/summary-upload.json", S.dir);
    write_file_atomic(path, b.s, b.len);
    sb_free(&b);
    pthread_mutex_unlock(&S.lock);

    char data[1200], out[2048];
    snprintf(data, sizeof data, "@%s", path);
    char *argv[] = { "curl", "-s", "-m", "30", "-o", "/dev/null", "-w", "\n%{http_code}", "-H", "Content-Type: application/json",
                     "-H", "X-Waveglass-Schema: waveglass.spectrum-summary/1", "--data-binary", data, s.share_url, NULL };
    int code = curl(argv, out, sizeof out);
    pthread_mutex_lock(&S.lock);
    if (code >= 200 && code < 300) {
        S.set.share_last = now_s();
        S.set.share_fails = 0;
        S.set.share_next = 0;
        snprintf(S.set.share_status, sizeof S.set.share_status, "Sent");
        logmsg("Atlas summary sent");
    } else {
        /* try again later, waiting longer each time: 30 min, 1 h, 2 h ... at most a day.
           The summary is made afresh each try, and the server keeps one per station per
           day, so a repeat never counts twice. */
        S.set.share_fails++;
        double wait = 1800 * pow(2, S.set.share_fails - 1);
        if (wait > 86400) wait = 86400;
        S.set.share_next = now_s() + wait;
        if (code == 0) snprintf(S.set.share_status, sizeof S.set.share_status, "Couldn't reach the map server. It will try again by itself.");
        else snprintf(S.set.share_status, sizeof S.set.share_status, "The map server refused the summary (HTTP %d). It will try again later.", code);
        logmsg("Atlas summary not sent (HTTP %d); next try in %.0f minutes", code, wait / 60);
    }
    settings_save();
    pthread_mutex_unlock(&S.lock);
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
        if (upload_requested) { upload_requested = 0; atlas_upload(1); }
        else if (now_s() - last_check > 600) { last_check = now_s(); atlas_upload(0); }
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
