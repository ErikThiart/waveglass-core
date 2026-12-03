/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/*
 * Waveglass Station: an always-on radio logger for Linux. It scans the bands
 * with an msi2500 receiver, keeps a log of what it hears, learns when each
 * channel is busy, tells transmitters apart, reads FM station names and
 * follows aircraft, and shows all of it on a web dashboard.
 *
 * The activity history is stored in the same file format as the Waveglass Mac
 * app (activity.json), so it can be carried over, and it exports the Waveglass
 * Atlas spectrum summary (waveglass.spectrum-summary/1) and dataset CSV.
 */
#ifndef STATION_H
#define STATION_H

#include <pthread.h>
#include <stdint.h>

#include "json.h"

#define STATION_VERSION "0.2.0"

/* The product's name in one place (Waveglass). APP_ID names
   the program, its data folder and its service; the Makefile and install.sh pass
   their own copy, so change it there too. */
#ifndef APP_NAME
#define APP_NAME "Waveglass Station"
#endif
#ifndef APP_ID
#define APP_ID "waveglass-station"
#endif
#define WEEK_HOURS 168

/* ---- bands (the same presets as the Mac app) ---- */

typedef enum { M_WFM = 0, M_NFM, M_AM, M_USB, M_LSB, M_COUNT } dmode_t;

typedef struct {
    const char *id, *name, *subtitle, *about;
    dmode_t     mode;
    double      bandwidth, step;
    int         nranges;
    double      ranges[6][2];
} band_t;

extern const band_t BANDS[];
extern const int    NBANDS;
const band_t *band_by_id(const char *id);
const band_t *band_for(double f);
double        band_snap(const band_t *b, double f);
const char   *mode_name(int m);          /* "NFM" */
const char   *mode_friendly(int m);      /* "Voice FM" */
int           mode_from_name(const char *s);

/* ---- activity log (Mac app format) ---- */

typedef struct { double start, end; } txn_t;

typedef struct {
    double  freq;
    char    band[12];
    int     mode;
    double  onair[WEEK_HOURS];
    txn_t  *tx; int ntx, captx;     /* last week, oldest first */
    int     count;                  /* transmissions ever */
    double  first, last;
    int     alert;
    double  digital_at;             /* last heard as data (steady level, no voice); not saved */
} channel_t;

typedef struct {
    char   band[12];               /* "*" = all bands together */
    double observed[WEEK_HOURS];
    double busy[WEEK_HOURS];
} bandact_t;

typedef struct {
    double   freq;
    float    snr;
    double   last;
    char     name[20];             /* RDS programme service name */
    char     text[132];            /* RDS radio text */
    int      pty;
    int      pi;
    double   named_at;             /* when the name was last read */
    double   tried_at;             /* last time a read was attempted */
    int      tries;
} fmstation_t;

typedef struct {
    char    id[40];                /* UUID */
    double  channel;
    char    band[12];
    int     mode;
    char    tag[4];
    char    name[64];
    double  offset, offset_var, level, level_var, bandwidth;
    int     samples;
    double  onair[WEEK_HOURS];
    int     transmissions;
    double  longest;
    double  first, last;
    char    days[120][11];
    int     ndays;
} xmtr_t;

typedef struct {
    uint32_t icao;
    char     callsign[12];
    int      category;
    int      altitude, has_alt;
    double   speed, track; int has_vel;
    int      vrate, has_vrate;
    double   lat, lon; int has_pos;
    double   lastpos;
    double   trail[60][2]; int ntrail;
    double   first, last;
    int      messages;
    float    level;
    int      even_lat, even_lon, odd_lat, odd_lon;
    double   even_at, odd_at;
} aircraft_t;

typedef struct {               /* every aircraft ever heard (kept across restarts) */
    uint32_t icao;
    char     callsign[12];
    double   first, last;
    int      sightings, messages;
    int      max_alt;
    int      had_pos;
} plane_log_t;

/* One signal the scanner is following (live). */
typedef struct {
    double freq;
    char   band[12];
    int    mode;
    double bandwidth;
    double first, last;
    int    hits, sweeps_since;
    float  peak, lastdb, snr;
    uint8_t recent[60]; int nrecent;
    int    interference;
    int    votes[M_COUNT];
    char   reason[96];
    double confidence;
    double offset;
    float  ch_snr;
    int    on_now;               /* seen in the last complete sweep */
} signal_t;

typedef struct {
    char   key[16];             /* band id + "#" + range */
    char   band[12];
    double lo, hi, res;
    int    n;
    float *levels;
    float  floor;
    double updated;
} panorama_t;

/* A recorded transmission. */
typedef struct {
    char   file[96];            /* under clips/ */
    double start, dur, freq;
    char   band[12];
    int    mode;
    float  snr;
    int    state;               /* 0 waiting to be transcribed, 1 done, 2 no transcript */
    char  *text;
} clip_t;

