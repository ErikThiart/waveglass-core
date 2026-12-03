/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * The activity history: when each channel and band is busy, every transmission
 * of the last week, transmitter fingerprints, FM station names and the aircraft
 * log. It is a port of the Waveglass Mac app's ActivityLog and TransmitterBook,
 * and it is stored in the same activity.json format, so the Mac app can open it.
 */
#define _GNU_SOURCE
#include "station.h"

#include <fcntl.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define JOIN_GAP        8.0
#define KEEP_TX         (7 * 86400.0)
#define MAX_CHANNELS    600
#define XM_MAX_PER_CH   8
#define XM_MAX_TOTAL    2000
#define XM_OFFSET_SPREAD 220.0
#define MAX_PLANES      5000

static double last_save;

/* ---- time ---- */

void week_hour_init(void) { tzset(); }

int week_hour(double t)
{
    time_t s = (time_t)t;
    struct tm tm;
    localtime_r(&s, &tm);
    return ((tm.tm_wday + 6) % 7) * 24 + tm.tm_hour;
}

void day_key(double t, char out[11])
{
    time_t s = (time_t)t;
    struct tm tm;
    localtime_r(&s, &tm);
    strftime(out, 11, "%Y-%m-%d", &tm);
}

void day_utc(double t, char out[11])
{
    time_t s = (time_t)t;
    struct tm tm;
    gmtime_r(&s, &tm);
    strftime(out, 11, "%Y-%m-%d", &tm);
}

void uuid_new(char out[40])
{
    unsigned char b[16];
    int fd = open("/dev/urandom", O_RDONLY);
    if (fd < 0 || read(fd, b, 16) != 16) {
        for (int i = 0; i < 16; i++) b[i] = (unsigned char)(rand() ^ (int)time(NULL));
    }
    if (fd >= 0) close(fd);
    b[6] = (unsigned char)((b[6] & 0x0F) | 0x40);
    b[8] = (unsigned char)((b[8] & 0x3F) | 0x80);
    snprintf(out, 40, "%02X%02X%02X%02X-%02X%02X-%02X%02X-%02X%02X-%02X%02X%02X%02X%02X%02X",
             b[0], b[1], b[2], b[3], b[4], b[5], b[6], b[7], b[8], b[9], b[10], b[11], b[12], b[13], b[14], b[15]);
}

/* ---- lookups ---- */

channel_t *channel_find(double f)
{
    for (int i = 0; i < S.nch; i++) if (S.ch[i].freq == f) return &S.ch[i];
    return NULL;
}

static channel_t *channel_add(double f, const char *band, int mode, double now)
{
    if (S.nch == S.capch) {
        S.capch = S.capch ? S.capch * 2 : 64;
        S.ch = realloc(S.ch, (size_t)S.capch * sizeof *S.ch);
        if (!S.ch) abort();
    }
    channel_t *c = &S.ch[S.nch++];
    memset(c, 0, sizeof *c);
    c->freq = f;
    snprintf(c->band, sizeof c->band, "%s", band);
    c->mode = mode;
    c->first = c->last = now;
    return c;
}

static void channel_remove(int i)
{
    free(S.ch[i].tx);
    S.ch[i] = S.ch[--S.nch];
}

static void txn_append(channel_t *c, double start, double end)
{
    if (c->ntx == c->captx) {
        c->captx = c->captx ? c->captx * 2 : 16;
        c->tx = realloc(c->tx, (size_t)c->captx * sizeof *c->tx);
        if (!c->tx) abort();
    }
    c->tx[c->ntx++] = (txn_t){ start, end };
}

static bandact_t *bandact(const char *id)
{
    for (int i = 0; i < S.nbands; i++) if (!strcmp(S.bands[i].band, id)) return &S.bands[i];
    if (S.nbands >= (int)(sizeof S.bands / sizeof S.bands[0])) return NULL;
    bandact_t *b = &S.bands[S.nbands++];
    memset(b, 0, sizeof *b);
    snprintf(b->band, sizeof b->band, "%s", id);
    return b;
}

double band_profile(const char *band, int h)
{
    for (int i = 0; i < S.nbands; i++)
        if (!strcmp(S.bands[i].band, band))
            return S.bands[i].observed[h] >= 30 ? fmin(S.bands[i].busy[h] / S.bands[i].observed[h], 1) : -1;
    return -1;
}

double channel_profile(const channel_t *c, int h)
{
    for (int i = 0; i < S.nbands; i++)
        if (!strcmp(S.bands[i].band, c->band))
            return S.bands[i].observed[h] >= 30 ? fmin(c->onair[h] / S.bands[i].observed[h], 1) : -1;
    return -1;
}

/* ---- transmitters (fingerprints) ---- */

static struct { double f; char id[40]; double last, started; } cur[2048];
static int ncur;

static int xm_find(const char *id)
{
    for (int i = 0; i < S.ntx; i++) if (!strcmp(S.tx[i].id, id)) return i;
    return -1;
}

static int xm_established(const xmtr_t *t) { return t->transmissions >= 3 && t->samples >= 4; }

static const char *xm_kind(const xmtr_t *t)
{
    if (t->samples < 6) return "unknown";
    double sd = sqrt(t->level_var);
    if (sd < 3) return "fixed";
    if (sd > 5.5) return "mobile";
    return "unknown";
}

static void xm_tag(int i, char out[4])
{
    if (i < 26) snprintf(out, 4, "%c", 'A' + i);
    else if (i < 52) snprintf(out, 4, "A%c", 'A' + (i - 26));
    else snprintf(out, 4, "?");
}

static void xm_prune(void)
{
    int drop = S.ntx - XM_MAX_TOTAL * 9 / 10;
    while (drop-- > 0) {
        int oldest = -1;
        for (int i = 0; i < S.ntx; i++)
            if (!xm_established(&S.tx[i]) && !S.tx[i].name[0] && (oldest < 0 || S.tx[i].last < S.tx[oldest].last)) oldest = i;
        if (oldest < 0) break;
        S.tx[oldest] = S.tx[--S.ntx];
    }
}

