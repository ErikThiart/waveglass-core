/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/* The dashboard's web server: static pages (built into the program) and a JSON API. */
#define _GNU_SOURCE
#include "station.h"

#include <arpa/inet.h>
#include <ctype.h>
#include <errno.h>
#include <math.h>
#include <netinet/in.h>
#include <poll.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "msi2500_dsp.h"
#include "rx.h"

#include <fcntl.h>
#include <sys/stat.h>

extern volatile int g_quit;
extern const char *g_webdir;

/* ---- built-in pages ---- */

#define INCBIN(sym, file) \
    __asm__(".section .rodata\n.global " #sym "\n.balign 16\n" #sym ":\n.incbin \"" file "\"\n" \
            ".global " #sym "_end\n" #sym "_end:\n.byte 0\n.previous\n"); \
    extern const char sym[], sym##_end[];

INCBIN(web_index, WEB_DIR "/index.html")
INCBIN(web_js, WEB_DIR "/app.js")
INCBIN(web_css, WEB_DIR "/style.css")
INCBIN(web_icon, WEB_DIR "/icon.svg")

static const struct { const char *path, *type; const char *data, *end; const char *file; } PAGES[] = {
    { "/", "text/html; charset=utf-8", web_index, web_index_end, "index.html" },
    { "/app.js", "text/javascript; charset=utf-8", web_js, web_js_end, "app.js" },
    { "/style.css", "text/css; charset=utf-8", web_css, web_css_end, "style.css" },
    { "/icon.svg", "image/svg+xml", web_icon, web_icon_end, "icon.svg" },
};

/* ---- responses ---- */

static void send_all(int fd, const char *p, size_t n)
{
    while (n) {
        ssize_t w = send(fd, p, n, MSG_NOSIGNAL);
        if (w <= 0) { if (errno == EINTR) continue; return; }
        p += w; n -= (size_t)w;
    }
}

static void respond(int fd, int code, const char *type, const char *body, size_t len, const char *extra)
{
    const char *msg = code == 200 ? "OK" : code == 400 ? "Bad Request" : code == 404 ? "Not Found" : code == 206 ? "Partial Content" : "Error";
    char head[768];
    int n = snprintf(head, sizeof head,
                     "HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\nCache-Control: no-store\r\n"
                     "X-Content-Type-Options: nosniff\r\nConnection: close\r\n%s\r\n",
                     code, msg, type, len, extra ? extra : "");
    send_all(fd, head, (size_t)n);
    send_all(fd, body, len);
}

static void respond_json(int fd, sbuf *b) { respond(fd, 200, "application/json; charset=utf-8", b->s ? b->s : "{}", b->s ? b->len : 2, NULL); }

/* ---- API ---- */

static const char *ACT[] = { "starting", "no-receiver", "scanning", "fm-names", "aircraft", "error", "recording" };

static const char *band_name(const char *id)
{
    const band_t *b = band_by_id(id);
    return b ? b->name : "Unknown";
}

static void api_live(sbuf *b)
{
    double now = now_s();
    pthread_mutex_lock(&S.lock);
    sb_puts(b, "{\"app\":\"" APP_NAME "\",\"version\":\"" STATION_VERSION "\",\"now\":"); sb_jnum(b, now);
    sb_puts(b, ",\"receiverName\":"); sb_jstr(b, S.rx_label);
    sb_puts(b, ",\"scanRate\":"); sb_jnum(b, S.scan_rate);
    sb_printf(b, ",\"setupDone\":%s,\"recording\":", S.set.setup_done ? "true" : "false");
    if (S.activity == ACT_RECORDING) { sb_puts(b, "{\"freq\":"); sb_jnum(b, S.rec_freq); sb_puts(b, ",\"since\":"); sb_jnum(b, S.rec_start); sb_puts(b, "}"); }
    else sb_puts(b, "null");
    sb_printf(b, ",\"activity\":\"%s\",\"detail\":", ACT[S.activity]); sb_jstr(b, S.detail);
    sb_printf(b, ",\"receiver\":%s,\"gain\":%d,\"level\":", S.receiver_present ? "true" : "false", S.gain_now);
    sb_jnum(b, round(S.level_rms * 10) / 10);
    sb_puts(b, ",\"hop\":"); sb_jnum(b, S.hop);
    sb_printf(b, ",\"hopsPerSweep\":%d,\"sweepSeconds\":", S.hops_per_sweep); sb_jnum(b, round(S.sweep_seconds * 100) / 100);
    sb_printf(b, ",\"sweeps\":%llu,\"sweepsTotal\":%llu,\"started\":", (unsigned long long)S.sweeps, (unsigned long long)S.sweeps_total);
    sb_jnum(b, S.started);
    sb_puts(b, ",\"scannedTotal\":"); sb_jnum(b, round(S.scanned_total));
    sb_puts(b, ",\"place\":"); sb_jstr(b, S.set.place);
    sb_printf(b, ",\"samplesLost\":%llu", (unsigned long long)S.samples_lost);

    /* on air now: voice channels heard in the last sweep (the scanner's carrier limit) */
    double voice_min = S.voice_min_bw > 0 ? S.voice_min_bw : 2500;
    int interference = 0, digital = 0;
    sb_puts(b, ",\"onAir\":[");
    for (int i = 0; i < S.nsig; i++) {
        signal_t *s = &S.sig[i];
        double on = 0; for (int k = 0; k < s->nrecent; k++) on += s->recent[k];
        int dig = s->bandwidth >= 16000 && s->bandwidth <= 30000 && s->mode != M_WFM && s->nrecent >= 6 && on / s->nrecent > 0.8;
        if (s->interference) { interference++; continue; }
        if (dig) { digital++; continue; }
        if (!(s->on_now || (now - s->last < 60 && s->hits >= 1)) || !strcmp(s->band, "fm") || s->bandwidth < voice_min) continue;
        channel_t *c = channel_find(s->freq);
        double since = c && c->ntx ? c->tx[c->ntx - 1].start : s->last;
        sb_puts(b, "{\"freq\":"); sb_jnum(b, s->freq);
        sb_puts(b, ",\"band\":"); sb_jstr(b, s->band);
        sb_puts(b, ",\"bandName\":"); sb_jstr(b, band_name(s->band));
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_friendly(s->mode));
        sb_puts(b, ",\"snr\":"); sb_jnum(b, round(s->snr));
        sb_puts(b, ",\"bw\":"); sb_jnum(b, round(s->bandwidth / 100) * 100);
        sb_puts(b, ",\"since\":"); sb_jnum(b, since);
        sb_puts(b, ",\"last\":"); sb_jnum(b, s->last);
        sb_printf(b, ",\"live\":%s,\"digital\":%s", s->on_now ? "true" : "false", c && c->digital_at > now - 6 * 3600 ? "true" : "false");
        sb_printf(b, ",\"count\":%d,\"confirmed\":%s,\"reason\":", c ? c->count : 0,
                  (s->hits >= 2 || s->snr >= 18) ? "true" : "false");
        sb_jstr(b, s->reason);
        sb_puts(b, "},");
    }
    sb_trim_comma(b);
    sb_printf(b, "],\"tracked\":%d,\"interference\":%d,\"digital\":%d", S.nsig, interference, digital);

    sb_puts(b, ",\"panoramas\":[");
    for (int i = 0; i < S.npano; i++) {
        panorama_t *p = &S.pano[i];
        int out = p->n < 480 ? p->n : 480;
        sb_puts(b, "{\"key\":"); sb_jstr(b, p->key);
        sb_puts(b, ",\"band\":"); sb_jstr(b, p->band);
        sb_puts(b, ",\"name\":"); sb_jstr(b, band_name(p->band));
        sb_puts(b, ",\"lo\":"); sb_jnum(b, p->lo);
        sb_puts(b, ",\"hi\":"); sb_jnum(b, p->hi);
        sb_puts(b, ",\"floor\":"); sb_jnum(b, round(p->floor));
        sb_puts(b, ",\"updated\":"); sb_jnum(b, p->updated);
        sb_puts(b, ",\"levels\":[");
        for (int k = 0; k < out; k++) {
            int a = (int)((long)k * p->n / out), z = (int)((long)(k + 1) * p->n / out);
            float m = -140;
            for (int j = a; j < z && j < p->n; j++) if (p->levels[j] > m) m = p->levels[j];
            sb_printf(b, k ? ",%d" : "%d", (int)lroundf(m));
        }
        sb_puts(b, "]},");
    }
    sb_trim_comma(b);

    sb_printf(b, "],\"aircraft\":{\"minutes\":%d,\"active\":%s,\"sessionEnd\":", S.set.aircraft_minutes,
              S.activity == ACT_AIRCRAFT ? "true" : "false");
    sb_jnum(b, S.air_session_end);
    sb_puts(b, ",\"next\":"); sb_jnum(b, S.air_next);
    sb_printf(b, ",\"messages\":%llu,\"list\":[", (unsigned long long)S.air_messages);
    for (int i = 0; i < S.nair; i++) {
        aircraft_t *a = &S.air[i];
        if (now - a->last > 20 * 60) continue;
        sb_printf(b, "{\"icao\":\"%06X\",\"callsign\":", a->icao); sb_jstr(b, a->callsign);
        sb_puts(b, ",\"altitude\":"); if (a->has_alt) sb_printf(b, "%d", a->altitude); else sb_puts(b, "null");
        sb_puts(b, ",\"speed\":"); if (a->has_vel) sb_jnum(b, round(a->speed)); else sb_puts(b, "null");
        sb_puts(b, ",\"track\":"); if (a->has_vel) sb_jnum(b, round(a->track)); else sb_puts(b, "null");
        sb_puts(b, ",\"vrate\":"); if (a->has_vrate) sb_printf(b, "%d", a->vrate); else sb_puts(b, "null");
        if (a->has_pos) {
            sb_puts(b, ",\"lat\":"); sb_jnum(b, round(a->lat * 1e5) / 1e5);
            sb_puts(b, ",\"lon\":"); sb_jnum(b, round(a->lon * 1e5) / 1e5);
            sb_puts(b, ",\"trail\":[");
            for (int k = 0; k < a->ntrail; k++)
                sb_printf(b, "%s[%.5f,%.5f]", k ? "," : "", a->trail[k][0], a->trail[k][1]);
            sb_puts(b, "]");
        }
        sb_puts(b, ",\"last\":"); sb_jnum(b, a->last);
        sb_printf(b, ",\"messages\":%d,\"level\":", a->messages); sb_jnum(b, round(a->level));
        sb_puts(b, "},");
    }
    sb_trim_comma(b);
    sb_puts(b, "]}}");
    pthread_mutex_unlock(&S.lock);
}

