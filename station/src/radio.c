/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * The radio thread. It owns the receiver and shares its time between three jobs:
 *
 *   scanning      sweep the chosen bands over and over (most of the time)
 *   FM names      now and then, tune each broadcast station found and read its
 *                 RDS name and radio text
 *   aircraft      a minute or so in every ten on 1090 MHz, for ADS-B
 *
 * The scanner is a port of the Wavedesk Mac app's Scanner (Sources/Engine/Scanner.swift),
 * on the driver's DSP library (msi2500_dsp.h).
 */
#define _GNU_SOURCE
#include "station.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "msi2500.h"
#include "msi2500_dsp.h"

#define SCAN_RATE      7200000.0
#define FFT_SIZE       8192
#define AVERAGES       16
#define USABLE         0.78
#define ADSB_RATE      6000000.0
#define ADSB_FREQ      1090000000.0
#define FM_OFFSET      500000.0

static pthread_t  thread;
static volatile int running;
static msi_dev   *dev;

/* ---- sample ring (USB thread writes, radio thread reads) ---- */

#define RING_CAP (8u << 20)               /* int16 values: 4 M complex samples */
static int16_t       *ring;
static size_t         r_head, r_tail;     /* in int16 values, monotonically increasing */
static pthread_mutex_t r_lock = PTHREAD_MUTEX_INITIALIZER;

static void on_iq(const int16_t *iq, size_t n, void *ctx)
{
    (void)ctx;
    size_t v = 2 * n;
    pthread_mutex_lock(&r_lock);
    if (v > RING_CAP) { iq += v - RING_CAP; v = RING_CAP; }
    size_t pos = r_head % RING_CAP, first = v < RING_CAP - pos ? v : RING_CAP - pos;
    memcpy(ring + pos, iq, first * sizeof *iq);
    if (v > first) memcpy(ring, iq + first, (v - first) * sizeof *iq);
    r_head += v;
    if (r_head - r_tail > RING_CAP) r_tail = r_head - RING_CAP;   /* overrun: drop the oldest */
    pthread_mutex_unlock(&r_lock);
}

static void ring_discard(void)
{
    pthread_mutex_lock(&r_lock);
    r_tail = r_head;
    pthread_mutex_unlock(&r_lock);
}

/* Read exactly n complex samples as float, waiting up to timeout_s. Returns 1 if read. */
static int ring_read(float *out, size_t n, double timeout_s)
{
    double deadline = now_s() + timeout_s;
    size_t v = 2 * n;
    for (;;) {
        pthread_mutex_lock(&r_lock);
        if (r_head - r_tail >= v) {
            for (size_t i = 0; i < v; i++) out[i] = (float)ring[(r_tail + i) % RING_CAP] * (1.0f / 32768.0f);
            r_tail += v;
            pthread_mutex_unlock(&r_lock);
            return 1;
        }
        pthread_mutex_unlock(&r_lock);
        if (!running || now_s() > deadline) return 0;
        usleep(1000);
    }
}

