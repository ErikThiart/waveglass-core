/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Erik Thiart */
/* Small JSON helpers: a growable string buffer for writing, and a DOM parser for reading. */
#ifndef STATION_JSON_H
#define STATION_JSON_H

#include <stddef.h>

/* ---- writing ---- */

typedef struct {
    char  *s;
    size_t len, cap;
} sbuf;

void sb_init(sbuf *b);
void sb_free(sbuf *b);
void sb_putn(sbuf *b, const char *s, size_t n);
void sb_puts(sbuf *b, const char *s);
void sb_printf(sbuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
void sb_jstr(sbuf *b, const char *s);          /* quoted and escaped */
void sb_jnum(sbuf *b, double v);               /* shortest form; non-finite -> null */
void sb_time(sbuf *b, double unix_seconds);    /* "2026-12-02T20:41:05Z" */
/* Remove a trailing comma, if any (for building lists with a comma after each item). */
void sb_trim_comma(sbuf *b);

/* ---- reading ---- */

typedef enum { J_NULL, J_BOOL, J_NUM, J_STR, J_ARR, J_OBJ } jtype;

typedef struct jval jval;
struct jval {
    jtype  type;
    double num;           /* J_NUM, J_BOOL */
    char  *str;           /* J_STR; key for object members */
    char  *key;
    jval  *child;         /* first element or member */
    jval  *next;
};

jval       *json_parse(const char *text);       /* NULL on error */
void        json_free(jval *v);
jval       *json_get(const jval *obj, const char *key);
double      json_num(const jval *obj, const char *key, double dflt);
const char *json_str(const jval *obj, const char *key);   /* NULL if missing */
/* ISO 8601 time to Unix seconds (0 if missing or malformed). */
double      json_time(const jval *obj, const char *key);
double      parse_iso_time(const char *s);
/* Read up to n numbers from an array member into out; returns how many. */
int         json_nums(const jval *obj, const char *key, double *out, int n);
int         json_len(const jval *arr);

char *read_file(const char *path, size_t *len);  /* malloc'd, NUL-terminated */
int   write_file_atomic(const char *path, const char *data, size_t len);

#endif