static void xm_observe(const heard_t *h, double date, double dt)
{
    double f = h->freq, level = h->ch_snr;
    int cand[64], nc = 0;
    for (int i = 0; i < S.ntx && nc < 64; i++) if (S.tx[i].channel == f) cand[nc++] = i;

#define DIST(t) ((((t)->samples >= 10 && sqrt((t)->level_var) < 3 && \
                   fabs(level - (t)->level) > fmax(12, 5 * sqrt((t)->level_var)))) ? INFINITY : \
                 fabs(h->offset - (t)->offset) / fmax(XM_OFFSET_SPREAD, sqrt((t)->offset_var) * 1.5) + \
                 fabs(level - (t)->level) / 100)

    int chosen = -1, fresh = 1, ci = -1;
    for (int i = 0; i < ncur; i++) if (cur[i].f == f) { ci = i; break; }
    if (ci >= 0 && date - cur[ci].last <= fmax(JOIN_GAP, 2.5 * dt)) {
        int k = xm_find(cur[ci].id);
        if (k >= 0 && DIST(&S.tx[k]) < 3) { chosen = k; fresh = 0; }
    }
    if (chosen < 0 && nc) {
        int best = cand[0];
        double bd = DIST(&S.tx[best]);
        for (int j = 1; j < nc; j++) {
            double d = DIST(&S.tx[cand[j]]);
            if (d < bd) { bd = d; best = cand[j]; }
        }
        if (bd < 2 || nc >= XM_MAX_PER_CH) chosen = best;
    }
#undef DIST

    char day[11];
    day_key(date, day);
    int hour = week_hour(date);
    if (chosen >= 0) {
        xmtr_t *t = &S.tx[chosen];
        double w = 1.0 / (t->samples + 1 < 40 ? t->samples + 1 : 40);
        double dOff = h->offset - t->offset, dLev = level - t->level;
        t->offset += w * dOff;
        t->offset_var = (1 - w) * (t->offset_var + w * dOff * dOff);
        t->level += w * dLev;
        t->level_var = (1 - w) * (t->level_var + w * dLev * dLev);
        t->bandwidth += w * (h->bw - t->bandwidth);
        t->samples++;
        t->mode = h->mode;
        t->onair[hour] += dt;
        int was = xm_established(t);
        if (fresh) t->transmissions++;
        if (!was && t->transmissions >= 3 && t->samples >= 4 && S.set.alert_new_xmtr) {
            const band_t *bd = band_by_id(t->band);
            char ti[96], body[200];
            snprintf(ti, sizeof ti, "New regular on %.4f MHz", t->channel / 1e6);
            snprintf(body, sizeof body, "Transmitter %s on %s has now been heard 3 times (%s).", t->tag, bd ? bd->name : t->band,
                     sqrt(t->level_var) < 3 ? "steady strength, likely a fixed station" : "strength varies");
            notify_send(ti, body);
        }
        t->last = date;
        if (!t->ndays || strcmp(t->days[t->ndays - 1], day)) {
            if (t->ndays == 120) { memmove(t->days[0], t->days[1], sizeof t->days[0] * 119); t->ndays--; }
            snprintf(t->days[t->ndays++], 11, "%s", day);
        }
    } else {
        if (S.ntx == S.captx) {
            S.captx = S.captx ? S.captx * 2 : 128;
            S.tx = realloc(S.tx, (size_t)S.captx * sizeof *S.tx);
            if (!S.tx) abort();
        }
        xmtr_t *t = &S.tx[S.ntx];
        memset(t, 0, sizeof *t);
        uuid_new(t->id);
        t->channel = f;
        snprintf(t->band, sizeof t->band, "%s", h->band);
        t->mode = h->mode;
        for (int i = 0; i < 52; i++) {
            char tag[4]; xm_tag(i, tag);
            int used = 0;
            for (int j = 0; j < nc; j++) if (!strcmp(S.tx[cand[j]].tag, tag)) { used = 1; break; }
            if (!used) { memcpy(t->tag, tag, 4); break; }
        }
        if (!t->tag[0]) snprintf(t->tag, 4, "?");
        t->offset = h->offset; t->level = level; t->bandwidth = h->bw;
        t->samples = 1;
        t->onair[hour] = dt;
        t->transmissions = 1;
        t->first = t->last = date;
        snprintf(t->days[0], 11, "%s", day); t->ndays = 1;
        chosen = S.ntx++;
        fresh = 1;
    }

    if (ci < 0 && ncur < (int)(sizeof cur / sizeof cur[0])) { ci = ncur++; cur[ci].f = f; cur[ci].id[0] = 0; }
    if (ci >= 0) {
        if (fresh || strcmp(cur[ci].id, S.tx[chosen].id)) {
            snprintf(cur[ci].id, sizeof cur[ci].id, "%s", S.tx[chosen].id);
            cur[ci].last = cur[ci].started = date;
        } else {
            cur[ci].last = date;
            double len = date - cur[ci].started;
            if (len > S.tx[chosen].longest) S.tx[chosen].longest = len;
        }
    }
    if (S.ntx > XM_MAX_TOTAL) xm_prune();
}

/* ---- recording ---- */

static void prune(double now)
{
    double cutoff = now - KEEP_TX;
    for (int i = 0; i < S.nch; i++) {
        channel_t *c = &S.ch[i];
        int k = 0;
        while (k < c->ntx && c->tx[k].end < cutoff) k++;
        if (k) { memmove(c->tx, c->tx + k, (size_t)(c->ntx - k) * sizeof *c->tx); c->ntx -= k; }
    }
    while (S.nch > MAX_CHANNELS) {
        int worst = -1; double wv = INFINITY;
        for (int i = 0; i < S.nch; i++) {
            if (S.ch[i].alert) continue;
            double v = 0;
            for (int h = 0; h < WEEK_HOURS; h++) v += S.ch[i].onair[h];
            if (v < wv) { wv = v; worst = i; }
        }
        if (worst < 0) break;
        channel_remove(worst);
    }
}

