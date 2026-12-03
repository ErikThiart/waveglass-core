/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Recordings of transmissions, and their transcripts. Clips are 16 kHz mono WAV
 * files under <data>/clips/<day>/, listed in <data>/clips.json. Transcripts come
 * from whisper.cpp (https://github.com/ggml-org/whisper.cpp) when it is installed:
 * a worker runs it on each new clip at low priority.
 */
#define _GNU_SOURCE
#include "station.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/statvfs.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static pthread_t worker;
static char wstatus[200] = "Looking for whisper.cpp";
static char found_bin[1300], found_model[1300], found_vad[1300];

const char *whisper_status(void) { return wstatus; }

int is_raspberry_pi(void)
{
    static int known = -1;
    if (known < 0) {
        char m[128] = "";
        FILE *f = fopen("/proc/device-tree/model", "r");
        if (f) { size_t n = fread(m, 1, sizeof m - 1, f); m[n] = 0; fclose(f); }
        known = strstr(m, "Raspberry Pi") != NULL;
    }
    return known;
}

static void mkdir_p(const char *path)
{
    char tmp[1400];
    snprintf(tmp, sizeof tmp, "%s", path);
    for (char *p = tmp + 1; *p; p++)
        if (*p == '/') { *p = 0; mkdir(tmp, 0755); *p = '/'; }
    mkdir(tmp, 0755);
}

static void index_path(char *out, size_t n) { snprintf(out, n, "%s/clips.json", S.dir); }

static void save_index(void)
{
    sbuf b; sb_init(&b);
    sb_puts(&b, "[\n");
    for (int i = 0; i < S.nclips; i++) {
        clip_t *c = &S.clips[i];
        sb_puts(&b, "{\"file\":"); sb_jstr(&b, c->file);
        sb_puts(&b, ",\"start\":"); sb_jnum(&b, c->start);
        sb_puts(&b, ",\"duration\":"); sb_jnum(&b, round(c->dur * 10) / 10);
        sb_puts(&b, ",\"frequency\":"); sb_jnum(&b, c->freq);
        sb_puts(&b, ",\"band\":"); sb_jstr(&b, c->band);
        sb_puts(&b, ",\"mode\":"); sb_jstr(&b, mode_name(c->mode));
        sb_printf(&b, ",\"snr\":%.0f,\"state\":%d", c->snr, c->state);
        if (c->text) { sb_puts(&b, ",\"text\":"); sb_jstr(&b, c->text); }
        sb_puts(&b, i + 1 < S.nclips ? "},\n" : "}\n");
    }
    sb_puts(&b, "]\n");
    char p[1100]; index_path(p, sizeof p);
    write_file_atomic(p, b.s, b.len);
    sb_free(&b);
}

static void clip_file(const clip_t *c, char *out, size_t n) { snprintf(out, n, "%s/clips/%s", S.dir, c->file); }

static void remove_at(int i)
{
    char p[1400];
    clip_file(&S.clips[i], p, sizeof p);
    unlink(p);
    free(S.clips[i].text);
    memmove(&S.clips[i], &S.clips[i + 1], sizeof(clip_t) * (size_t)(S.nclips - i - 1));
    S.nclips--;
}

/* Keep the recordings within the space allowed, oldest out first. */
static void prune(void)
{
    double limit = (S.set.clips_mb > 0 ? S.set.clips_mb : 500) * 1e6, used = 0;
    for (int i = 0; i < S.nclips; i++) used += 44 + S.clips[i].dur * 32000;
    while (S.nclips && used > limit) {
        used -= 44 + S.clips[0].dur * 32000;
        remove_at(0);
    }
}

int clips_new_path(double t, double f, char *path, size_t n, char *name, size_t nn)
{
    /* never fill the disk: no new recordings with less than 300 MB free (a Pi's SD card
       is often small, and the history must still be saved) */
    struct statvfs v;
    if (statvfs(S.dir, &v) == 0 && (double)v.f_bavail * v.f_frsize < 300e6) {
        static double warned;
        if (t - warned > 3600) { warned = t; logmsg("disk nearly full (under 300 MB free): not recording"); }
        return -1;
    }
    time_t s = (time_t)t;
    struct tm tm;
    localtime_r(&s, &tm);
    char day[16], hms[16];
    strftime(day, sizeof day, "%Y-%m-%d", &tm);
    strftime(hms, sizeof hms, "%H%M%S", &tm);
    snprintf(name, nn, "%s/%s-%.0f.wav", day, hms, f);
    char dir[1300];
    snprintf(dir, sizeof dir, "%s/clips/%s", S.dir, day);
    mkdir_p(dir);
    snprintf(path, n, "%s/clips/%s", S.dir, name);
    return 0;
}

void clips_add(const char *name, double start, double dur, double freq, const char *band, int mode, float snr)
{
    if (S.nclips == S.capclips) {
        S.capclips = S.capclips ? S.capclips * 2 : 64;
        S.clips = realloc(S.clips, sizeof(clip_t) * (size_t)S.capclips);
        if (!S.clips) abort();
    }
    clip_t *c = &S.clips[S.nclips++];
    memset(c, 0, sizeof *c);
    snprintf(c->file, sizeof c->file, "%s", name);
    c->start = start; c->dur = dur; c->freq = freq; c->mode = mode; c->snr = snr;
    snprintf(c->band, sizeof c->band, "%s", band);
    c->state = 0;
    prune();
    save_index();
}

int clips_delete(const char *name)
{
    for (int i = 0; i < S.nclips; i++)
        if (!strcmp(S.clips[i].file, name)) { remove_at(i); save_index(); return 0; }
    return -1;
}

static int contains_ci(const char *hay, const char *needle)
{
    return strcasestr(hay, needle) != NULL;
}

void clips_json(sbuf *b, const char *q, int limit)
{
    sb_printf(b, "{\"transcriber\":"); sb_jstr(b, wstatus);
    sb_printf(b, ",\"record\":%d,\"count\":%d,\"clips\":[", S.set.record, S.nclips);
    int n = 0;
    for (int i = S.nclips - 1; i >= 0 && n < limit; i--) {
        clip_t *c = &S.clips[i];
        if (q && *q) {
            char fs[32]; snprintf(fs, sizeof fs, "%.4f", c->freq / 1e6);
            const band_t *bd = band_by_id(c->band);
            if (!(c->text && contains_ci(c->text, q)) && !strstr(fs, q) && !(bd && contains_ci(bd->name, q))) continue;
        }
        const band_t *bd = band_by_id(c->band);
        sb_puts(b, "{\"file\":"); sb_jstr(b, c->file);
        sb_puts(b, ",\"start\":"); sb_jnum(b, c->start);
        sb_puts(b, ",\"duration\":"); sb_jnum(b, round(c->dur * 10) / 10);
        sb_puts(b, ",\"freq\":"); sb_jnum(b, c->freq);
        sb_puts(b, ",\"band\":"); sb_jstr(b, c->band);
        sb_puts(b, ",\"bandName\":"); sb_jstr(b, bd ? bd->name : c->band);
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_friendly(c->mode));
        sb_printf(b, ",\"state\":%d,\"text\":", c->state); sb_jstr(b, c->text ? c->text : "");
        sb_puts(b, "},");
        n++;
    }
    sb_trim_comma(b);
    sb_puts(b, "]}");
}