static int cmp_txn_end_desc(const void *a, const void *b)
{
    const double *x = a, *y = b;   /* [end, start, ch index] */
    return x[0] < y[0] ? 1 : x[0] > y[0] ? -1 : 0;
}

static int cmp_ch_count(const void *a, const void *b)
{
    const channel_t *x = *(channel_t *const *)a, *y = *(channel_t *const *)b;
    if (x->count != y->count) return y->count - x->count;
    return x->last < y->last ? 1 : -1;
}

static void put_profile24(sbuf *b, const double *v168, const double *obs168)
{
    sb_puts(b, "[");
    for (int hr = 0; hr < 24; hr++) {
        double on = 0, seen = 0;
        for (int d = 0; d < 7; d++) { on += v168[d * 24 + hr]; seen += obs168 ? obs168[d * 24 + hr] : 0; }
        if (hr) sb_puts(b, ",");
        if (!obs168) sb_jnum(b, round(on));
        else if (seen < 30) sb_puts(b, "null");
        else sb_jnum(b, round(fmin(on / seen, 1) * 1000) / 1000);
    }
    sb_puts(b, "]");
}

static const bandact_t *find_band(const char *id)
{
    for (int i = 0; i < S.nbands; i++) if (!strcmp(S.bands[i].band, id)) return &S.bands[i];
    return NULL;
}