static void set_status(activity_t a, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void set_status(activity_t a, const char *fmt, ...)
{
    va_list ap;
    pthread_mutex_lock(&S.lock);
    S.activity = a;
    va_start(ap, fmt);
    vsnprintf(S.detail, sizeof S.detail, fmt, ap);
    va_end(ap);
    pthread_mutex_unlock(&S.lock);
}

static int device_ok(void)
{
    msi_state_t st = msi_get_state(dev);
    return st == MSI_STATE_STREAMING || st == MSI_STATE_RECOVERING;
}

/* ---- scanner ---- */

typedef struct { double centre; char band[12]; } hop_t;
static hop_t  hops[256];
static int    nhops;
static struct { char band[12]; double lo, hi; } ranges[64];
static int    nranges;
static msid_spectrum *spec;

static void build_plan(void)
{
    double usable = SCAN_RATE * USABLE;
    nhops = 0; nranges = 0;
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.npano; i++) free(S.pano[i].levels);
    S.npano = 0;
    for (int s = 0; s < S.set.nscan; s++) {
        const band_t *b = band_by_id(S.set.scan[s]);
        if (!b) continue;
        for (int r = 0; r < b->nranges; r++) {
            double lo = b->ranges[r][0], hi = b->ranges[r][1];
            if (nranges < 64) {
                snprintf(ranges[nranges].band, 12, "%s", b->id);
                ranges[nranges].lo = lo; ranges[nranges].hi = hi; nranges++;
            }
            if (S.npano < 48) {
                panorama_t *p = &S.pano[S.npano++];
                memset(p, 0, sizeof *p);
                snprintf(p->key, sizeof p->key, "%s#%d", b->id, r);
                snprintf(p->band, sizeof p->band, "%s", b->id);
                p->lo = lo; p->hi = hi; p->res = 5000;
                p->n = (int)((hi - lo) / p->res) + 1;
                p->levels = malloc(sizeof(float) * (size_t)p->n);
                for (int k = 0; k < p->n; k++) p->levels[k] = -140;
                p->floor = -100;
            }
            double c = lo + usable / 2;
            do {
                double centre = c + b->step / 2;             /* keep DC between two channels */
                if (msi_frequency_supported((uint64_t)centre) && nhops < 256) {
                    hops[nhops].centre = centre;
                    snprintf(hops[nhops].band, 12, "%s", b->id);
                    nhops++;
                }
                c += usable;
            } while (c - usable / 2 < hi);
        }
    }
    /* sort by frequency: short retunes */
    for (int i = 1; i < nhops; i++)
        for (int k = i; k > 0 && hops[k].centre < hops[k - 1].centre; k--) { hop_t t = hops[k]; hops[k] = hops[k - 1]; hops[k - 1] = t; }
    S.hops_per_sweep = nhops;
    /* forget live signals of bands no longer scanned */
    int k = 0;
    for (int i = 0; i < S.nsig; i++) {
        int keep = 0;
        for (int s = 0; s < S.set.nscan; s++) if (!strcmp(S.sig[i].band, S.set.scan[s])) keep = 1;
        if (keep) S.sig[k++] = S.sig[i];
    }
    S.nsig = k;
    S.plan_changed = 0;
    pthread_mutex_unlock(&S.lock);
}

void radio_replan(void) { S.plan_changed = 1; }

static signal_t *sig_find(double f)
{
    for (int i = 0; i < S.nsig; i++) if (S.sig[i].freq == f) return &S.sig[i];
    return NULL;
}

static signal_t *sig_add(void)
{
    if (S.nsig == S.capsig) {
        S.capsig = S.capsig ? S.capsig * 2 : 128;
        S.sig = realloc(S.sig, (size_t)S.capsig * sizeof *S.sig);
        if (!S.sig) abort();
    }
    signal_t *s = &S.sig[S.nsig++];
    memset(s, 0, sizeof *s);
    return s;
}

static double duty(const signal_t *s)
{
    if (!s->nrecent) return 0;
    int on = 0;
    for (int i = 0; i < s->nrecent; i++) on += s->recent[i];
    return (double)on / s->nrecent;
}

static int is_digital(const signal_t *s)
{
    return s->bandwidth >= 16000 && s->bandwidth <= 30000 && s->mode != M_WFM && s->nrecent >= 6 && duty(s) > 0.8;
}

static int ref_harmonic(double f)
{
    double r = fmod(f, 24e6);
    return r < 50000 || r > 24e6 - 50000;
}

typedef struct { int mode; const char *reason; int weight; } guess_t;

/* How a signal is modulated, from its spectrum shape and envelope (Scanner.classify). */
static guess_t classify(const float *db, int peak, int a, int b, double bin_hz, float snr, const band_t *band, double freq)
{
    int prior = !strcmp(band->id, "hamhf") ? (freq < 10e6 ? M_LSB : M_USB) : (int)band->mode;
    if (!strcmp(band->id, "fm")) return (guess_t){ M_WFM, "FM broadcast band", 3 };
    double bw = (b - a + 1) * bin_hz;
    if (bw >= 60000) return (guess_t){ M_WFM, "Wide signal, typical of FM broadcast", 3 };
    if (b - a < 4) return (guess_t){ prior, "Plain carrier, no voice on it yet; using the band plan", 1 };
    if (snr < 12) return (guess_t){ prior, "Too weak to tell; using the band plan", 1 };

    int n = b - a + 1;
    float *inside = malloc(sizeof(float) * (size_t)n);
    memcpy(inside, db + a, sizeof(float) * (size_t)n);
    for (int i = 1; i < n; i++)
        for (int k = i; k > 0 && inside[k] < inside[k - 1]; k--) { float t = inside[k]; inside[k] = inside[k - 1]; inside[k - 1] = t; }
    float median = inside[n / 2];
    free(inside);
    float carrier = db[peak] - median;
    float lower = 0, upper = 0;
    for (int k = a; k <= b; k++) {
        if (k == peak) continue;
        float p = powf(10, db[k] / 10);
        if (k < peak) lower += p; else upper += p;
    }
    float asym = 10 * log10f(fmaxf(upper, 1e-20f) / fmaxf(lower, 1e-20f));
    float cv = msid_spectrum_envelope_cv(spec, a, b);
    float fm_limit = 0.12f + 1.2f / sqrtf(powf(10, snr / 10));

    if (carrier < 4 && fabsf(asym) > 6)
        return (guess_t){ asym > 0 ? M_USB : M_LSB, "Energy on one side only, no carrier: sideband", 2 };
    if (cv < fm_limit && carrier < 10) return (guess_t){ M_NFM, "Steady amplitude: frequency modulated voice", 2 };
    if (carrier >= 8 && cv >= fm_limit * 0.8f) return (guess_t){ M_AM, "Strong centre carrier with changing amplitude: AM", 2 };
    return (guess_t){ prior, "Unclear shape; using the band plan", 1 };
}