/* ---- whisper.cpp ---- */

static int executable(const char *p) { return p && *p && access(p, X_OK) == 0; }

static int find_in_path(const char *name, char *out, size_t n)
{
    const char *path = getenv("PATH");
    if (!path) path = "/usr/local/bin:/usr/bin:/bin";
    char buf[4096];
    snprintf(buf, sizeof buf, "%s", path);
    for (char *save = NULL, *d = strtok_r(buf, ":", &save); d; d = strtok_r(NULL, ":", &save)) {
        snprintf(out, n, "%s/%s", d, name);
        if (executable(out)) return 1;
    }
    return 0;
}

static void find_whisper(void)
{
    const char *home = getenv("HOME");
    char base[1100];
    snprintf(base, sizeof base, "%s/whisper", S.dir);
    found_bin[0] = found_model[0] = found_vad[0] = 0;

    if (executable(S.set.whisper)) snprintf(found_bin, sizeof found_bin, "%s", S.set.whisper);
    else {
        char c[1200];
        const char *names[] = { "whisper-cli", "whisper-cpp", "whisper", NULL };
        snprintf(c, sizeof c, "%s/whisper-cli", base);
        if (executable(c)) snprintf(found_bin, sizeof found_bin, "%s", c);
        for (int i = 0; names[i] && !found_bin[0]; i++)
            if (find_in_path(names[i], c, sizeof c)) snprintf(found_bin, sizeof found_bin, "%s", c);
    }
    const char *em = getenv("WG_WHISPER_MODEL");          /* experiments */
    if (em && access(em, R_OK) == 0) snprintf(found_model, sizeof found_model, "%s", em);
    else if (S.set.whisper_model[0] && access(S.set.whisper_model, R_OK) == 0)
        snprintf(found_model, sizeof found_model, "%s", S.set.whisper_model);
    else {
        /* on a Raspberry Pi the tiny model first: a Pi 4 does a 65 s recording in 21 s with
           it on 3 cores (research log, 2026-12-03) */
        const char *pc[] = { "ggml-base.en.bin", "ggml-base.bin", "ggml-tiny.en.bin", "ggml-tiny.bin", "ggml-small.en.bin", NULL };
        const char *pi[] = { "ggml-tiny.en.bin", "ggml-tiny.bin", "ggml-base.en.bin", "ggml-base.bin", "ggml-small.en.bin", NULL };
        const char **models = is_raspberry_pi() ? pi : pc;
        char c[1200];
        for (int i = 0; models[i] && !found_model[0]; i++) {
            snprintf(c, sizeof c, "%s/%s", base, models[i]);
            if (access(c, R_OK) == 0) snprintf(found_model, sizeof found_model, "%s", c);
            else if (home) {
                snprintf(c, sizeof c, "%s/whisper.cpp/models/%s", home, models[i]);
                if (access(c, R_OK) == 0) snprintf(found_model, sizeof found_model, "%s", c);
            }
        }
    }
    /* Silero voice activity detection (whisper.cpp runs it): only stretches with speech
       are transcribed, so hiss and data come out empty instead of made-up words */
    {
        const char *vads[] = { "ggml-silero-v6.2.0.bin", "ggml-silero-v5.1.2.bin", NULL };
        char c[1200];
        for (int i = 0; vads[i] && !found_vad[0]; i++) {
            snprintf(c, sizeof c, "%s/%s", base, vads[i]);
            if (access(c, R_OK) == 0) snprintf(found_vad, sizeof found_vad, "%s", c);
            else if (home) {
                snprintf(c, sizeof c, "%s/whisper.cpp/models/%s", home, vads[i]);
                if (access(c, R_OK) == 0) snprintf(found_vad, sizeof found_vad, "%s", c);
            }
        }
    }
    if (!S.set.transcribe) snprintf(wstatus, sizeof wstatus, "Transcripts are switched off");
    else if (!found_bin[0]) snprintf(wstatus, sizeof wstatus, "whisper.cpp isn't installed (see the README: install.sh --with-transcripts)");
    else if (!found_model[0]) snprintf(wstatus, sizeof wstatus, "whisper.cpp is installed but no model was found");
    else {
        const char *m = strrchr(found_model, '/');
        snprintf(wstatus, sizeof wstatus, "Transcribing with whisper.cpp (%s%s%s)", m ? m + 1 : found_model,
                 found_vad[0] ? ", Silero voice detection" : "", getenv("WG_RNNOISE") && voice_have_rnnoise() ? ", RNNoise" : "");
    }
}