static void api_history(sbuf *b)
{
    pthread_mutex_lock(&S.lock);
    double now = now_s();
    long total_tx = 0; double first = now;
    for (int i = 0; i < S.nch; i++) { total_tx += S.ch[i].count; if (S.ch[i].first > 0 && S.ch[i].first < first) first = S.ch[i].first; }
    int regulars = 0;
    for (int i = 0; i < S.ntx; i++) if (S.tx[i].transmissions >= 3 && S.tx[i].samples >= 4 && channel_find(S.tx[i].channel)) regulars++;
    int named = 0;
    for (int i = 0; i < S.nst; i++) if (S.st[i].name[0]) named++;

    sb_printf(b, "{\"now\":%.0f,\"totals\":{\"channels\":%d,\"transmissions\":%ld,\"transmitters\":%d,\"regulars\":%d,"
                 "\"stations\":%d,\"named\":%d,\"aircraft\":%d,\"scannedSeconds\":%.0f,\"since\":%.0f,\"sweeps\":%llu}",
              now, S.nch, total_tx, S.ntx, regulars, S.nst, named, S.nplanes, S.scanned_total, first,
              (unsigned long long)S.sweeps_total);

    /* feed: the newest transmissions */
    size_t ntot = 0;
    for (int i = 0; i < S.nch; i++) ntot += (size_t)S.ch[i].ntx;
    double *all = malloc(sizeof(double) * 3 * (ntot + 1));
    size_t k = 0;
    for (int i = 0; i < S.nch; i++)
        for (int j = 0; j < S.ch[i].ntx; j++) { all[3 * k] = S.ch[i].tx[j].end; all[3 * k + 1] = S.ch[i].tx[j].start; all[3 * k + 2] = i; k++; }
    qsort(all, k, sizeof(double) * 3, cmp_txn_end_desc);
    sb_puts(b, ",\"feed\":[");
    for (size_t i = 0; i < k && i < 200; i++) {
        channel_t *c = &S.ch[(int)all[3 * i + 2]];
        sb_puts(b, "{\"freq\":"); sb_jnum(b, c->freq);
        sb_puts(b, ",\"band\":"); sb_jstr(b, c->band);
        sb_puts(b, ",\"bandName\":"); sb_jstr(b, band_name(c->band));
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_friendly(c->mode));
        sb_printf(b, ",\"start\":%.0f,\"end\":%.0f,\"count\":%d},", all[3 * i + 1], all[3 * i], c->count);
    }
    sb_trim_comma(b);
    free(all);

    /* channels, busiest first */
    channel_t **cl = malloc(sizeof *cl * (size_t)(S.nch + 1));
    for (int i = 0; i < S.nch; i++) cl[i] = &S.ch[i];
    qsort(cl, (size_t)S.nch, sizeof *cl, cmp_ch_count);
    sb_puts(b, "],\"channels\":[");
    for (int i = 0; i < S.nch && i < 300; i++) {
        channel_t *c = cl[i];
        double on = 0; for (int h = 0; h < WEEK_HOURS; h++) on += c->onair[h];
        int nx = 0; for (int x = 0; x < S.ntx; x++) if (S.tx[x].channel == c->freq && S.tx[x].transmissions >= 3 && S.tx[x].samples >= 4) nx++;
        const bandact_t *ba = find_band(c->band);
        int week = c->ntx;
        sb_puts(b, "{\"freq\":"); sb_jnum(b, c->freq);
        sb_puts(b, ",\"band\":"); sb_jstr(b, c->band);
        sb_puts(b, ",\"bandName\":"); sb_jstr(b, band_name(c->band));
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_friendly(c->mode));
        sb_printf(b, ",\"count\":%d,\"week\":%d,\"onAir\":%.0f,\"first\":%.0f,\"last\":%.0f,\"regulars\":%d,\"starred\":%s,\"digital\":%s,\"profile\":",
                  c->count, week, on, c->first, c->last, nx, c->alert ? "true" : "false",
                  c->digital_at > now - 6 * 3600 ? "true" : "false");
        put_profile24(b, c->onair, ba ? ba->observed : NULL);
        sb_puts(b, "},");
    }
    sb_trim_comma(b);
    free(cl);

    /* busy times, per band and all together */
    sb_puts(b, "],\"heatmap\":{");
    for (int i = 0; i < S.nbands; i++) {
        bandact_t *ba = &S.bands[i];
        sb_jstr(b, ba->band);
        sb_puts(b, ":{\"busy\":[");
        for (int h = 0; h < WEEK_HOURS; h++) {
            if (h) sb_puts(b, ",");
            if (ba->observed[h] < 30) sb_puts(b, "null");
            else sb_jnum(b, round(fmin(ba->busy[h] / ba->observed[h], 1) * 1000) / 1000);
        }
        double obs = 0; for (int h = 0; h < WEEK_HOURS; h++) obs += ba->observed[h];
        sb_puts(b, "],\"observed\":"); sb_jnum(b, round(obs));
        sb_puts(b, "},");
    }
    sb_trim_comma(b);

    /* transmitters */
    sb_puts(b, "},\"transmitters\":[");
    for (int i = 0; i < S.ntx; i++) {
        xmtr_t *t = &S.tx[i];
        int est = t->transmissions >= 3 && t->samples >= 4;
        if ((!est && !t->name[0]) || !channel_find(t->channel)) continue;   /* its channel was found to be interference */
        double on = 0; for (int h = 0; h < WEEK_HOURS; h++) on += t->onair[h];
        double lsd = sqrt(t->level_var);
        const char *kind = t->samples < 6 ? "unknown" : lsd < 3 ? "fixed" : lsd > 5.5 ? "mobile" : "unknown";
        sb_puts(b, "{\"id\":"); sb_jstr(b, t->id);
        sb_puts(b, ",\"channel\":"); sb_jnum(b, t->channel);
        sb_puts(b, ",\"band\":"); sb_jstr(b, t->band);
        sb_puts(b, ",\"bandName\":"); sb_jstr(b, band_name(t->band));
        sb_puts(b, ",\"tag\":"); sb_jstr(b, t->tag);
        sb_puts(b, ",\"name\":"); sb_jstr(b, t->name);
        sb_printf(b, ",\"offset\":%.0f,\"offsetSD\":%.0f,\"level\":%.1f,\"levelSD\":%.1f,\"kind\":\"%s\","
                     "\"transmissions\":%d,\"onAir\":%.0f,\"longest\":%.0f,\"first\":%.0f,\"last\":%.0f,\"days\":%d,\"hours\":",
                  t->offset, sqrt(t->offset_var), t->level, lsd, kind, t->transmissions, on, t->longest, t->first, t->last, t->ndays);
        put_profile24(b, t->onair, NULL);
        sb_puts(b, "},");
    }
    sb_trim_comma(b);

    sb_puts(b, "],\"stations\":[");
    for (int i = 0; i < S.nst; i++) {
        fmstation_t *x = &S.st[i];
        sb_puts(b, "{\"freq\":"); sb_jnum(b, x->freq);
        sb_puts(b, ",\"snr\":"); sb_jnum(b, round(x->snr));
        sb_printf(b, ",\"last\":%.0f,\"name\":", x->last); sb_jstr(b, x->name);
        sb_puts(b, ",\"text\":"); sb_jstr(b, x->text);
        const char *pty = x->pty > 0 ? msid_rds_pty_name(x->pty) : NULL;
        sb_puts(b, ",\"type\":"); sb_jstr(b, pty ? pty : "");
        sb_printf(b, ",\"tries\":%d,\"namedAt\":%.0f},", x->tries, x->named_at);
    }
    sb_trim_comma(b);

    sb_puts(b, "],\"planes\":[");
    for (int i = 0; i < S.nplanes; i++) {
        plane_log_t *p = &S.planes[i];
        sb_printf(b, "{\"icao\":\"%06X\",\"callsign\":", p->icao); sb_jstr(b, p->callsign);
        sb_printf(b, ",\"first\":%.0f,\"last\":%.0f,\"sightings\":%d,\"messages\":%d,\"maxAltitude\":%d,\"position\":%s},",
                  p->first, p->last, p->sightings, p->messages, p->max_alt, p->had_pos ? "true" : "false");
    }
    sb_trim_comma(b);
    sb_puts(b, "]}");
    pthread_mutex_unlock(&S.lock);
}