static void vote(signal_t *s, guess_t g)
{
    s->votes[g.mode] += g.weight;
    int total = 0, best = 0;
    for (int m = 0; m < M_COUNT; m++) { total += s->votes[m]; if (s->votes[m] > s->votes[best]) best = m; }
    if (g.mode == best) snprintf(s->reason, sizeof s->reason, "%s", g.reason);
    s->mode = best;
    s->confidence = (double)s->votes[best] / (total ? total : 1);
}

/* Analyse one hop's spectrum; marks what it saw in `seen`. */
static void analyse(const float *db, double centre, double *seen, int *nseen, int maxseen)
{
    const int n = FFT_SIZE;
    double bin_hz = SCAN_RATE / n;
    int lo = (int)(n * (1 - USABLE) / 2), hi = n - lo;
    int dc_guard = (int)(20000 / bin_hz);
    msid_detect_params_t params = { bin_hz, lo, hi, dc_guard, S.set.threshold, 64, 6 };
    static float floor_db[FFT_SIZE];
    static msid_signal_t found[256];
    int count = msid_detect(db, n, &params, floor_db, found, 256);

    float tmp[FFT_SIZE];
    memcpy(tmp, floor_db + lo, sizeof(float) * (size_t)(hi - lo));
    int m = hi - lo;
    /* median floor (nth element by partial sort would do; n is small enough for qsort) */
    for (int i = 1; i < m; i++) {
        float v = tmp[i]; int k = i;
        while (k > 0 && tmp[k - 1] > v) { tmp[k] = tmp[k - 1]; k--; }
        tmp[k] = v;
    }
    float median_floor = tmp[m / 2];
    double now = now_s();

    pthread_mutex_lock(&S.lock);
    /* panorama: strongest level per 5 kHz cell, lightly smoothed with history */
    for (int pi = 0; pi < S.npano; pi++) {
        panorama_t *p = &S.pano[pi];
        if (p->lo > centre + SCAN_RATE / 2 || p->hi < centre - SCAN_RATE / 2) continue;
        int touched = 0;
        int c0 = -1; float best = -200;
        for (int k = lo; k < hi; k++) {
            double f = centre + (k - n / 2) * bin_hz;
            if (f < p->lo || f > p->hi) continue;
            int cell = (int)((f - p->lo) / p->res);
            float v = abs(k - n / 2) < dc_guard ? floor_db[k] : db[k];
            if (cell != c0) {
                if (c0 >= 0 && c0 < p->n) { float old = p->levels[c0]; p->levels[c0] = old < -139 ? best : 0.4f * old + 0.6f * best; }
                c0 = cell; best = v;
            } else if (v > best) best = v;
            touched = 1;
        }
        if (c0 >= 0 && c0 < p->n) { float old = p->levels[c0]; p->levels[c0] = old < -139 ? best : 0.4f * old + 0.6f * best; }
        if (touched) { p->floor = median_floor; p->updated = now; }
    }

    for (int i = 0; i < count; i++) {
        msid_signal_t *sg = &found[i];
        int peak = sg->peak_bin, a = sg->lo_bin, b = sg->hi_bin;
        double f = centre + (peak - n / 2) * bin_hz;
        const band_t *band = NULL;
        for (int r = 0; r < nranges; r++)
            if (f >= ranges[r].lo && f <= ranges[r].hi) { band = band_by_id(ranges[r].band); break; }
        if (!band) continue;
        /* snap the centre of the occupied band, not the peak: the peak wanders with the audio */
        double cf = b - a >= 4 ? centre + ((a + b) / 2.0 - n / 2) * bin_hz : f;
        double snapped = band_snap(band, cf);
        int narrow = sg->bandwidth_hz < 3 * bin_hz;
        guess_t g = classify(db, peak, a, b, bin_hz, sg->snr_db, band, snapped);
        double fine = centre + (sg->centre_bin - n / 2) * bin_hz;

        signal_t *s = sig_find(snapped);
        if (s) {
            s->last = now;
            s->lastdb = sg->peak_db;
            if (sg->peak_db > s->peak) s->peak = sg->peak_db;
            s->snr = sg->snr_db;
            s->bandwidth = 0.8 * s->bandwidth + 0.2 * sg->bandwidth_hz;
        } else {
            s = sig_add();
            s->freq = snapped;
            snprintf(s->band, sizeof s->band, "%s", band->id);
            s->mode = g.mode;
            s->bandwidth = sg->bandwidth_hz;
            s->first = s->last = now;
            s->peak = s->lastdb = sg->peak_db;
            s->snr = sg->snr_db;
            s->interference = narrow && ref_harmonic(snapped);
        }
        vote(s, g);
        s->offset = fine - snapped;
        s->ch_snr = sg->channel_snr_db;
        if (*nseen < maxseen) seen[(*nseen)++] = snapped;
    }
    pthread_mutex_unlock(&S.lock);
}