void logbook_record_sweep(double now, double duration, const char (*bands)[12], int nbands,
                          const heard_t *heard, int nheard, const double *noise, int nnoise,
                          const double (*stations)[2], int nstations)
{
    double dt = fmin(fmax(duration, 0), 30);
    if (dt <= 0) return;
    int h = week_hour(now);
    S.last_scan = now;
    S.sweeps_total++;
    S.scanned_total += dt;

    for (int i = 0; i < nstations; i++) {
        double f = stations[i][0]; float snr = (float)stations[i][1];
        fmstation_t *x = NULL;
        for (int k = 0; k < S.nst; k++) if (S.st[k].freq == f) { x = &S.st[k]; break; }
        if (!x) {
            if (S.nst >= (int)(sizeof S.st / sizeof S.st[0])) continue;
            x = &S.st[S.nst++];
            memset(x, 0, sizeof *x);
            x->freq = f; x->snr = snr; x->pty = -1;
        }
        x->snr = fmaxf(x->snr * 0.9f + snr * 0.1f, fminf(x->snr, snr));
        x->last = now;
    }

    for (int i = 0; i < nnoise; i++)
        for (int k = 0; k < S.nch; k++)
            if (S.ch[k].freq == noise[i] && !S.ch[k].alert) {
                channel_remove(k);
                for (int x = S.ntx - 1; x >= 0; x--)
                    if (S.tx[x].channel == noise[i] && !S.tx[x].name[0]) S.tx[x] = S.tx[--S.ntx];
                break;
            }

    char busy[16][12]; int nbusy = 0;
    for (int i = 0; i < nheard; i++) {
        const heard_t *x = &heard[i];
        int dup = 0;
        for (int k = 0; k < nbusy; k++) if (!strcmp(busy[k], x->band)) dup = 1;
        if (!dup && nbusy < 16) snprintf(busy[nbusy++], 12, "%s", x->band);
        channel_t *c = channel_find(x->freq);
        if (!c) c = channel_add(x->freq, x->band, x->mode, now);
        c->mode = x->mode;
        c->onair[h] += dt;
        if (c->ntx && now - c->tx[c->ntx - 1].end <= fmax(JOIN_GAP, 2.5 * dt)) {
            c->tx[c->ntx - 1].end = now;
        } else {
            txn_append(c, now, now);
            c->count++;
            /* one alert per quiet spell: not again until the channel has been quiet for 10 minutes */
            int fresh = c->ntx < 2 || now - c->tx[c->ntx - 2].end > 600;
            if (c->alert && S.set.alert_starred && fresh) {
                const band_t *bd = band_by_id(c->band);
                char t[96], body[200];
                snprintf(t, sizeof t, "%.4f MHz is on air", c->freq / 1e6);
                char gap[48] = "";
                if (c->ntx >= 2) {
                    double q = now - c->tx[c->ntx - 2].end;
                    if (q < 7200) snprintf(gap, sizeof gap, " The first in %.0f minutes.", q / 60);
                    else snprintf(gap, sizeof gap, " The first in %.0f hours.", q / 3600);
                }
                snprintf(body, sizeof body, "%s, %s. Call %d on this channel.%s", bd ? bd->name : c->band, mode_friendly(c->mode), c->count, gap);
                notify_send(t, body);
            }
        }
        c->last = now;
        xm_observe(x, now, dt);
    }

    for (int i = 0; i <= nbands; i++) {
        const char *p = i < nbands ? bands[i] : "*";
        bandact_t *b = bandact(p);
        if (!b) continue;
        b->observed[h] += dt;
        int isbusy = 0;
        for (int k = 0; k < nbusy; k++) if (!strcmp(busy[k], p)) isbusy = 1;
        if (isbusy || (!strcmp(p, "*") && nbusy)) b->busy[h] += dt;
    }
    S.dirty = 1;
}

void logbook_extend(double f, double start, double end)
{
    channel_t *c = channel_find(f);
    if (!c || end <= start) return;
    if (c->ntx && c->tx[c->ntx - 1].end >= start - JOIN_GAP) {
        double from = fmax(c->tx[c->ntx - 1].end, start);
        if (end > c->tx[c->ntx - 1].end) c->tx[c->ntx - 1].end = end;
        if (end > from) c->onair[week_hour(start)] += end - from;
    }
    if (end > c->last) c->last = end;
    S.dirty = 1;
}

void logbook_station_name(double f, const char *name, const char *text, int pty, int pi)
{
    fmstation_t *x = NULL;
    double best = 60000;
    for (int k = 0; k < S.nst; k++)
        if (fabs(S.st[k].freq - f) < best) { best = fabs(S.st[k].freq - f); x = &S.st[k]; }
    if (!x) return;
    if (name && *name) { snprintf(x->name, sizeof x->name, "%s", name); x->named_at = now_s(); }
    if (text && *text) snprintf(x->text, sizeof x->text, "%s", text);
    if (pty >= 0) x->pty = pty;
    if (pi >= 0) x->pi = pi;
    S.dirty = 1;
}

void logbook_plane(const aircraft_t *a, int new_session)
{
    plane_log_t *p = NULL;
    for (int i = 0; i < S.nplanes; i++) if (S.planes[i].icao == a->icao) { p = &S.planes[i]; break; }
    if (!p) {
        if (S.nplanes == S.capplanes) {
            S.capplanes = S.capplanes ? S.capplanes * 2 : 64;
            S.planes = realloc(S.planes, (size_t)S.capplanes * sizeof *S.planes);
            if (!S.planes) abort();
        }
        if (S.nplanes >= MAX_PLANES) {      /* forget the one heard longest ago */
            int old = 0;
            for (int i = 1; i < S.nplanes; i++) if (S.planes[i].last < S.planes[old].last) old = i;
            S.planes[old] = S.planes[--S.nplanes];
        }
        p = &S.planes[S.nplanes++];
        memset(p, 0, sizeof *p);
        p->icao = a->icao;
        p->first = a->first;
        if (new_session && S.set.alert_aircraft) {
            static double last_alert;
            if (a->last - last_alert > 300) {
                last_alert = a->last;
                char body[120];
                snprintf(body, sizeof body, "Aircraft %06X is in range of your receiver for the first time.", a->icao);
                notify_send("New aircraft", body);
            }
        }
    }
    if (a->callsign[0]) snprintf(p->callsign, sizeof p->callsign, "%s", a->callsign);
    p->last = a->last;
    p->messages++;
    if (new_session) p->sightings++;
    if (a->has_alt && a->altitude > p->max_alt) p->max_alt = a->altitude;
    if (a->has_pos) p->had_pos = 1;
    S.dirty = 1;
}

void logbook_clear(void)
{
    for (int i = 0; i < S.nch; i++) free(S.ch[i].tx);
    S.nch = 0; S.nbands = 0; S.nst = 0; S.ntx = 0; S.nplanes = 0; ncur = 0;
    S.sweeps_total = 0; S.scanned_total = 0;
    S.dirty = 1;
    logbook_save(1);
}

/* ---- saving (Mac app format) ---- */