static void api_settings(sbuf *b)
{
    pthread_mutex_lock(&S.lock);
    settings_t *s = &S.set;
    sb_puts(b, "{\"bands\":[");
    for (int i = 0; i < NBANDS; i++) {
        const band_t *x = &BANDS[i];
        int on = 0;
        for (int k = 0; k < s->nscan; k++) if (!strcmp(s->scan[k], x->id)) on = 1;
        sb_puts(b, "{\"id\":"); sb_jstr(b, x->id);
        sb_puts(b, ",\"name\":"); sb_jstr(b, x->name);
        sb_puts(b, ",\"subtitle\":"); sb_jstr(b, x->subtitle);
        sb_puts(b, ",\"about\":"); sb_jstr(b, x->about);
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_friendly(x->mode));
        sb_printf(b, ",\"lo\":%.0f,\"hi\":%.0f,\"enabled\":%s},", x->ranges[0][0], x->ranges[x->nranges - 1][1], on ? "true" : "false");
    }
    sb_trim_comma(b);
    sb_printf(b, "],\"gain\":%d,\"threshold\":", s->gain); sb_jnum(b, s->threshold);
    sb_printf(b, ",\"aircraftMinutes\":%d,\"fmNames\":%s,\"ppm\":", s->aircraft_minutes, s->fm_names ? "true" : "false");
    sb_jnum(b, s->ppm);
    sb_puts(b, ",\"grid\":"); sb_jstr(b, s->grid);
    sb_printf(b, ",\"gridPrecise\":%s", s->grid_precise ? "true" : "false");
    sb_puts(b, ",\"antenna\":"); sb_jstr(b, s->antenna);
    sb_puts(b, ",\"place\":"); sb_jstr(b, s->place);
    sb_puts(b, ",\"contributor\":"); sb_jstr(b, s->contributor);
    sb_puts(b, ",\"dataDir\":"); sb_jstr(b, S.dir);
    sb_puts(b, ",\"app\":\"" APP_NAME "\",\"version\":\"" STATION_VERSION "\",\"receiver\":"); sb_jstr(b, s->receiver);
    sb_puts(b, ",\"receiverName\":"); sb_jstr(b, S.rx_label);
    sb_puts(b, ",\"receivers\":[");
    const rx_backend *rx[] = { &RX_MSI, &RX_RTL };
    for (int i = 0; i < 2; i++) {
        sb_puts(b, i ? ",{\"id\":" : "{\"id\":"); sb_jstr(b, rx[i]->id);
        sb_puts(b, ",\"label\":"); sb_jstr(b, rx[i]->label);
        sb_printf(b, ",\"attached\":%d}", rx[i]->count());
    }
    sb_printf(b, "],\"light\":%s,\"record\":%d,\"clipsMB\":%d,\"transcribe\":%s,\"transcriber\":",
              s->light ? "true" : "false", s->record, s->clips_mb, s->transcribe ? "true" : "false");
    sb_jstr(b, whisper_status());
    sb_puts(b, ",\"telegramToken\":"); sb_jstr(b, s->tg_token[0] ? "set" : "");
    sb_puts(b, ",\"telegramChat\":"); sb_jstr(b, s->tg_chat);
    sb_puts(b, ",\"ntfyUrl\":"); sb_jstr(b, s->ntfy_url);
    sb_printf(b, ",\"alertStarred\":%s,\"alertNewTransmitter\":%s,\"alertAircraft\":%s",
              s->alert_starred ? "true" : "false", s->alert_new_xmtr ? "true" : "false", s->alert_aircraft ? "true" : "false");
    sb_printf(b, ",\"share\":%s,\"shareUrl\":", s->share ? "true" : "false"); sb_jstr(b, s->share_url);
    sb_puts(b, ",\"shareLast\":"); sb_jnum(b, s->share_last);
    int queued = atlas_queued();
    sb_puts(b, ",\"shareNext\":"); sb_jnum(b, queued ? s->share_next : s->share_snap + 7 * 86400);
    sb_printf(b, ",\"shareQueued\":%d,\"clockSynced\":%s", queued, clock_synced() ? "true" : "false");
    sb_puts(b, ",\"shareStatus\":"); sb_jstr(b, s->share_status);
    sb_printf(b, ",\"setupDone\":%s}", s->setup_done ? "true" : "false");
    pthread_mutex_unlock(&S.lock);
}