static void finish_sweep(const double *seen, int nseen, double started)
{
    static heard_t heard[512];
    static double noise[512];
    static double stations[128][2];
    char bands[16][12]; int nb = 0;
    int nh = 0, nn = 0, ns = 0;
    double now = now_s();
    double bin_hz = SCAN_RATE / FFT_SIZE;

    for (int i = 0; i < nhops; i++) {
        int dup = 0;
        for (int k = 0; k < nb; k++) if (!strcmp(bands[k], hops[i].band)) dup = 1;
        if (!dup && nb < 16) snprintf(bands[nb++], 12, "%s", hops[i].band);
    }

    pthread_mutex_lock(&S.lock);
    S.sweeps++;
    S.sweep_seconds = now - started;
    for (int i = 0; i < S.nsig; i++) {
        signal_t *s = &S.sig[i];
        int on = 0;
        for (int k = 0; k < nseen; k++) if (seen[k] == s->freq) { on = 1; break; }
        s->on_now = on;
        if (on) s->hits++;
        s->sweeps_since++;
        if (s->nrecent == 60) { memmove(s->recent, s->recent + 1, 59); s->nrecent--; }
        s->recent[s->nrecent++] = (uint8_t)on;
        int narrow = s->bandwidth < 4.5 * bin_hz;
        double r = fmod(s->freq, 500000);
        int clock_grid = r < 3000 || r > 497000;
        if (narrow && ((s->nrecent >= 10 && duty(s) > 0.6) || (clock_grid && s->hits >= 3))) s->interference = 1;
    }
    /* forget one-off blips after a while */
    int k = 0;
    for (int i = 0; i < S.nsig; i++)
        if (S.sig[i].hits > 1 || S.sig[i].last > now - 15 * 60) S.sig[k++] = S.sig[i];
    S.nsig = k;

    for (int i = 0; i < S.nsig; i++) {
        signal_t *s = &S.sig[i];
        if (s->interference || is_digital(s)) { if (nn < 512) noise[nn++] = s->freq; continue; }
        if (s->on_now && s->bandwidth >= 4000 && s->mode != M_WFM && strcmp(s->band, "fm") && nh < 512) {
            heard_t *h = &heard[nh++];
            h->freq = s->freq;
            snprintf(h->band, sizeof h->band, "%s", s->band);
            h->mode = s->mode; h->snr = s->snr; h->offset = s->offset; h->ch_snr = s->ch_snr; h->bw = s->bandwidth;
        }
        if (!strcmp(s->band, "fm") && s->on_now && s->snr >= 15 && s->bandwidth > 60000 && ns < 128) {
            stations[ns][0] = s->freq; stations[ns][1] = s->snr; ns++;
        }
    }
    logbook_record_sweep(now, now - started, (const char (*)[12])bands, nb, heard, nh, noise, nn,
                         (const double (*)[2])stations, ns);
    pthread_mutex_unlock(&S.lock);
}