static void put_hours(sbuf *b, const double *v)
{
    sb_puts(b, "[");
    for (int h = 0; h < WEEK_HOURS; h++) { if (h) sb_puts(b, ","); sb_jnum(b, round(v[h] * 1000) / 1000); }
    sb_puts(b, "]");
}

void export_activity(sbuf *b)
{
    sb_puts(b, "{\"version\":1,\"app\":\"" APP_NAME " " STATION_VERSION "\",\"channels\":[");
    for (int i = 0; i < S.nch; i++) {
        channel_t *c = &S.ch[i];
        sb_puts(b, "{\"frequency\":"); sb_jnum(b, c->freq);
        sb_puts(b, ",\"presetID\":"); sb_jstr(b, c->band);
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_name(c->mode));
        sb_puts(b, ",\"onAir\":"); put_hours(b, c->onair);
        sb_puts(b, ",\"transmissions\":[");
        for (int k = 0; k < c->ntx; k++) {
            sb_puts(b, "{\"start\":"); sb_time(b, c->tx[k].start);
            sb_puts(b, ",\"end\":"); sb_time(b, c->tx[k].end);
            sb_puts(b, "},");
        }
        sb_trim_comma(b);
        sb_printf(b, "],\"count\":%d,\"firstHeard\":", c->count); sb_time(b, c->first);
        sb_puts(b, ",\"lastHeard\":"); sb_time(b, c->last);
        sb_printf(b, ",\"alert\":%s},", c->alert ? "true" : "false");
    }
    sb_trim_comma(b);
    sb_puts(b, "],\"bands\":[");
    for (int i = 0; i < S.nbands; i++) {
        sb_puts(b, "{\"presetID\":"); sb_jstr(b, S.bands[i].band);
        sb_puts(b, ",\"observed\":"); put_hours(b, S.bands[i].observed);
        sb_puts(b, ",\"busy\":"); put_hours(b, S.bands[i].busy);
        sb_puts(b, "},");
    }
    sb_trim_comma(b);
    sb_puts(b, "],\"stations\":[");
    for (int i = 0; i < S.nst; i++) {
        fmstation_t *x = &S.st[i];
        sb_puts(b, "{\"frequency\":"); sb_jnum(b, x->freq);
        sb_puts(b, ",\"snrDB\":"); sb_jnum(b, round(x->snr * 10) / 10);
        sb_puts(b, ",\"lastHeard\":"); sb_time(b, x->last);
        if (x->name[0]) { sb_puts(b, ",\"name\":"); sb_jstr(b, x->name); }
        if (x->text[0]) { sb_puts(b, ",\"radioText\":"); sb_jstr(b, x->text); }
        if (x->pty >= 0) sb_printf(b, ",\"pty\":%d", x->pty);
        if (x->pi) sb_printf(b, ",\"pi\":%d", x->pi);
        if (x->named_at > 0) { sb_puts(b, ",\"namedAt\":"); sb_time(b, x->named_at); }
        if (x->tried_at > 0) { sb_puts(b, ",\"triedAt\":"); sb_time(b, x->tried_at); sb_printf(b, ",\"tries\":%d", x->tries); }
        sb_puts(b, "},");
    }
    sb_trim_comma(b);
    sb_puts(b, "]");
    if (S.last_scan > 0) { sb_puts(b, ",\"lastScan\":"); sb_time(b, S.last_scan); }
    sb_puts(b, ",\"transmitters\":{\"all\":[");
    for (int i = 0; i < S.ntx; i++) {
        xmtr_t *t = &S.tx[i];
        sb_puts(b, "{\"id\":"); sb_jstr(b, t->id);
        sb_puts(b, ",\"channel\":"); sb_jnum(b, t->channel);
        sb_puts(b, ",\"presetID\":"); sb_jstr(b, t->band);
        sb_puts(b, ",\"mode\":"); sb_jstr(b, mode_name(t->mode));
        sb_puts(b, ",\"tag\":"); sb_jstr(b, t->tag);
        if (t->name[0]) { sb_puts(b, ",\"name\":"); sb_jstr(b, t->name); }
        sb_puts(b, ",\"offsetHz\":"); sb_jnum(b, round(t->offset * 100) / 100);
        sb_puts(b, ",\"offsetVar\":"); sb_jnum(b, round(t->offset_var * 100) / 100);
        sb_puts(b, ",\"levelDB\":"); sb_jnum(b, round(t->level * 100) / 100);
        sb_puts(b, ",\"levelVar\":"); sb_jnum(b, round(t->level_var * 100) / 100);
        sb_puts(b, ",\"bandwidth\":"); sb_jnum(b, round(t->bandwidth));
        sb_printf(b, ",\"samples\":%d,\"onAir\":", t->samples); put_hours(b, t->onair);
        sb_printf(b, ",\"transmissions\":%d,\"longest\":", t->transmissions); sb_jnum(b, round(t->longest * 10) / 10);
        sb_puts(b, ",\"firstHeard\":"); sb_time(b, t->first);
        sb_puts(b, ",\"lastHeard\":"); sb_time(b, t->last);
        sb_puts(b, ",\"days\":[");
        for (int d = 0; d < t->ndays; d++) { if (d) sb_puts(b, ","); sb_jstr(b, t->days[d]); }
        sb_puts(b, "]},");
    }
    sb_trim_comma(b);
    sb_puts(b, "]}}\n");
}

static void path_in(char *out, size_t n, const char *name) { snprintf(out, n, "%s/%s", S.dir, name); }