static int valid_grid(const char *g)
{
    size_t n = strlen(g);
    if (n == 0) return 1;
    if (n != 4 && n != 6 && n != 8) return 0;
    if (g[0] < 'A' || g[0] > 'R' || g[1] < 'A' || g[1] > 'R' || g[2] < '0' || g[2] > '9' || g[3] < '0' || g[3] > '9') return 0;
    if (n >= 6 && (g[4] < 'a' || g[4] > 'x' || g[5] < 'a' || g[5] > 'x')) return 0;
    if (n == 8 && (g[6] < '0' || g[6] > '9' || g[7] < '0' || g[7] > '9')) return 0;
    return 1;
}

static const char *post_settings(const char *body)
{
    jval *j = json_parse(body);
    if (!j || j->type != J_OBJ) { json_free(j); return "That wasn't valid JSON."; }
    const char *err = NULL;
    pthread_mutex_lock(&S.lock);
    settings_t s = S.set;
    jval *a = json_get(j, "scan");
    if (a && a->type == J_ARR) {
        s.nscan = 0;
        for (jval *e = a->child; e && s.nscan < 16; e = e->next)
            if (e->type == J_STR && band_by_id(e->str)) snprintf(s.scan[s.nscan++], 12, "%s", e->str);
        if (!s.nscan) err = "Pick at least one band to scan.";
    }
    s.gain = (int)fmax(0, fmin(102, json_num(j, "gain", s.gain)));
    s.threshold = (float)fmax(6, fmin(30, json_num(j, "threshold", s.threshold)));
    s.aircraft_minutes = (int)fmax(0, fmin(10, json_num(j, "aircraftMinutes", s.aircraft_minutes)));
    s.fm_names = json_num(j, "fmNames", s.fm_names) != 0;
    s.ppm = fmax(-200, fmin(200, json_num(j, "ppm", s.ppm)));
    const char *v;
    if ((v = json_str(j, "grid"))) {
        char g[12] = "";
        size_t n = strlen(v);
        if (n == 4 || n == 6 || n == 8) {
            for (size_t i = 0; i < n; i++) g[i] = (char)(i < 2 ? (v[i] & ~0x20) : i == 4 || i == 5 ? (v[i] | 0x20) : v[i]);
            g[n] = 0;
        } else if (n) err = "A grid square has 6 or 8 characters, like JF96fc or JF96fc42.";
        if (!err && !valid_grid(g)) err = "That doesn't look like a grid square (example: KF15).";
        if (!err) snprintf(s.grid, sizeof s.grid, "%s", g);
    }
    if ((v = json_str(j, "antenna"))) snprintf(s.antenna, sizeof s.antenna, "%s", v);
    if ((v = json_str(j, "place"))) snprintf(s.place, sizeof s.place, "%s", v);
    if ((v = json_str(j, "receiver"))) {
        if (strcmp(v, "auto") && !rx_find(v)) err = "Unknown receiver.";
        else snprintf(s.receiver, sizeof s.receiver, "%s", v);
    }
    s.light = json_num(j, "light", s.light) != 0;
    s.record = (int)fmax(0, fmin(2, json_num(j, "record", s.record)));
    s.clips_mb = (int)fmax(20, fmin(100000, json_num(j, "clipsMB", s.clips_mb)));
    s.transcribe = json_num(j, "transcribe", s.transcribe) != 0;
    if ((v = json_str(j, "telegramToken")) && strcmp(v, "set")) {
        for (const char *c = v; *c; c++) if (!(isalnum((unsigned char)*c) || *c == ':' || *c == '_' || *c == '-')) { err = "That Telegram token has characters a token never has."; break; }
        if (!err) snprintf(s.tg_token, sizeof s.tg_token, "%s", v);
    }
    if ((v = json_str(j, "telegramChat"))) snprintf(s.tg_chat, sizeof s.tg_chat, "%s", v);
    if ((v = json_str(j, "ntfyUrl"))) {
        if (*v && strncmp(v, "https://", 8) && strncmp(v, "http://", 7)) err = "The ntfy address starts with https://, like https://ntfy.sh/your-topic.";
        else snprintf(s.ntfy_url, sizeof s.ntfy_url, "%s", v);
    }
    s.alert_starred = json_num(j, "alertStarred", s.alert_starred) != 0;
    s.alert_new_xmtr = json_num(j, "alertNewTransmitter", s.alert_new_xmtr) != 0;
    s.alert_aircraft = json_num(j, "alertAircraft", s.alert_aircraft) != 0;
    s.share = json_num(j, "share", s.share) != 0;
    s.grid_precise = json_num(j, "gridPrecise", s.grid_precise) != 0;
    s.setup_done = json_num(j, "setupDone", s.setup_done) != 0;
    if (!err) {
        int replan = s.nscan != S.set.nscan || memcmp(s.scan, S.set.scan, sizeof s.scan) || s.gain != S.set.gain || s.ppm != S.set.ppm
                     || s.light != S.set.light;
        if (strcmp(s.receiver, S.set.receiver)) S.reopen = 1;
        if (json_get(j, "aircraftMinutes") && s.aircraft_minutes != S.set.aircraft_minutes) S.air_next = now_s() + 30;
        S.set = s;
        settings_save();
        if (replan) radio_replan();
    }
    pthread_mutex_unlock(&S.lock);
    json_free(j);
    return err;
}