static void one_sweep(void)
{
    static float frames[AVERAGES * 2 * FFT_SIZE];
    static float db[FFT_SIZE];
    static double seen[1024];
    int nseen = 0;
    double started = now_s();

    for (int i = 0; i < nhops && running; i++) {
        if (S.plan_changed) return;
        msi_set_frequency(dev, (uint64_t)hops[i].centre);
        pthread_mutex_lock(&S.lock);
        S.hop = hops[i].centre;
        pthread_mutex_unlock(&S.lock);
        /* with the settle hold on, everything after msi_set_frequency returns is good */
        ring_discard();
        int got = 0;
        double deadline = now_s() + 0.25;
        while (got < AVERAGES && running) {
            double left = deadline - now_s();
            if (left <= 0 || !ring_read(frames + (size_t)got * 2 * FFT_SIZE, FFT_SIZE, left)) break;
            got++;
        }
        if (!device_ok()) return;
        if (!got) continue;
        msid_spectrum_average(spec, frames, (unsigned)got, db);
        analyse(db, hops[i].centre, seen, &nseen, 1024);
    }
    if (running && nhops) finish_sweep(seen, nseen, started);
}

/* ---- FM station names (RDS) ---- */

static int fm_candidates(double now, double *out, int max)
{
    int n = 0;
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.nst && n < max; i++) {
        fmstation_t *x = &S.st[i];
        if (now - x->last > 2 * 3600) continue;
        int due;
        if (x->name[0]) due = now - x->named_at > 12 * 3600 && now - x->tried_at > 3600;
        else {
            int t = x->tries < 8 ? x->tries : 8;
            due = x->tried_at == 0 || now - x->tried_at > 1800.0 * t;
        }
        if (due) out[n++] = x->freq;
    }
    pthread_mutex_unlock(&S.lock);
    return n;
}

static void read_station(double f)
{
    set_status(ACT_FM_NAMES, "Reading the name of the FM station on %.1f MHz", f / 1e6);
    msi_set_frequency(dev, (uint64_t)(f - FM_OFFSET));
    msi_set_agc(dev, 1, -30);
    ring_discard();
    msid_demod *d = msid_demod_new(SCAN_RATE);
    msid_rds *r = msid_rds_new();
    msid_demod_set_mode(d, MSID_WFM, 0);
    msid_demod_set_offset(d, FM_OFFSET);
    const size_t n = 72000;                        /* 10 ms */
    float *iq = malloc(sizeof(float) * 2 * n);
    float audio[600];
    char last_ps[20] = "";
    int stable = 0;
    double t0 = now_s(), next_check = t0 + 1;
    msid_rds_info_t info;
    memset(&info, 0, sizeof info);
    while (running) {
        if (!ring_read(iq, n, 1.0)) break;
        msid_demod_process(d, iq, n, audio, 600);
        size_t mn = 0;
        const float *mpx = msid_demod_mpx(d, &mn);
        if (mpx && mn) msid_rds_process(r, mpx, mn);
        double t = now_s();
        if (t < next_check) continue;
        next_check = t + 1;
        msid_rds_info(r, &info);
        if (info.has_station_name) {
            if (!strcmp(info.station_name, last_ps)) stable++;
            else { stable = 0; snprintf(last_ps, sizeof last_ps, "%s", info.station_name); }
        }
        double el = t - t0;
        if (el > 4 && info.groups == 0) break;                         /* no RDS on this one */
        if (stable >= 2 && (info.has_radio_text || el > 9)) break;
        if (el > 14) break;
    }
    msid_rds_info(r, &info);
    pthread_mutex_lock(&S.lock);
    for (int i = 0; i < S.nst; i++)
        if (S.st[i].freq == f) { S.st[i].tried_at = now_s(); S.st[i].tries++; }
    if (info.has_station_name || info.has_radio_text) {
        char ps[20];
        snprintf(ps, sizeof ps, "%s", info.station_name);
        for (int i = (int)strlen(ps) - 1; i >= 0 && ps[i] == ' '; i--) ps[i] = 0;   /* trailing spaces */
        char *p = ps; while (*p == ' ') p++;
        char rt[132];
        snprintf(rt, sizeof rt, "%s", info.radio_text);
        for (int i = (int)strlen(rt) - 1; i >= 0 && rt[i] == ' '; i--) rt[i] = 0;
        logbook_station_name(f, info.has_station_name ? p : NULL, info.has_radio_text ? rt : NULL,
                             info.pty, info.has_pi ? info.pi : -1);
        logmsg("FM %.1f MHz: \"%s\" %s", f / 1e6, p, rt);
    }
    pthread_mutex_unlock(&S.lock);
    free(iq);
    msid_rds_free(r);
    msid_demod_free(d);
    msi_set_gain(dev, S.set.gain);                 /* back to the scanner's fixed gain */
}