void settings_save(void)
{
    sbuf b; sb_init(&b);
    settings_t *s = &S.set;
    sb_puts(&b, "{\n  \"scan\": [");
    for (int i = 0; i < s->nscan; i++) { if (i) sb_puts(&b, ", "); sb_jstr(&b, s->scan[i]); }
    sb_printf(&b, "],\n  \"gain\": %d,\n  \"threshold\": ", s->gain); sb_jnum(&b, s->threshold);
    sb_printf(&b, ",\n  \"aircraftMinutes\": %d,\n  \"fmNames\": %s,\n  \"ppm\": ", s->aircraft_minutes, s->fm_names ? "true" : "false");
    sb_jnum(&b, s->ppm);
    sb_puts(&b, ",\n  \"grid\": "); sb_jstr(&b, s->grid);
    sb_printf(&b, ",\n  \"gridPrecise\": %s", s->grid_precise ? "true" : "false");
    sb_puts(&b, ",\n  \"antenna\": "); sb_jstr(&b, s->antenna);
    sb_puts(&b, ",\n  \"place\": "); sb_jstr(&b, s->place);
    sb_puts(&b, ",\n  \"contributor\": "); sb_jstr(&b, s->contributor);
    sb_puts(&b, ",\n  \"receiver\": "); sb_jstr(&b, s->receiver);
    sb_printf(&b, ",\n  \"light\": %s,\n  \"record\": %d,\n  \"clipsMB\": %d,\n  \"transcribe\": %s",
              s->light ? "true" : "false", s->record, s->clips_mb, s->transcribe ? "true" : "false");
    sb_puts(&b, ",\n  \"whisper\": "); sb_jstr(&b, s->whisper);
    sb_puts(&b, ",\n  \"whisperModel\": "); sb_jstr(&b, s->whisper_model);
    sb_puts(&b, ",\n  \"telegramToken\": "); sb_jstr(&b, s->tg_token);
    sb_puts(&b, ",\n  \"telegramChat\": "); sb_jstr(&b, s->tg_chat);
    sb_puts(&b, ",\n  \"ntfyUrl\": "); sb_jstr(&b, s->ntfy_url);
    sb_printf(&b, ",\n  \"alertStarred\": %s,\n  \"alertNewTransmitter\": %s,\n  \"alertAircraft\": %s",
              s->alert_starred ? "true" : "false", s->alert_new_xmtr ? "true" : "false", s->alert_aircraft ? "true" : "false");
    sb_printf(&b, ",\n  \"share\": %s,\n  \"shareUrl\": ", s->share ? "true" : "false"); sb_jstr(&b, s->share_url);
    sb_puts(&b, ",\n  \"shareLast\": "); sb_jnum(&b, s->share_last);
    sb_puts(&b, ",\n  \"shareNext\": "); sb_jnum(&b, s->share_next);
    sb_printf(&b, ",\n  \"shareFails\": %d", s->share_fails);
    sb_puts(&b, ",\n  \"shareSnapshot\": "); sb_jnum(&b, s->share_snap);
    sb_puts(&b, ",\n  \"clockUnsynced\": "); sb_jnum(&b, s->clock_unsynced);
    sb_puts(&b, ",\n  \"shareStatus\": "); sb_jstr(&b, s->share_status);
    sb_printf(&b, ",\n  \"setupDone\": %s", s->setup_done ? "true" : "false");
    sb_puts(&b, "\n}\n");
    char p[1100]; path_in(p, sizeof p, "settings.json");
    write_file_atomic(p, b.s, b.len);
    sb_free(&b);
}

static void save_extra(void)
{
    sbuf b; sb_init(&b);
    sb_printf(&b, "{\"sweepsTotal\":%llu,\"scannedSeconds\":", (unsigned long long)S.sweeps_total);
    sb_jnum(&b, round(S.scanned_total));
    sb_puts(&b, ",\"aircraft\":[");
    for (int i = 0; i < S.nplanes; i++) {
        plane_log_t *p = &S.planes[i];
        sb_printf(&b, "{\"icao\":\"%06X\",\"callsign\":", p->icao); sb_jstr(&b, p->callsign);
        sb_puts(&b, ",\"first\":"); sb_time(&b, p->first);
        sb_puts(&b, ",\"last\":"); sb_time(&b, p->last);
        sb_printf(&b, ",\"sightings\":%d,\"messages\":%d,\"maxAltitude\":%d,\"position\":%s},",
                  p->sightings, p->messages, p->max_alt, p->had_pos ? "true" : "false");
    }
    sb_trim_comma(&b);
    sb_puts(&b, "]}\n");
    char p[1100]; path_in(p, sizeof p, "station.json");
    write_file_atomic(p, b.s, b.len);
    sb_free(&b);
}

void logbook_save(int force)
{
    double now = now_s();
    /* every minute; every 5 in light scanning (a Raspberry Pi's SD card): a power cut
       loses at most that much, and every file is replaced whole, never half-written */
    if (!force && (!S.dirty || now - last_save < (S.set.light ? 300 : 60))) return;
    prune(now);
    sbuf b; sb_init(&b);
    export_activity(&b);
    char p[1100]; path_in(p, sizeof p, "activity.json");
    if (write_file_atomic(p, b.s, b.len) != 0) logmsg("could not write %s", p);
    sb_free(&b);
    save_extra();
    S.dirty = 0;
    last_save = now;
}

/* ---- loading ---- */

static void load_hours(const jval *o, const char *key, double *out)
{
    memset(out, 0, sizeof(double) * WEEK_HOURS);
    json_nums(o, key, out, WEEK_HOURS);
}