/* Run whisper on one file; returns the text (malloc'd) or NULL. */
/* A hint for whisper: the words two-way radio is full of (WG_NO_PROMPT=1 leaves it out) */
static const char *PROMPT = "Two-way radio traffic. Copy, over. Roger. Standby. Go ahead. Affirmative. Negative. Say again. Out.";

static char *transcribe(const char *wav, int vad)
{
    char out[1400], txt[1500];
    snprintf(out, sizeof out, "%s/whisper-out-%d", S.dir, (int)getpid());
    snprintf(txt, sizeof txt, "%s.txt", out);
    unlink(txt);
    long cores = sysconf(_SC_NPROCESSORS_ONLN);
    char threads[24];
    /* half the cores, at most 4; on a Raspberry Pi 3, leaving one for the radio: a Pi 4
       with all 4 cores transcribing restarted every time (research log, 2026-12-03) */
    long nt = is_raspberry_pi() ? (cores > 3 ? 3 : cores > 1 ? cores - 1 : 1) : cores > 2 ? (cores / 2 > 4 ? 4 : cores / 2) : 1;
    if (getenv("WG_WHISPER_THREADS")) nt = atol(getenv("WG_WHISPER_THREADS"));
    snprintf(threads, sizeof threads, "%ld", nt > 0 ? nt : 1);
    pid_t pid = fork();
    if (pid < 0) return NULL;
    if (pid == 0) {
        setpriority(PRIO_PROCESS, 0, 19);
        int nul = open("/dev/null", 1);
        if (nul >= 0) { dup2(nul, 1); dup2(nul, 2); }
        const char *argv[32];
        int a = 0;
        argv[a++] = found_bin; argv[a++] = "-m"; argv[a++] = found_model; argv[a++] = "-f"; argv[a++] = wav;
        argv[a++] = "-t"; argv[a++] = threads; argv[a++] = "-l"; argv[a++] = "auto"; argv[a++] = "-nt"; argv[a++] = "-np";
        if (vad && found_vad[0]) {
            argv[a++] = "--vad"; argv[a++] = "-vm"; argv[a++] = found_vad;
            /* experiments: WG_VAD_THRESHOLD (0.5), WG_VAD_PAD (ms, 30) */
            if (getenv("WG_VAD_THRESHOLD")) { argv[a++] = "-vt"; argv[a++] = getenv("WG_VAD_THRESHOLD"); }
            if (getenv("WG_VAD_PAD")) { argv[a++] = "-vp"; argv[a++] = getenv("WG_VAD_PAD"); }
        }
        if (!getenv("WG_NO_PROMPT")) { argv[a++] = "--prompt"; argv[a++] = PROMPT; }
        argv[a++] = "-otxt"; argv[a++] = "-of"; argv[a++] = out; argv[a] = NULL;
        execv(found_bin, (char *const *)argv);
        _exit(127);
    }
    int st = 0;
    while (waitpid(pid, &st, 0) < 0 && errno == EINTR) {}
    if (!WIFEXITED(st) || WEXITSTATUS(st) != 0) return NULL;
    char *t = read_file(txt, NULL);
    unlink(txt);
    if (!t) return NULL;
    /* one line, without whisper's sound labels ("(music)", "[BLANK_AUDIO]", "*static*", notes) */
    char *o = t;
    for (char *p = t; *p; p++) {
        char close = *p == '(' ? ')' : *p == '[' ? ']' : *p == '*' ? '*' : 0;
        char *e = close ? strchr(p + 1, close) : NULL;
        if (e) { p = e; continue; }
        if (!strncmp(p, "\xe2\x99\xaa", 3)) { p += 2; continue; }          /* ♪ */
        char c = *p == '\n' || *p == '\r' ? ' ' : *p;
        if (c == ' ' && (o == t || o[-1] == ' ')) continue;
        *o++ = c;
    }
    *o = 0;
    char *a = t; while (*a == ' ') a++;
    size_t l = strlen(a);
    while (l && a[l - 1] == ' ') a[--l] = 0;
    char *r = strdup(a);
    free(t);
    return r;
}