/* ---- aircraft (ADS-B) ---- */

static int bits(const uint8_t *m, int from, int count)
{
    int v = 0;
    for (int i = from; i < from + count; i++) v = (v << 1) | ((m[i / 8] >> (7 - i % 8)) & 1);
    return v;
}

static double cmod(double a, double b) { return a - b * floor(a / b); }

static int nl(double lat)
{
    double a = fabs(lat);
    if (a < 1e-9) return 59;
    if (fabs(a - 87) < 1e-9) return 2;
    if (a > 87) return 1;
    double x = 1 - (1 - cos(M_PI / 30)) / pow(cos(M_PI / 180 * a), 2);
    return (int)floor(2 * M_PI / acos(x));
}

static int cpr_global(int elat, int elon, int olat, int olon, int newest_odd, double *lat, double *lon)
{
    double s = 131072.0;
    double le = elat / s, lo = olat / s, ge = elon / s, go = olon / s;
    double j = floor(59 * le - 60 * lo + 0.5);
    double lat0 = 360.0 / 60 * (cmod(j, 60) + le), lat1 = 360.0 / 59 * (cmod(j, 59) + lo);
    if (lat0 >= 270) lat0 -= 360;
    if (lat1 >= 270) lat1 -= 360;
    if (nl(lat0) != nl(lat1)) return 0;
    double la = newest_odd ? lat1 : lat0;
    int n = nl(la);
    double ni = (newest_odd ? n - 1 : n); if (ni < 1) ni = 1;
    double m = floor(ge * (n - 1) - go * n + 0.5);
    double lg = 360.0 / ni * (cmod(m, ni) + (newest_odd ? go : ge));
    if (lg >= 180) lg -= 360;
    if (fabs(la) > 90) return 0;
    *lat = la; *lon = lg;
    return 1;
}

static void cpr_local(int clat, int clon, int odd, double rlat, double rlon, double *lat, double *lon)
{
    double s = 131072.0, f = odd ? 1 : 0;
    double yl = clat / s, xl = clon / s;
    double dlat = 360.0 / (60 - f);
    double j = floor(rlat / dlat) + floor(0.5 + cmod(rlat, dlat) / dlat - yl);
    double la = dlat * (j + yl);
    int z = nl(la) - (int)f;
    double dlon = 360.0 / (z < 1 ? 1 : z);
    double m = floor(rlon / dlon) + floor(0.5 + cmod(rlon, dlon) / dlon - xl);
    *lat = la; *lon = dlon * (m + xl);
}

static double dist_km(double a1, double o1, double a2, double o2)
{
    double r = M_PI / 180, dl = (a2 - a1) * r, dn = (o2 - o1) * r;
    double h = sin(dl / 2) * sin(dl / 2) + cos(a1 * r) * cos(a2 * r) * sin(dn / 2) * sin(dn / 2);
    return 6371 * 2 * atan2(sqrt(h), sqrt(1 - h));
}