static void load_settings(void)
{
    settings_t *s = &S.set;
    memset(s, 0, sizeof *s);
    const char *def[] = { "fm", "air", "marine", "pmr", "vhfbiz", "ham2m" };   /* the Mac app's defaults */
    for (int i = 0; i < 6; i++) snprintf(s->scan[s->nscan++], 12, "%s", def[i]);
    s->gain = 60;
    s->threshold = 12;
    s->aircraft_minutes = 1;
    s->fm_names = 1;
    snprintf(s->receiver, sizeof s->receiver, "auto");
#if defined(__aarch64__) || defined(__arm__)
    s->light = 1;                   /* Raspberry Pi and similar */
#endif
    s->record = 1;
    s->clips_mb = 500;
    s->transcribe = 1;
    s->alert_starred = 1;
    snprintf(s->share_url, sizeof s->share_url, "https://erikthiart.com/waveglass/atlas/contribute.php");
    s->share = 1;                   /* on by default, shown in the first-run setup with an off switch;
                                       nothing goes out until a grid square is set */
    s->share_snap = now_s() - 6 * 86400;  /* the first summary after a day of listening, then weekly */

    char p[1100]; path_in(p, sizeof p, "settings.json");
    char *txt = read_file(p, NULL);
    jval *j = json_parse(txt);
    if (j) {
        jval *a = json_get(j, "scan");
        if (a && a->type == J_ARR) {
            s->nscan = 0;
            for (jval *e = a->child; e && s->nscan < 16; e = e->next)
                if (e->type == J_STR && band_by_id(e->str)) snprintf(s->scan[s->nscan++], 12, "%s", e->str);
        }
        s->gain = (int)json_num(j, "gain", s->gain);
        s->threshold = (float)json_num(j, "threshold", s->threshold);
        s->aircraft_minutes = (int)json_num(j, "aircraftMinutes", s->aircraft_minutes);
        s->fm_names = (int)json_num(j, "fmNames", s->fm_names);
        s->ppm = json_num(j, "ppm", 0);
        const char *v;
        if ((v = json_str(j, "grid"))) snprintf(s->grid, sizeof s->grid, "%s", v);
        s->grid_precise = (int)json_num(j, "gridPrecise", 0);
        if ((v = json_str(j, "antenna"))) snprintf(s->antenna, sizeof s->antenna, "%s", v);
        if ((v = json_str(j, "place"))) snprintf(s->place, sizeof s->place, "%s", v);
        if ((v = json_str(j, "contributor"))) snprintf(s->contributor, sizeof s->contributor, "%s", v);
        if ((v = json_str(j, "receiver"))) snprintf(s->receiver, sizeof s->receiver, "%s", v);
        s->light = (int)json_num(j, "light", s->light);
        s->record = (int)json_num(j, "record", s->record);
        s->clips_mb = (int)json_num(j, "clipsMB", s->clips_mb);
        s->transcribe = (int)json_num(j, "transcribe", s->transcribe);
        if ((v = json_str(j, "whisper"))) snprintf(s->whisper, sizeof s->whisper, "%s", v);
        if ((v = json_str(j, "whisperModel"))) snprintf(s->whisper_model, sizeof s->whisper_model, "%s", v);
        if ((v = json_str(j, "telegramToken"))) snprintf(s->tg_token, sizeof s->tg_token, "%s", v);
        if ((v = json_str(j, "telegramChat"))) snprintf(s->tg_chat, sizeof s->tg_chat, "%s", v);
        if ((v = json_str(j, "ntfyUrl"))) snprintf(s->ntfy_url, sizeof s->ntfy_url, "%s", v);
        s->alert_starred = (int)json_num(j, "alertStarred", s->alert_starred);
        s->alert_new_xmtr = (int)json_num(j, "alertNewTransmitter", s->alert_new_xmtr);
        s->alert_aircraft = (int)json_num(j, "alertAircraft", s->alert_aircraft);
        s->share = (int)json_num(j, "share", s->share);
        if ((v = json_str(j, "shareUrl"))) snprintf(s->share_url, sizeof s->share_url, "%s", v);
        s->share_last = json_num(j, "shareLast", 0);
        s->share_next = json_num(j, "shareNext", 0);
        s->share_fails = (int)json_num(j, "shareFails", 0);
        /* before the outbox, the last upload was also the last summary */
        s->share_snap = json_num(j, "shareSnapshot", s->share_last ? s->share_last : s->share_snap);
        s->clock_unsynced = json_num(j, "clockUnsynced", 0);
        if ((v = json_str(j, "shareStatus"))) snprintf(s->share_status, sizeof s->share_status, "%s", v);
        /* an existing station has been set up already, whatever the file says */
        s->setup_done = (int)json_num(j, "setupDone", 1);
    }
    json_free(j);
    free(txt);
    if (!s->contributor[0]) {
        uuid_new(s->contributor);
        for (char *c = s->contributor; *c; c++) if (*c >= 'A' && *c <= 'F') *c = (char)(*c - 'A' + 'a');
    }
    settings_save();
}

void logbook_load(void)
{
    load_settings();
    char p[1100]; path_in(p, sizeof p, "activity.json");
    char *txt = read_file(p, NULL);
    jval *j = json_parse(txt);
    free(txt);
    if (j) {
        for (jval *e = json_get(j, "channels") ? json_get(j, "channels")->child : NULL; e; e = e->next) {
            const char *band = json_str(e, "presetID");
            channel_t *c = channel_add(json_num(e, "frequency", 0), band ? band : "", mode_from_name(json_str(e, "mode")),
                                       json_time(e, "firstHeard"));
            load_hours(e, "onAir", c->onair);
            jval *tx = json_get(e, "transmissions");
            for (jval *t = tx ? tx->child : NULL; t; t = t->next) txn_append(c, json_time(t, "start"), json_time(t, "end"));
            c->count = (int)json_num(e, "count", c->ntx);
            c->last = json_time(e, "lastHeard");
            c->alert = (int)json_num(e, "alert", 0);
        }
        for (jval *e = json_get(j, "bands") ? json_get(j, "bands")->child : NULL; e; e = e->next) {
            const char *id = json_str(e, "presetID");
            bandact_t *b = id ? bandact(id) : NULL;
            if (!b) continue;
            load_hours(e, "observed", b->observed);
            load_hours(e, "busy", b->busy);
        }
        for (jval *e = json_get(j, "stations") ? json_get(j, "stations")->child : NULL; e; e = e->next) {
            if (S.nst >= (int)(sizeof S.st / sizeof S.st[0])) break;
            fmstation_t *x = &S.st[S.nst++];
            memset(x, 0, sizeof *x);
            x->freq = json_num(e, "frequency", 0);
            x->snr = (float)json_num(e, "snrDB", 0);
            x->last = json_time(e, "lastHeard");
            const char *v;
            if ((v = json_str(e, "name"))) snprintf(x->name, sizeof x->name, "%s", v);
            if ((v = json_str(e, "radioText"))) snprintf(x->text, sizeof x->text, "%s", v);
            x->pty = (int)json_num(e, "pty", -1);
            x->pi = (int)json_num(e, "pi", 0);
            x->named_at = json_time(e, "namedAt");
            x->tried_at = json_time(e, "triedAt");
            x->tries = (int)json_num(e, "tries", 0);
        }
        S.last_scan = json_time(j, "lastScan");
        jval *all = json_get(json_get(j, "transmitters"), "all");
        for (jval *e = all ? all->child : NULL; e; e = e->next) {
            if (S.ntx == S.captx) {
                S.captx = S.captx ? S.captx * 2 : 128;
                S.tx = realloc(S.tx, (size_t)S.captx * sizeof *S.tx);
                if (!S.tx) abort();
            }
            xmtr_t *t = &S.tx[S.ntx++];
            memset(t, 0, sizeof *t);
            const char *v;
            if ((v = json_str(e, "id"))) snprintf(t->id, sizeof t->id, "%s", v); else uuid_new(t->id);
            t->channel = json_num(e, "channel", 0);
            if ((v = json_str(e, "presetID"))) snprintf(t->band, sizeof t->band, "%s", v);
            t->mode = mode_from_name(json_str(e, "mode"));
            if ((v = json_str(e, "tag"))) snprintf(t->tag, sizeof t->tag, "%s", v);
            if ((v = json_str(e, "name"))) snprintf(t->name, sizeof t->name, "%s", v);
            t->offset = json_num(e, "offsetHz", 0);
            t->offset_var = json_num(e, "offsetVar", 0);
            t->level = json_num(e, "levelDB", 0);
            t->level_var = json_num(e, "levelVar", 0);
            t->bandwidth = json_num(e, "bandwidth", 0);
            t->samples = (int)json_num(e, "samples", 0);
            load_hours(e, "onAir", t->onair);
            t->transmissions = (int)json_num(e, "transmissions", 0);
            t->longest = json_num(e, "longest", 0);
            t->first = json_time(e, "firstHeard");
            t->last = json_time(e, "lastHeard");
            jval *d = json_get(e, "days");
            for (jval *x = d ? d->child : NULL; x && t->ndays < 120; x = x->next)
                if (x->type == J_STR) snprintf(t->days[t->ndays++], 11, "%s", x->str);
        }
        json_free(j);
        logmsg("history loaded: %d channels, %d transmitters, %d FM stations", S.nch, S.ntx, S.nst);
    }

    path_in(p, sizeof p, "station.json");
    txt = read_file(p, NULL);
    j = json_parse(txt);
    free(txt);
    if (j) {
        S.sweeps_total = (uint64_t)json_num(j, "sweepsTotal", 0);
        S.scanned_total = json_num(j, "scannedSeconds", 0);
        jval *a = json_get(j, "aircraft");
        for (jval *e = a ? a->child : NULL; e; e = e->next) {
            aircraft_t tmp; memset(&tmp, 0, sizeof tmp);
            const char *hex = json_str(e, "icao");
            if (!hex) continue;
            tmp.icao = (uint32_t)strtoul(hex, NULL, 16);
            const char *cs = json_str(e, "callsign");
            if (cs) snprintf(tmp.callsign, sizeof tmp.callsign, "%s", cs);
            tmp.first = json_time(e, "first");
            tmp.last = json_time(e, "last");
            logbook_plane(&tmp, 0);
            plane_log_t *p2 = &S.planes[S.nplanes - 1];
            p2->sightings = (int)json_num(e, "sightings", 1);
            p2->messages = (int)json_num(e, "messages", 0);
            p2->max_alt = (int)json_num(e, "maxAltitude", 0);
            p2->had_pos = (int)json_num(e, "position", 0);
        }
        json_free(j);
    }
    S.dirty = 0;
    last_save = now_s();
}