/* Settings, changed from the dashboard. */
typedef struct {
    char   scan[16][12];        /* enabled band ids */
    int    nscan;
    int    gain;                /* scanner gain, dB */
    float  threshold;           /* dB above the noise floor */
    int    aircraft_minutes;    /* per 10 minutes: 0 = off */
    int    fm_names;            /* read FM station names */
    double ppm;
    char   grid[12];            /* Maidenhead, 4 to 8 characters, as set (stays on the station) */
    int    grid_precise;        /* share 8 characters (under 1 km) instead of 6 (about 5 km) */
    char   antenna[64];
    char   contributor[40];     /* random UUID */
    char   place[64];           /* the receiver's nickname */
    char   receiver[12];        /* "auto", "msi2500", "rtlsdr", "sim" */
    int    light;               /* lighter scanning for small computers */
    int    record;              /* record transmissions: 0 off, 1 starred channels, 2 all voice */
    int    clips_mb;            /* space for recordings */
    int    transcribe;
    char   whisper[512];        /* whisper.cpp program and model (found automatically if empty) */
    char   whisper_model[512];
    /* alerts */
    char   tg_token[128], tg_chat[48];
    char   ntfy_url[200];
    int    alert_starred, alert_new_xmtr, alert_aircraft;
    /* Waveglass Atlas */
    int    share;
    char   share_url[200];
    double share_last;
    double share_next;          /* after a failed upload: not before this */
    int    share_fails;
    double share_snap;          /* when the last weekly summary was put in the outbox */
    double clock_unsynced;      /* seconds listened while the system clock was not synchronised */
    char   share_status[160];
    int    setup_done;
} settings_t;

typedef enum { ACT_STARTING = 0, ACT_NO_RECEIVER, ACT_SCANNING, ACT_FM_NAMES, ACT_AIRCRAFT, ACT_ERROR, ACT_RECORDING } activity_t;

typedef struct {
    pthread_mutex_t lock;
    char         dir[1024];     /* data folder */
    settings_t   set;

    /* history */
    channel_t   *ch; int nch, capch;
    bandact_t    bands[24]; int nbands;
    fmstation_t  st[128]; int nst;
    xmtr_t      *tx; int ntx, captx;
    plane_log_t *planes; int nplanes, capplanes;
    double       last_scan;
    double       started;
    uint64_t     sweeps_total;
    double       scanned_total;     /* seconds */
    int          dirty;

    /* live */
    activity_t   activity;
    char         detail[160];
    char         error[160];
    double       hop;
    int          hops_per_sweep;
    double       sweep_seconds;
    uint64_t     sweeps;
    signal_t    *sig; int nsig, capsig;
    panorama_t   pano[48]; int npano;
    aircraft_t   air[256]; int nair;
    uint64_t     air_messages;
    double       air_session_start, air_session_end, air_next;
    int          receiver_present;
    int          simulated;      /* the simulator ran: its made-up traffic never goes to Atlas */
    int          gain_now;
    float        level_rms, level_peak;
    double       next_fm, fm_now;
    uint64_t     samples_lost;
    int          plan_changed;
    int          reopen;            /* receiver choice changed */
    char         rx_label[64], rx_hardware[32];
    double       scan_rate;
    double       voice_min_bw;      /* narrower is a carrier, not a voice (Hz) */
    double       rec_freq, rec_start;
    clip_t      *clips; int nclips, capclips;
} station_t;

extern station_t S;

/* logbook.c */
void   week_hour_init(void);
int    week_hour(double t);                     /* local time, Monday 00:00 = 0 */
void   day_key(double t, char out[11]);         /* local yyyy-mm-dd */
void   uuid_new(char out[40]);
void   logbook_load(void);
void   logbook_save(int force);
typedef struct { double freq; char band[12]; int mode; float snr; double offset; float ch_snr; double bw; } heard_t;
void   logbook_record_sweep(double now, double duration, const char (*bands)[12], int nbands,
                            const heard_t *heard, int nheard, const double *noise, int nnoise,
                            const double (*stations)[2], int nstations);
void   logbook_station_name(double f, const char *name, const char *text, int pty, int pi);
void   logbook_plane(const aircraft_t *a, int new_session);
void   logbook_clear(void);
void   settings_save(void);
/* exports (caller holds the lock) */
void   export_activity(sbuf *b);
void   export_summary(sbuf *b);
void   day_utc(double t, char out[11]);
int    clock_synced(void);
int    is_raspberry_pi(void);
void   atlas_grid(char out[12]);
int    atlas_queued(void);
void   export_csv(sbuf *b);
void   export_transmissions_csv(sbuf *b);
void   export_aircraft_csv(sbuf *b);
channel_t *channel_find(double f);
double     band_profile(const char *band, int h);     /* busy fraction, -1 = not scanned */
double     channel_profile(const channel_t *c, int h);

void   logbook_extend(double f, double start, double end);

/* clips.c: recordings and transcripts */
void   clips_init(void);
int    clips_new_path(double t, double f, char *path, size_t n, char *name, size_t nn);
void   clips_add(const char *name, double start, double dur, double freq, const char *band, int mode, float snr);
void   clips_json(sbuf *b, const char *query, int limit);       /* caller holds the lock */
int    clips_delete(const char *name);
const char *whisper_status(void);

/* voice.c: a clean copy of a recording for the transcriber */
typedef struct { int bandlimited, rnnoise, agc; float rn_vad_mean, rn_speech, gain_db; } voice_stats_t;
int    voice_prepare(const char *in_wav, const char *out_wav, voice_stats_t *st);
int    voice_have_rnnoise(void);
/* clips.c, for experiments: transcribe one file the way the station does; malloc'd text or NULL */
char  *clips_transcribe_file(const char *wav, voice_stats_t *st, double *seconds);

/* notify.c: phone alerts and the Atlas upload */
void   notify_start(void);
void   notify_send(const char *title, const char *body);   /* queues; returns at once */
int    notify_test(char *err, size_t n);
void   atlas_upload_now(void);

/* radio.c */
void  radio_start(void);
void  radio_stop(void);
void  radio_replan(void);

/* web.c */
int   web_serve(const char *addr, int port);   /* blocks */

/* small helpers */
double now_s(void);
void   logmsg(const char *fmt, ...) __attribute__((format(printf, 1, 2)));

#endif