static const char *post_transmitter(const char *body)
{
    jval *j = json_parse(body);
    const char *id = json_str(j, "id"), *name = json_str(j, "name");
    const char *err = "Unknown transmitter.";
    pthread_mutex_lock(&S.lock);
    for (int i = 0; id && i < S.ntx; i++)
        if (!strcmp(S.tx[i].id, id)) {
            snprintf(S.tx[i].name, sizeof S.tx[i].name, "%s", name ? name : "");
            S.dirty = 1;
            err = NULL;
        }
    pthread_mutex_unlock(&S.lock);
    json_free(j);
    return err;
}

static const char *post_channel(const char *body)
{
    jval *j = json_parse(body);
    double f = json_num(j, "freq", 0);
    const char *err = "Unknown channel.";
    pthread_mutex_lock(&S.lock);
    channel_t *c = f > 0 ? channel_find(f) : NULL;
    if (c) { c->alert = json_num(j, "starred", c->alert) != 0; S.dirty = 1; err = NULL; }
    pthread_mutex_unlock(&S.lock);
    json_free(j);
    return err;
}

static int safe_clip_name(const char *n)
{
    if (!*n || n[0] == '/' || strstr(n, "..") || strlen(n) > 90) return 0;
    for (const char *c = n; *c; c++)
        if (!(isalnum((unsigned char)*c) || *c == '-' || *c == '_' || *c == '.' || *c == '/')) return 0;
    return 1;
}