/* ---- Waveglass Atlas summary and dataset ---- */

static int tz_shift_hours(double now)
{
    time_t s = (time_t)now;
    struct tm tm;
    localtime_r(&s, &tm);
    return (int)lround((double)tm.tm_gmtoff / 3600.0);
}

static void utc_hours(const double *local, int shift, int *out)
{
    memset(out, 0, sizeof(int) * WEEK_HOURS);
    for (int i = 0; i < WEEK_HOURS; i++) out[((i - shift) % WEEK_HOURS + WEEK_HOURS) % WEEK_HOURS] += (int)lround(local[i]);
}

static void put_ints(sbuf *b, const int *v)
{
    sb_puts(b, "[");
    for (int h = 0; h < WEEK_HOURS; h++) sb_printf(b, h ? ",%d" : "%d", v[h]);
    sb_puts(b, "]");
}

static int cmp_ch(const void *a, const void *b)
{
    double x = (*(channel_t *const *)a)->freq, y = (*(channel_t *const *)b)->freq;
    return x < y ? -1 : x > y;
}

static int cmp_xm_tag(const void *a, const void *b)
{
    return strcmp((*(xmtr_t *const *)a)->tag, (*(xmtr_t *const *)b)->tag);
}

static int cmp_band(const void *a, const void *b)
{
    return strcmp((*(bandact_t *const *)a)->band, (*(bandact_t *const *)b)->band);
}

/* Channels heard fewer times than this are left out (the Mac app's rule). */
#define MIN_TRANSMISSIONS 3

/* The grid square as shared with Atlas: 6 characters (a subsquare, about 5 km) unless the
   station chose 8 (under 1 km). The full square stays in the settings. */
void atlas_grid(char out[12])
{
    size_t keep = S.set.grid_precise ? 8 : 6;
    snprintf(out, 12, "%.*s", (int)keep, S.set.grid);
}