static void on_modes(const uint8_t msg[14], float level, void *ctx)
{
    (void)ctx;
    int df = bits(msg, 0, 5);
    if (df != 17 && df != 18) return;
    uint32_t icao = (uint32_t)bits(msg, 8, 24);
    int tc = bits(msg, 32, 5);
    double now = now_s();

    pthread_mutex_lock(&S.lock);
    S.air_messages++;
    aircraft_t *a = NULL;
    for (int i = 0; i < S.nair; i++) if (S.air[i].icao == icao) { a = &S.air[i]; break; }
    if (!a) {
        if (S.nair == 256) {
            int old = 0;
            for (int i = 1; i < S.nair; i++) if (S.air[i].last < S.air[old].last) old = i;
            S.air[old] = S.air[--S.nair];
        }
        a = &S.air[S.nair++];
        memset(a, 0, sizeof *a);
        a->icao = icao;
        a->first = now;
    }
    int new_session = a->last < S.air_session_start;
    a->last = now;
    a->messages++;
    a->level = 20 * log10f(fmaxf(level, 1e-9f));

    if (tc >= 1 && tc <= 4) {
        static const char cs[] = "#ABCDEFGHIJKLMNOPQRSTUVWXYZ##### ###############0123456789######";
        char s[9]; int k = 0;
        for (int i = 0; i < 8; i++) { char c = cs[bits(msg, 40 + 6 * i, 6)]; if (c != '#' && c != ' ') s[k++] = c; }
        s[k] = 0;
        if (k) snprintf(a->callsign, sizeof a->callsign, "%s", s);
        a->category = bits(msg, 37, 3);
    } else if (tc >= 9 && tc <= 18) {
        int alt = bits(msg, 40, 12);
        if (alt && (alt & 0x10)) { int nn = ((alt & 0xFE0) >> 1) | (alt & 0xF); a->altitude = nn * 25 - 1000; a->has_alt = 1; }
        int odd = bits(msg, 53, 1), clat = bits(msg, 54, 17), clon = bits(msg, 71, 17);
        if (odd) { a->odd_lat = clat; a->odd_lon = clon; a->odd_at = now; }
        else { a->even_lat = clat; a->even_lon = clon; a->even_at = now; }
        double la = 0, lo = 0; int ok = 0;
        if (a->has_pos && now - a->lastpos < 30) { cpr_local(clat, clon, odd, a->lat, a->lon, &la, &lo); ok = 1; }
        else if (a->even_at > 0 && a->odd_at > 0 && fabs(a->even_at - a->odd_at) < 10)
            ok = cpr_global(a->even_lat, a->even_lon, a->odd_lat, a->odd_lon, odd, &la, &lo);
        if (ok && a->has_pos && dist_km(a->lat, a->lon, la, lo) > 2 + (now - a->lastpos) * 0.35) ok = 0;
        if (ok) {
            a->lat = la; a->lon = lo; a->has_pos = 1; a->lastpos = now;
            if (!a->ntrail || dist_km(a->trail[a->ntrail - 1][0], a->trail[a->ntrail - 1][1], la, lo) > 0.2) {
                if (a->ntrail == 60) { memmove(a->trail[0], a->trail[1], sizeof a->trail[0] * 59); a->ntrail--; }
                a->trail[a->ntrail][0] = la; a->trail[a->ntrail][1] = lo; a->ntrail++;
            }
        }
    } else if (tc == 19) {
        int sub = bits(msg, 37, 3);
        if (sub == 1 || sub == 2) {
            int ew = bits(msg, 46, 10), ns = bits(msg, 57, 10);
            if (ew > 0 && ns > 0) {
                double sc = sub == 2 ? 4 : 1;
                double vx = (ew - 1) * sc * (bits(msg, 45, 1) ? -1 : 1);
                double vy = (ns - 1) * sc * (bits(msg, 56, 1) ? -1 : 1);
                double tr = atan2(vx, vy) * 180 / M_PI;
                if (tr < 0) tr += 360;
                a->speed = sqrt(vx * vx + vy * vy); a->track = tr; a->has_vel = 1;
                int vr = bits(msg, 69, 9);
                if (vr) { a->vrate = (vr - 1) * 64 * (bits(msg, 68, 1) ? -1 : 1); a->has_vrate = 1; }
            }
        }
    }
    logbook_plane(a, new_session);
    pthread_mutex_unlock(&S.lock);
}

static int restart_at(double rate)
{
    msi_stop_rx(dev);
    msi_set_sample_rate(dev, (uint32_t)rate);
    ring_discard();
    int r = msi_start_rx(dev, on_iq, NULL);
    if (r != MSI_OK) logmsg("restart at %.1f MS/s failed: %s", rate / 1e6, msi_strerror(r));
    return r == MSI_OK;
}

static void aircraft_session(int minutes)
{
    double now = now_s();
    pthread_mutex_lock(&S.lock);
    S.air_session_start = now;
    S.air_session_end = now + minutes * 60.0;
    pthread_mutex_unlock(&S.lock);
    set_status(ACT_AIRCRAFT, "Listening for aircraft on 1090 MHz");
    msi_set_settle_hold(dev, 0, 0);
    msi_set_frequency(dev, (uint64_t)ADSB_FREQ);
    msi_set_gain(dev, 80);              /* replies are short bursts an average-level AGC can't follow */
    if (!restart_at(ADSB_RATE)) return;
    msid_modes *m = msid_modes_new(on_modes, NULL);
    const size_t n = 60000;
    float *iq = malloc(sizeof(float) * 2 * n);
    while (running && now_s() < S.air_session_end && !S.plan_changed) {
        if (!ring_read(iq, n, 1.0)) { if (!device_ok()) break; continue; }
        msid_modes_process_iq(m, iq, n);
        int left = (int)(S.air_session_end - now_s());
        set_status(ACT_AIRCRAFT, "Listening for aircraft on 1090 MHz (%d s left)", left > 0 ? left : 0);
    }
    free(iq);
    msid_modes_free(m);
    pthread_mutex_lock(&S.lock);
    S.air_session_end = now_s();
    pthread_mutex_unlock(&S.lock);
    if (!device_ok()) return;
    msi_set_gain(dev, S.set.gain);
    msi_set_settle_hold(dev, 1, 0);
    restart_at(SCAN_RATE);
}