char *clips_transcribe_file(const char *wav, voice_stats_t *st, double *seconds)
{
    if (!found_bin[0]) find_whisper();
    if (!found_bin[0] || !found_model[0]) return NULL;
    char clean[1400];
    snprintf(clean, sizeof clean, "%s/whisper-in-%d-%lx.wav", S.dir, (int)getpid(), (unsigned long)pthread_self());
    double t0 = now_s();
    const char *use = voice_prepare(wav, clean, st) == 0 ? clean : wav;
    /* The voice detector (Silero) decides whether there is speech at all: on hiss alone
       whisper invents words ("Get out.") and the detector stops that. Whisper then hears
       the whole recording, because given only the detector's pieces it lost words in
       noisy speech (research log, 2026-12-03: word error 0.30 against 0.02 at +5 dB).
       WG_VAD_MODE=filter gives whisper only the pieces; WG_NO_VAD turns the detector off. */
    const char *mode = getenv("WG_VAD_MODE") ? getenv("WG_VAD_MODE") : "gate";
    int vad = found_vad[0] && !getenv("WG_NO_VAD");
    char *text = transcribe(use, vad);
    if (text && *text && vad && !strcmp(mode, "gate")) { free(text); text = transcribe(use, 0); }
    if (use == clean) unlink(clean);
    if (seconds) *seconds = now_s() - t0;
    return text;
}