void export_summary(sbuf *b)
{
    double now = now_s();
    int shift = tz_shift_hours(now);
    int tmp[WEEK_HOURS];
    char day[11];

    sb_puts(b, "{\n  \"app\" : \"" APP_NAME " " STATION_VERSION "\",\n  \"bands\" : [");
    bandact_t *bl[24]; int nb = 0;
    for (int i = 0; i < S.nbands; i++) bl[nb++] = &S.bands[i];
    qsort(bl, (size_t)nb, sizeof bl[0], cmp_band);
    for (int i = 0; i < nb; i++) {
        sb_puts(b, i ? ",\n    {" : "\n    {");
        sb_puts(b, "\"busySeconds\":"); utc_hours(bl[i]->busy, shift, tmp); put_ints(b, tmp);
        sb_puts(b, ",\"id\":"); sb_jstr(b, bl[i]->band);
        sb_puts(b, ",\"observedSeconds\":"); utc_hours(bl[i]->observed, shift, tmp); put_ints(b, tmp);
        sb_puts(b, "}");
    }
    sb_puts(b, "\n  ],\n  \"channels\" : [");
    channel_t **cl = malloc(sizeof *cl * (size_t)(S.nch + 1));
    int nc = 0;
    double from = now;
    for (int i = 0; i < S.nch; i++) {
        if (S.ch[i].first > 0 && S.ch[i].first < from) from = S.ch[i].first;
        if (S.ch[i].count >= MIN_TRANSMISSIONS) cl[nc++] = &S.ch[i];
    }
    qsort(cl, (size_t)nc, sizeof cl[0], cmp_ch);
    xmtr_t **xl = malloc(sizeof *xl * (size_t)(S.ntx + 1));
    for (int i = 0; i < nc; i++) {
        channel_t *c = cl[i];
        sb_puts(b, i ? ",\n    {" : "\n    {");
        sb_puts(b, "\"band\":"); sb_jstr(b, c->band);
        sb_printf(b, ",\"frequencyHz\":%.0f,\"mode\":", round(c->freq)); sb_jstr(b, mode_name(c->mode));
        sb_puts(b, ",\"onAirSeconds\":"); utc_hours(c->onair, shift, tmp); put_ints(b, tmp);
        sb_printf(b, ",\"transmissions\":%d,\"transmitters\":[", c->count);
        int nx = 0;
        for (int k = 0; k < S.ntx; k++) if (S.tx[k].channel == c->freq && xm_established(&S.tx[k])) xl[nx++] = &S.tx[k];
        qsort(xl, (size_t)nx, sizeof xl[0], cmp_xm_tag);
        for (int k = 0; k < nx; k++) {
            xmtr_t *t = xl[k];
            double on = 0;
            for (int h = 0; h < WEEK_HOURS; h++) on += t->onair[h];
            sb_printf(b, "%s{\"daysHeard\":%d,\"kind\":\"%s\",\"levelDB\":%ld,\"offsetHz\":%ld,\"onAirSeconds\":%ld,\"transmissions\":%d}",
                      k ? "," : "", t->ndays, xm_kind(t), lround(t->level), lround(t->offset / 50) * 50, lround(on), t->transmissions);
        }
        sb_puts(b, "]}");
    }
    free(xl);
    day_utc(now, day);
    /* a station with no internet may have no correct time (a Raspberry Pi 4 has no clock
       battery): say so, so the map can leave its hours out */
    sb_printf(b, "\n  ],\n  \"clock\" : {\"synced\":%s,\"unsyncedHours\":%.0f},\n  \"contributor\" : ",
              clock_synced() ? "true" : "false", S.set.clock_unsynced / 3600); sb_jstr(b, S.set.contributor);
    char grid[12]; atlas_grid(grid);
    sb_printf(b, ",\n  \"generated\" : \"%s\",\n  \"grid\" : ", day); sb_jstr(b, grid);
    char dfrom[11]; day_utc(from, dfrom);
    double scanned = 0;
    for (int i = 0; i < S.nbands; i++)
        if (!strcmp(S.bands[i].band, "*")) for (int h = 0; h < WEEK_HOURS; h++) scanned += S.bands[i].observed[h];
    sb_printf(b, ",\n  \"period\" : {\"from\":\"%s\",\"scannedSeconds\":%ld,\"to\":\"%s\"}", dfrom, lround(scanned), day);
    sb_puts(b, ",\n  \"receiver\" : {");
    if (S.set.antenna[0]) { sb_puts(b, "\"antenna\":"); sb_jstr(b, S.set.antenna); sb_puts(b, ","); }
    sb_puts(b, "\"hardware\":"); sb_jstr(b, S.rx_hardware[0] ? S.rx_hardware : "MSi2500 + MSi001"); sb_puts(b, "},\n  \"schema\" : \"waveglass.spectrum-summary/1\",\n  \"stations\" : [");
    /* stations by frequency */
    int order[128], no = 0;
    for (int i = 0; i < S.nst; i++) order[no++] = i;
    for (int i = 1; i < no; i++)
        for (int k = i; k > 0 && S.st[order[k]].freq < S.st[order[k - 1]].freq; k--) { int t = order[k]; order[k] = order[k - 1]; order[k - 1] = t; }
    for (int i = 0; i < no; i++)
        sb_printf(b, "%s{\"frequencyHz\":%.0f,\"snrDB\":%ld}", i ? "," : "", round(S.st[order[i]].freq), lround(S.st[order[i]].snr));
    sb_puts(b, "]\n}\n");
    free(cl);
}

void export_csv(sbuf *b)
{
    double now = now_s();
    int shift = tz_shift_hours(now);
    int obs[WEEK_HOURS], on[WEEK_HOURS];
    char grid[12]; atlas_grid(grid);
    sb_puts(b, "contributor,grid,band,frequency_hz,mode,utc_hour_of_week,observed_s,on_air_s\n");
    channel_t **cl = malloc(sizeof *cl * (size_t)(S.nch + 1));
    int nc = 0;
    for (int i = 0; i < S.nch; i++) if (S.ch[i].count >= MIN_TRANSMISSIONS) cl[nc++] = &S.ch[i];
    qsort(cl, (size_t)nc, sizeof cl[0], cmp_ch);
    for (int i = 0; i < nc; i++) {
        channel_t *c = cl[i];
        bandact_t *ba = NULL;
        for (int k = 0; k < S.nbands; k++) if (!strcmp(S.bands[k].band, c->band)) ba = &S.bands[k];
        if (!ba) continue;
        utc_hours(ba->observed, shift, obs);
        utc_hours(c->onair, shift, on);
        for (int h = 0; h < WEEK_HOURS; h++)
            if (obs[h] > 0)
                sb_printf(b, "%s,%s,%s,%.0f,%s,%d,%d,%d\n", S.set.contributor, grid, c->band, round(c->freq),
                          mode_name(c->mode), h, obs[h], on[h]);
    }
    free(cl);
}

static void iso_local(double t, char out[32])
{
    time_t s = (time_t)t;
    struct tm tm;
    localtime_r(&s, &tm);
    strftime(out, 32, "%Y-%m-%d %H:%M:%S", &tm);
}

void export_transmissions_csv(sbuf *b)
{
    sb_puts(b, "start_local,end_local,duration_s,frequency_hz,band,mode\n");
    for (int i = 0; i < S.nch; i++) {
        channel_t *c = &S.ch[i];
        for (int k = 0; k < c->ntx; k++) {
            char a[32], e[32];
            iso_local(c->tx[k].start, a);
            iso_local(c->tx[k].end, e);
            sb_printf(b, "%s,%s,%.0f,%.0f,%s,%s\n", a, e, c->tx[k].end - c->tx[k].start, c->freq, c->band, mode_name(c->mode));
        }
    }
}

void export_aircraft_csv(sbuf *b)
{
    sb_puts(b, "icao,callsign,first_local,last_local,sightings,messages,max_altitude_ft,had_position\n");
    for (int i = 0; i < S.nplanes; i++) {
        plane_log_t *p = &S.planes[i];
        char a[32], e[32];
        iso_local(p->first, a);
        iso_local(p->last, e);
        sb_printf(b, "%06X,%s,%s,%s,%d,%d,%d,%d\n", p->icao, p->callsign, a, e, p->sightings, p->messages, p->max_alt, p->had_pos);
    }
}
