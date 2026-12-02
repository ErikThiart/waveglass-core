/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
#define _GNU_SOURCE
#include "json.h"

#include <ctype.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

/* ---- writing ---- */

void sb_init(sbuf *b) { b->s = NULL; b->len = b->cap = 0; }
void sb_free(sbuf *b) { free(b->s); sb_init(b); }

static void sb_grow(sbuf *b, size_t extra)
{
    if (b->len + extra + 1 <= b->cap) return;
    size_t cap = b->cap ? b->cap : 4096;
    while (cap < b->len + extra + 1) cap *= 2;
    char *n = realloc(b->s, cap);
    if (!n) abort();
    b->s = n;
    b->cap = cap;
}

void sb_putn(sbuf *b, const char *s, size_t n)
{
    sb_grow(b, n);
    memcpy(b->s + b->len, s, n);
    b->len += n;
    b->s[b->len] = 0;
}

void sb_puts(sbuf *b, const char *s) { sb_putn(b, s, strlen(s)); }

void sb_printf(sbuf *b, const char *fmt, ...)
{
    va_list ap;
    va_start(ap, fmt);
    char tmp[512];
    int n = vsnprintf(tmp, sizeof tmp, fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if ((size_t)n < sizeof tmp) { sb_putn(b, tmp, (size_t)n); return; }
    sb_grow(b, (size_t)n);
    va_start(ap, fmt);
    vsnprintf(b->s + b->len, (size_t)n + 1, fmt, ap);
    va_end(ap);
    b->len += (size_t)n;
}

void sb_jstr(sbuf *b, const char *s)
{
    sb_putn(b, "\"", 1);
    for (const unsigned char *p = (const unsigned char *)(s ? s : ""); *p; p++) {
        switch (*p) {
        case '"':  sb_puts(b, "\\\""); break;
        case '\\': sb_puts(b, "\\\\"); break;
        case '\n': sb_puts(b, "\\n"); break;
        case '\r': sb_puts(b, "\\r"); break;
        case '\t': sb_puts(b, "\\t"); break;
        default:
            if (*p < 0x20) sb_printf(b, "\\u%04x", *p);
            else sb_putn(b, (const char *)p, 1);
        }
    }
    sb_putn(b, "\"", 1);
}

void sb_jnum(sbuf *b, double v)
{
    if (!isfinite(v)) { sb_puts(b, "null"); return; }
    if (v == floor(v) && fabs(v) < 1e15) { sb_printf(b, "%.0f", v); return; }
    char tmp[40];
    for (int prec = 6; prec <= 17; prec++) {
        snprintf(tmp, sizeof tmp, "%.*g", prec, v);
        if (strtod(tmp, NULL) == v || prec == 17) break;
    }
    sb_puts(b, tmp);
}

void sb_time(sbuf *b, double t)
{
    time_t s = (time_t)llround(t);
    struct tm tm;
    gmtime_r(&s, &tm);
    char tmp[32];
    strftime(tmp, sizeof tmp, "\"%Y-%m-%dT%H:%M:%SZ\"", &tm);
    sb_puts(b, tmp);
}

void sb_trim_comma(sbuf *b)
{
    if (b->len && b->s[b->len - 1] == ',') b->s[--b->len] = 0;
}

/* ---- reading ---- */

typedef struct { const char *p; int depth; } parser;

static void skip_ws(parser *ps) { while (isspace((unsigned char)*ps->p)) ps->p++; }

static jval *new_val(jtype t)
{
    jval *v = calloc(1, sizeof *v);
    if (!v) abort();
    v->type = t;
    return v;
}

static void put_utf8(sbuf *b, unsigned cp)
{
    char o[4];
    if (cp < 0x80) { o[0] = (char)cp; sb_putn(b, o, 1); }
    else if (cp < 0x800) { o[0] = (char)(0xC0 | (cp >> 6)); o[1] = (char)(0x80 | (cp & 0x3F)); sb_putn(b, o, 2); }
    else if (cp < 0x10000) {
        o[0] = (char)(0xE0 | (cp >> 12)); o[1] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[2] = (char)(0x80 | (cp & 0x3F));
        sb_putn(b, o, 3);
    } else {
        o[0] = (char)(0xF0 | (cp >> 18)); o[1] = (char)(0x80 | ((cp >> 12) & 0x3F));
        o[2] = (char)(0x80 | ((cp >> 6) & 0x3F)); o[3] = (char)(0x80 | (cp & 0x3F));
        sb_putn(b, o, 4);
    }
}

static char *parse_string(parser *ps)
{
    if (*ps->p != '"') return NULL;
    ps->p++;
    sbuf b; sb_init(&b); sb_putn(&b, "", 0);
    while (*ps->p && *ps->p != '"') {
        if (*ps->p == '\\') {
            ps->p++;
            char c = *ps->p++;
            switch (c) {
            case 'n': sb_putn(&b, "\n", 1); break;
            case 't': sb_putn(&b, "\t", 1); break;
            case 'r': sb_putn(&b, "\r", 1); break;
            case 'b': sb_putn(&b, "\b", 1); break;
            case 'f': sb_putn(&b, "\f", 1); break;
            case 'u': {
                unsigned cp = 0;
                for (int i = 0; i < 4; i++) {
                    char h = *ps->p++;
                    cp <<= 4;
                    if (h >= '0' && h <= '9') cp |= (unsigned)(h - '0');
                    else if (h >= 'a' && h <= 'f') cp |= (unsigned)(h - 'a' + 10);
                    else if (h >= 'A' && h <= 'F') cp |= (unsigned)(h - 'A' + 10);
                    else { sb_free(&b); return NULL; }
                }
                put_utf8(&b, cp);
                break;
            }
            case 0: sb_free(&b); return NULL;
            default: sb_putn(&b, &c, 1);
            }
        } else {
            sb_putn(&b, ps->p, 1);
            ps->p++;
        }
    }
    if (*ps->p != '"') { sb_free(&b); return NULL; }
    ps->p++;
    return b.s;
}

static jval *parse_value(parser *ps);

static jval *parse_value(parser *ps)
{
    if (++ps->depth > 64) return NULL;
    skip_ws(ps);
    jval *v = NULL;
    char c = *ps->p;
    if (c == '{' || c == '[') {
        int obj = c == '{';
        v = new_val(obj ? J_OBJ : J_ARR);
        ps->p++;
        jval **tail = &v->child;
        skip_ws(ps);
        if (*ps->p == (obj ? '}' : ']')) { ps->p++; goto done; }
        for (;;) {
            char *key = NULL;
            if (obj) {
                skip_ws(ps);
                key = parse_string(ps);
                skip_ws(ps);
                if (!key || *ps->p != ':') { free(key); json_free(v); v = NULL; goto done; }
                ps->p++;
            }
            jval *item = parse_value(ps);
            if (!item) { free(key); json_free(v); v = NULL; goto done; }
            item->key = key;
            *tail = item;
            tail = &item->next;
            skip_ws(ps);
            if (*ps->p == ',') { ps->p++; continue; }
            if (*ps->p == (obj ? '}' : ']')) { ps->p++; break; }
            json_free(v); v = NULL; goto done;
        }
    } else if (c == '"') {
        char *s = parse_string(ps);
        if (s) { v = new_val(J_STR); v->str = s; }
    } else if (!strncmp(ps->p, "true", 4)) { v = new_val(J_BOOL); v->num = 1; ps->p += 4; }
    else if (!strncmp(ps->p, "false", 5)) { v = new_val(J_BOOL); ps->p += 5; }
    else if (!strncmp(ps->p, "null", 4)) { v = new_val(J_NULL); ps->p += 4; }
    else {
        char *end;
        double d = strtod(ps->p, &end);
        if (end != ps->p) { v = new_val(J_NUM); v->num = d; ps->p = end; }
    }
done:
    ps->depth--;
    return v;
}

jval *json_parse(const char *text)
{
    if (!text) return NULL;
    parser ps = { text, 0 };
    jval *v = parse_value(&ps);
    if (!v) return NULL;
    skip_ws(&ps);
    if (*ps.p) { json_free(v); return NULL; }
    return v;
}

void json_free(jval *v)
{
    while (v) {
        jval *n = v->next;
        json_free(v->child);
        free(v->str);
        free(v->key);
        free(v);
        v = n;
    }
}

jval *json_get(const jval *obj, const char *key)
{
    if (!obj || obj->type != J_OBJ) return NULL;
    for (jval *m = obj->child; m; m = m->next)
        if (m->key && !strcmp(m->key, key)) return m;
    return NULL;
}

double json_num(const jval *obj, const char *key, double dflt)
{
    jval *v = json_get(obj, key);
    return v && (v->type == J_NUM || v->type == J_BOOL) ? v->num : dflt;
}

const char *json_str(const jval *obj, const char *key)
{
    jval *v = json_get(obj, key);
    return v && v->type == J_STR ? v->str : NULL;
}

double parse_iso_time(const char *s)
{
    if (!s) return 0;
    struct tm tm = {0};
    int y, mo, d, h, mi;
    double sec;
    if (sscanf(s, "%d-%d-%dT%d:%d:%lf", &y, &mo, &d, &h, &mi, &sec) != 6) return 0;
    tm.tm_year = y - 1900; tm.tm_mon = mo - 1; tm.tm_mday = d;
    tm.tm_hour = h; tm.tm_min = mi; tm.tm_sec = (int)sec;
    double t = (double)timegm(&tm) + (sec - floor(sec));
    /* numeric offset such as +02:00 */
    const char *z = s + 19;
    while (*z && (isdigit((unsigned char)*z) || *z == '.')) z++;
    if (*z == '+' || *z == '-') {
        int oh = 0, om = 0;
        sscanf(z + 1, "%d:%d", &oh, &om);
        t -= (*z == '+' ? 1 : -1) * (oh * 3600 + om * 60);
    }
    return t;
}

double json_time(const jval *obj, const char *key)
{
    jval *v = json_get(obj, key);
    if (!v) return 0;
    if (v->type == J_NUM) return v->num + 978307200.0;   /* Swift's default: seconds since 2001 */
    return v->type == J_STR ? parse_iso_time(v->str) : 0;
}

int json_nums(const jval *obj, const char *key, double *out, int n)
{
    jval *a = json_get(obj, key);
    if (!a || a->type != J_ARR) return 0;
    int i = 0;
    for (jval *e = a->child; e && i < n; e = e->next) out[i++] = e->type == J_NUM ? e->num : 0;
    return i;
}

int json_len(const jval *arr)
{
    int n = 0;
    if (arr) for (jval *e = arr->child; e; e = e->next) n++;
    return n;
}

char *read_file(const char *path, size_t *len)
{
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    sbuf b; sb_init(&b);
    char tmp[65536];
    size_t n;
    while ((n = fread(tmp, 1, sizeof tmp, f)) > 0) sb_putn(&b, tmp, n);
    fclose(f);
    if (!b.s) sb_putn(&b, "", 0);
    if (len) *len = b.len;
    return b.s;
}

int write_file_atomic(const char *path, const char *data, size_t len)
{
    char tmp[4096];
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    FILE *f = fopen(tmp, "wb");
    if (!f) return -1;
    size_t w = fwrite(data, 1, len, f);
    int ok = w == len && fflush(f) == 0 && fsync(fileno(f)) == 0;
    fclose(f);
    if (!ok || rename(tmp, path) != 0) { unlink(tmp); return -1; }
    return 0;
}