static const char *post_clip_delete(const char *body)
{
    jval *j = json_parse(body);
    const char *f = json_str(j, "file");
    const char *err = "Unknown recording.";
    if (f && safe_clip_name(f)) {
        pthread_mutex_lock(&S.lock);
        if (clips_delete(f) == 0) err = NULL;
        pthread_mutex_unlock(&S.lock);
    }
    json_free(j);
    return err;
}

/* /clips/<day>/<file>.wav, with Range support so the audio player can seek */
static void serve_clip(int fd, const char *name, const char *req)
{
    char p[1600];
    struct stat st;
    snprintf(p, sizeof p, "%s/clips/%s", S.dir, name);
    int f = safe_clip_name(name) && strlen(name) > 4 && !strcmp(name + strlen(name) - 4, ".wav") ? open(p, O_RDONLY) : -1;
    if (f < 0 || fstat(f, &st) != 0) {
        if (f >= 0) close(f);
        respond(fd, 404, "text/plain", "Not found", 9, NULL);
        return;
    }
    size_t size = (size_t)st.st_size, a = 0, z = size ? size - 1 : 0;
    int partial = 0;
    const char *r = strcasestr(req, "\r\nRange: bytes=");
    if (r && size) {
        r += 17;
        char *e;
        unsigned long x = strtoul(r, &e, 10);
        if (e != r && *e == '-') {
            a = x < size ? x : size - 1;
            if (e[1] >= '0' && e[1] <= '9') { unsigned long y = strtoul(e + 1, NULL, 10); z = y < size ? y : size - 1; }
            if (z < a) z = a;
            partial = 1;
        }
    }
    size_t len = size ? z - a + 1 : 0;
    char head[512];
    int n = snprintf(head, sizeof head, "HTTP/1.1 %s\r\nContent-Type: audio/wav\r\nContent-Length: %zu\r\nAccept-Ranges: bytes\r\n",
                     partial ? "206 Partial Content" : "200 OK", len);
    if (partial) n += snprintf(head + n, sizeof head - (size_t)n, "Content-Range: bytes %zu-%zu/%zu\r\n", a, z, size);
    n += snprintf(head + n, sizeof head - (size_t)n, "Cache-Control: max-age=3600\r\nConnection: close\r\n\r\n");
    send_all(fd, head, (size_t)n);
    lseek(f, (off_t)a, SEEK_SET);
    char buf[65536];
    while (len) {
        ssize_t got = read(f, buf, len < sizeof buf ? len : sizeof buf);
        if (got <= 0) break;
        send_all(fd, buf, (size_t)got);
        len -= (size_t)got;
    }
    close(f);
}

static void url_decode(char *s)
{
    char *o = s;
    for (; *s; s++) {
        if (*s == '+') *o++ = ' ';
        else if (*s == '%' && isxdigit((unsigned char)s[1]) && isxdigit((unsigned char)s[2])) {
            char h[3] = { s[1], s[2], 0 };
            *o++ = (char)strtol(h, NULL, 16);
            s += 2;
        } else *o++ = *s;
    }
    *o = 0;
}

static void send_export(int fd, const char *name, const char *type, void (*fn)(sbuf *))
{
    sbuf b; sb_init(&b);
    pthread_mutex_lock(&S.lock);
    fn(&b);
    pthread_mutex_unlock(&S.lock);
    char extra[256];
    snprintf(extra, sizeof extra, "Content-Disposition: attachment; filename=\"%s\"\r\n", name);
    respond(fd, 200, type, b.s ? b.s : "", b.len, extra);
    sb_free(&b);
}

/* ---- connections ---- */

static void serve_static(int fd, const char *path)
{
    for (size_t i = 0; i < sizeof PAGES / sizeof PAGES[0]; i++) {
        if (strcmp(path, PAGES[i].path) && !(i == 0 && !strcmp(path, "/index.html"))) continue;
        if (g_webdir) {               /* development: serve from disk */
            char p[2048];
            snprintf(p, sizeof p, "%s/%s", g_webdir, PAGES[i].file);
            size_t n;
            char *d = read_file(p, &n);
            if (d) { respond(fd, 200, PAGES[i].type, d, n, NULL); free(d); return; }
        }
        respond(fd, 200, PAGES[i].type, PAGES[i].data, (size_t)(PAGES[i].end - PAGES[i].data), NULL);
        return;
    }
    const char *nf = "Not found";
    respond(fd, 404, "text/plain", nf, strlen(nf), NULL);
}