/* ---- main loop ---- */

static int open_receiver(void)
{
    int r = msi_open(&dev, 0);
    if (r != MSI_OK) {
        dev = NULL;
        if (r == MSI_ERR_ACCESS) set_status(ACT_NO_RECEIVER, "The receiver is in use by another program, or this user may not open it");
        else set_status(ACT_NO_RECEIVER, "Plug in the receiver");
        pthread_mutex_lock(&S.lock); S.receiver_present = 0; pthread_mutex_unlock(&S.lock);
        return 0;
    }
    msi_set_sample_rate(dev, (uint32_t)SCAN_RATE);
    msi_set_ppm(dev, S.set.ppm);
    msi_set_iq_correction(dev, 1);       /* removes the centre spike and mirror images */
    msi_set_gain(dev, S.set.gain);       /* fixed, so levels stay comparable */
    msi_set_settle_hold(dev, 1, 0);
    ring_discard();
    r = msi_start_rx(dev, on_iq, NULL);
    if (r != MSI_OK) {
        set_status(ACT_ERROR, "The receiver didn't start (%s)", msi_strerror(r));
        msi_close(dev); dev = NULL;
        return 0;
    }
    pthread_mutex_lock(&S.lock); S.receiver_present = 1; pthread_mutex_unlock(&S.lock);
    logmsg("receiver open, scanning");
    return 1;
}

static void *radio_main(void *arg)
{
    (void)arg;
    spec = msid_spectrum_new(FFT_SIZE);
    double next_save = now_s() + 60;
    pthread_mutex_lock(&S.lock);
    S.air_next = now_s() + 120;          /* scan first, so the dashboard fills up */
    S.next_fm = now_s() + 45;
    pthread_mutex_unlock(&S.lock);

    while (running) {
        if (!dev && !open_receiver()) { sleep(2); continue; }
        if (S.plan_changed || !nhops) { build_plan(); msi_set_gain(dev, S.set.gain); msi_set_ppm(dev, S.set.ppm); }
        double now = now_s();

        if (S.set.aircraft_minutes > 0 && now >= S.air_next) {
            S.air_next = now + 600;
            aircraft_session(S.set.aircraft_minutes);
        } else if (S.set.fm_names && now >= S.next_fm) {
            double list[4];
            int n = fm_candidates(now, list, 4);
            for (int i = 0; i < n && running && device_ok() && !S.plan_changed; i++) read_station(list[i]);
            double more[1];
            S.next_fm = now_s() + (fm_candidates(now_s(), more, 1) ? 90 : 300);
        } else {
            set_status(ACT_SCANNING, "Scanning %d band%s", S.set.nscan, S.set.nscan == 1 ? "" : "s");
            one_sweep();
        }

        if (dev && !device_ok()) {
            logmsg("receiver lost (state %d)", msi_get_state(dev));
            msi_stop_rx(dev);
            msi_close(dev);
            dev = NULL;
            set_status(ACT_NO_RECEIVER, "The receiver was unplugged. Plug it back in and listening resumes by itself.");
            pthread_mutex_lock(&S.lock); S.receiver_present = 0; pthread_mutex_unlock(&S.lock);
            sleep(2);
            continue;
        }
        if (dev) {
            float rms = 0, peak = 0;
            msi_get_level(dev, &rms, &peak);
            msi_stats_t st; msi_get_stats(dev, &st);
            pthread_mutex_lock(&S.lock);
            S.level_rms = rms; S.level_peak = peak;
            S.gain_now = msi_get_gain(dev);
            S.samples_lost = st.samples_lost;
            pthread_mutex_unlock(&S.lock);
        }
        if (now_s() > next_save) {
            pthread_mutex_lock(&S.lock);
            logbook_save(0);
            pthread_mutex_unlock(&S.lock);
            next_save = now_s() + 60;
        }
    }
    if (dev) { msi_stop_rx(dev); msi_close(dev); dev = NULL; }
    msid_spectrum_free(spec);
    return NULL;
}

void radio_start(void)
{
    ring = malloc(sizeof(int16_t) * RING_CAP);
    if (!ring) abort();
    running = 1;
    pthread_create(&thread, NULL, radio_main, NULL);
}

void radio_stop(void)
{
    running = 0;
    pthread_join(thread, NULL);
    free(ring);
}