static void *worker_main(void *arg)
{
    (void)arg;
    int idle = 0;
    for (;;) {
        sleep(2);
        if (++idle % 30 == 1) { pthread_mutex_lock(&S.lock); find_whisper(); pthread_mutex_unlock(&S.lock); }
        if (!S.set.transcribe || !found_bin[0] || !found_model[0]) continue;
        char file[96] = "", path[1400];
        pthread_mutex_lock(&S.lock);
        for (int i = S.nclips - 1; i >= 0; i--)          /* newest first: that is what people look at */
            if (S.clips[i].state == 0) { snprintf(file, sizeof file, "%s", S.clips[i].file); clip_file(&S.clips[i], path, sizeof path); break; }
        pthread_mutex_unlock(&S.lock);
        if (!file[0]) continue;
        voice_stats_t vs;
        char *text = clips_transcribe_file(path, &vs, NULL);
        /* whisper's markers for no speech */
        if (text && (!*text || strstr(text, "[BLANK_AUDIO]") || !strcmp(text, "[ Silence ]") || !strcmp(text, "(silence)"))) {
            free(text); text = strdup("");
        }
        pthread_mutex_lock(&S.lock);
        for (int i = 0; i < S.nclips; i++)
            if (!strcmp(S.clips[i].file, file) && text && !*text) {
                /* no speech in it: hiss, a carrier or data. Not worth keeping. */
                logmsg("recording %s had no speech; removed", file);
                remove_at(i);
                break;
            } else if (!strcmp(S.clips[i].file, file)) {
                free(S.clips[i].text);
                S.clips[i].text = text;
                S.clips[i].state = text ? 1 : 2;
                text = NULL;
                break;
            }
        save_index();
        pthread_mutex_unlock(&S.lock);
        free(text);
    }
    return NULL;
}

void clips_init(void)
{
    char p[1100]; index_path(p, sizeof p);
    char *txt = read_file(p, NULL);
    jval *j = json_parse(txt);
    free(txt);
    for (jval *e = j && j->type == J_ARR ? j->child : NULL; e; e = e->next) {
        const char *f = json_str(e, "file");
        if (!f) continue;
        clips_add(f, json_num(e, "start", 0), json_num(e, "duration", 0), json_num(e, "frequency", 0),
                  json_str(e, "band") ? json_str(e, "band") : "", mode_from_name(json_str(e, "mode")), (float)json_num(e, "snr", 0));
        clip_t *c = &S.clips[S.nclips - 1];
        c->state = (int)json_num(e, "state", 0);
        const char *t = json_str(e, "text");
        if (t) c->text = strdup(t);
    }
    json_free(j);
    find_whisper();
    pthread_attr_t at;
    pthread_attr_init(&at);
    pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
    pthread_create(&worker, &at, worker_main, NULL);
    pthread_attr_destroy(&at);
}