static void *conn_main(void *arg)
{
    int fd = (int)(intptr_t)arg;
    struct timeval tv = { 10, 0 };
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    sbuf req; sb_init(&req);
    char tmp[8192];
    size_t head_end = 0, want = 0;
    for (;;) {
        ssize_t n = recv(fd, tmp, sizeof tmp, 0);
        if (n <= 0) break;
        sb_putn(&req, tmp, (size_t)n);
        if (!head_end) {
            char *e = strstr(req.s, "\r\n\r\n");
            if (e) {
                head_end = (size_t)(e - req.s) + 4;
                char *cl = strcasestr(req.s, "\r\nContent-Length:");
                want = head_end + (cl && cl < e ? (size_t)strtoul(cl + 17, NULL, 10) : 0);
            }
        }
        if (head_end && req.len >= want) break;
        if (req.len > (1 << 20)) break;
    }
    if (!head_end) goto out;

    char method[8] = "", path[512] = "";
    sscanf(req.s, "%7s %511s", method, path);
    char *q = strchr(path, '?'), query[256] = "";
    if (q) {
        *q = 0;
        const char *qp = strstr(q + 1, "q=");
        if (qp && (qp == q + 1 || qp[-1] == '&')) {
            snprintf(query, sizeof query, "%s", qp + 2);
            char *amp = strchr(query, '&'); if (amp) *amp = 0;
            url_decode(query);
        }
    }
    const char *body = req.s + head_end;

    if (!strcmp(method, "GET")) {
        sbuf b; sb_init(&b);
        if (!strcmp(path, "/api/live")) { api_live(&b); respond_json(fd, &b); }
        else if (!strcmp(path, "/api/history")) { api_history(&b); respond_json(fd, &b); }
        else if (!strcmp(path, "/api/settings")) { api_settings(&b); respond_json(fd, &b); }
        else if (!strcmp(path, "/api/clips")) {
            pthread_mutex_lock(&S.lock); clips_json(&b, query, 300); pthread_mutex_unlock(&S.lock);
            respond_json(fd, &b);
        }
        else if (!strncmp(path, "/clips/", 7)) serve_clip(fd, path + 7, req.s);
        else if (!strcmp(path, "/export/activity.json")) send_export(fd, "activity.json", "application/json", export_activity);
        else if (!strcmp(path, "/export/spectrum-summary.json")) send_export(fd, "spectrum-summary.json", "application/json", export_summary);
        else if (!strcmp(path, "/export/dataset.csv")) send_export(fd, "waveglass-dataset.csv", "text/csv", export_csv);
        else if (!strcmp(path, "/export/transmissions.csv")) send_export(fd, "transmissions.csv", "text/csv", export_transmissions_csv);
        else if (!strcmp(path, "/export/aircraft.csv")) send_export(fd, "aircraft.csv", "text/csv", export_aircraft_csv);
        else serve_static(fd, path);
        sb_free(&b);
    } else if (!strcmp(method, "POST")) {
        const char *err = "Unknown request.";
        if (!strcmp(path, "/api/settings")) err = post_settings(body);
        else if (!strcmp(path, "/api/transmitter")) err = post_transmitter(body);
        else if (!strcmp(path, "/api/channel")) err = post_channel(body);
        else if (!strcmp(path, "/api/clip-delete")) err = post_clip_delete(body);
        else if (!strcmp(path, "/api/alert-test")) { static char e[200]; err = notify_test(e, sizeof e) ? e : NULL; }
        else if (!strcmp(path, "/api/atlas-send")) { atlas_upload_now(); err = NULL; }
        sbuf b; sb_init(&b);
        if (err) { sb_puts(&b, "{\"error\":"); sb_jstr(&b, err); sb_puts(&b, "}"); respond(fd, 400, "application/json", b.s, b.len, NULL); }
        else { sb_puts(&b, "{\"ok\":true}"); respond_json(fd, &b); }
        sb_free(&b);
    } else {
        respond(fd, 400, "text/plain", "Bad request", 11, NULL);
    }
out:
    sb_free(&req);
    close(fd);
    return NULL;
}

int web_serve(const char *addr, int port)
{
    int s = socket(AF_INET, SOCK_STREAM, 0);
    if (s < 0) return -1;
    int one = 1;
    setsockopt(s, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    struct sockaddr_in sa = { .sin_family = AF_INET, .sin_port = htons((uint16_t)port) };
    if (inet_pton(AF_INET, addr, &sa.sin_addr) != 1) { close(s); return -1; }
    if (bind(s, (struct sockaddr *)&sa, sizeof sa) < 0 || listen(s, 32) < 0) {
        logmsg("can't listen on %s:%d: %s", addr, port, strerror(errno));
        close(s);
        return -1;
    }
    logmsg("dashboard on http://%s:%d/", addr, port);
    while (!g_quit) {
        struct pollfd p = { s, POLLIN, 0 };
        if (poll(&p, 1, 500) <= 0) continue;
        int c = accept(s, NULL, NULL);
        if (c < 0) continue;
        pthread_t t;
        pthread_attr_t at;
        pthread_attr_init(&at);
        pthread_attr_setdetachstate(&at, PTHREAD_CREATE_DETACHED);
        if (pthread_create(&t, &at, conn_main, (void *)(intptr_t)c) != 0) close(c);
        pthread_attr_destroy(&at);
    }
    close(s);
    return 0;
}
