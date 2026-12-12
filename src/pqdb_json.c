/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/* The JSON reader of the writer: see pqdb_json.h. Never called from a real-time path. */
#define _GNU_SOURCE
#include "pqdb_json.h"

#include <omxcontract/omx_check.h>   /* OMXC_PRE, OMXC_POST: the checked conditions (omx-contract >= 0.28.0) */
#include <errno.h>
#include <locale.h>
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define DEPTH_MAX 256

typedef struct { const char *p, *end, *start; char *why; size_t why_n; int depth; } rd;

/** A refusal of the reader.
 * PRE: r a reader; what its reason.
 * POST: -1, and r->why (when asked for) `<what> at byte <n>`. */
static int bad(rd *r, const char *what)
{
    OMXC_PRE(r && what);
    if (r->why && r->why_n)
        snprintf(r->why, r->why_n, "%s at byte %ld", what, (long)(r->p - r->start));
    OMXC_POST(!r->why || !r->why_n || r->why[0] != 0);
    return -1;
}

/** Skip white space.
 * PRE: r a reader, r->p inside its text (r->p <= r->end).
 * POST: r->p at the end or at a byte that is no JSON white space. */
static void ws(rd *r)
{
    OMXC_PRE(r && r->p <= r->end);
    while (r->p < r->end && (*r->p == ' ' || *r->p == '\t' || *r->p == '\n' || *r->p == '\r'))
        r->p++;
    OMXC_POST(r->p == r->end || (*r->p != ' ' && *r->p != '\t' && *r->p != '\n' && *r->p != '\r'));
}

/** A new value.
 * PRE: t a PJ_* kind.
 * POST: an empty value of kind t (no string, no item), or NULL out of memory. */
static pj *mk(int t)
{
    pj *v;
    OMXC_PRE(t >= PJ_NULL && t <= PJ_OBJ);
    v = calloc(1, sizeof *v);
    if (v) v->t = t;
    OMXC_POST(!v || (v->t == t && v->n == 0 && !v->s));
    return v;
}

/* PRE and POST: pqdb_json.h. */
void pj_free(pj *v)
{
    if (!v)
        return;
    OMXC_PRE(v->n <= v->cap);
    for (size_t k = 0; k < v->n; k++) {
        pj_free(v->v[k]);
        if (v->keys) free(v->keys[k]);
    }
    free(v->v);
    free(v->keys);
    free(v->s);
    free(v);
}

/** Append a value.
 * PRE: o an array or an object; key (klen bytes) given for an object, NULL for an array; v a value.
 * POST: 0 and v appended (the key copied); -1 out of memory (v not taken). */
static int push(pj *o, const char *key, size_t klen, pj *v)
{
    OMXC_PRE(o && (o->t == PJ_ARR || (o->t == PJ_OBJ && key)) && v);
    if (o->n == o->cap) {
        size_t cap = o->cap ? o->cap * 2 : 8;
        pj **nv = realloc(o->v, cap * sizeof *nv);
        if (!nv) return -1;
        o->v = nv;
        if (o->t == PJ_OBJ) {
            char **nk = realloc(o->keys, cap * sizeof *nk);
            if (!nk) return -1;
            o->keys = nk;
        }
        o->cap = cap;
    }
    if (o->t == PJ_OBJ) {
        char *k = malloc(klen + 1);
        if (!k) return -1;
        memcpy(k, key, klen);
        k[klen] = 0;
        o->keys[o->n] = k;
    }
    o->v[o->n++] = v;
    OMXC_POST(o->n <= o->cap && o->v[o->n - 1] == v);
    return 0;
}

/** Write a code point as UTF-8.
 * PRE: out has room for 4 bytes at *at; cp a code point (at most 0x10FFFF).
 * POST: its 1 to 4 bytes at out + *at, *at past them. */
static void put_utf8(char *out, size_t *at, unsigned long cp)
{
    size_t was;
    OMXC_PRE(out && at && cp <= 0x10FFFF);
    was = *at;
    if (cp < 0x80) out[(*at)++] = (char)cp;
    else if (cp < 0x800) { out[(*at)++] = (char)(0xC0 | (cp >> 6)); out[(*at)++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) {
        out[(*at)++] = (char)(0xE0 | (cp >> 12)); out[(*at)++] = (char)(0x80 | ((cp >> 6) & 0x3F));
        out[(*at)++] = (char)(0x80 | (cp & 0x3F));
    } else {
        out[(*at)++] = (char)(0xF0 | (cp >> 18)); out[(*at)++] = (char)(0x80 | ((cp >> 12) & 0x3F));
        out[(*at)++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[(*at)++] = (char)(0x80 | (cp & 0x3F));
    }
    OMXC_POST(*at > was && *at - was <= 4);
}

/** Four hex digits.
 * PRE: p holds 4 bytes; out given.
 * POST: 0 and *out their value (at most 0xFFFF); -1 when one is no hex digit, *out unchanged. */
static int hex4(const char *p, unsigned long *out)
{
    unsigned long v = 0;
    OMXC_PRE(p && out);
    for (int k = 0; k < 4; k++) {
        char c = p[k];
        v <<= 4;
        if (c >= '0' && c <= '9') v |= (unsigned long)(c - '0');
        else if (c >= 'a' && c <= 'f') v |= (unsigned long)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') v |= (unsigned long)(c - 'A' + 10);
        else return -1;
    }
    *out = v;
    OMXC_POST(*out <= 0xFFFF);
    return 0;
}

/** A string.
 * PRE: r a reader at a '"'; out and len given.
 * POST: 0, the string's UTF-8 in *out (malloc'd, NUL-terminated), its length in *len, r->p past the closing quote; or
 * -1 (bad). */
static int str(rd *r, char **out, size_t *len)
{
    const char *q;
    size_t at = 0;
    char *b;
    OMXC_PRE(r && r->p < r->end && *r->p == '"' && out && len);
    q = ++r->p;
    while (q < r->end && *q != '"') {   /* a bound: the decoded text is never longer than the escaped one */
        if (*q == '\\') q++;
        q++;
    }
    b = malloc((size_t)(q - r->p) + 8);
    if (!b) return bad(r, "out of memory");
    while (1) {
        unsigned char c;
        if (r->p >= r->end) { free(b); return bad(r, "Unterminated string"); }
        c = (unsigned char)*r->p;
        if (c == '"') { r->p++; break; }
        if (c < 0x20) { free(b); return bad(r, "Invalid control character"); }
        if (c != '\\') { b[at++] = (char)c; r->p++; continue; }
        if (++r->p >= r->end) { free(b); return bad(r, "Unterminated string"); }
        switch (*r->p) {
        case '"': b[at++] = '"'; break;
        case '\\': b[at++] = '\\'; break;
        case '/': b[at++] = '/'; break;
        case 'b': b[at++] = '\b'; break;
        case 'f': b[at++] = '\f'; break;
        case 'n': b[at++] = '\n'; break;
        case 'r': b[at++] = '\r'; break;
        case 't': b[at++] = '\t'; break;
        case 'u': {
            unsigned long cp, lo;
            if (r->end - r->p < 5 || hex4(r->p + 1, &cp) != 0) { free(b); return bad(r, "Invalid \\uXXXX escape"); }
            r->p += 4;
            if (cp >= 0xD800 && cp <= 0xDBFF && r->end - r->p >= 7 && r->p[1] == '\\' && r->p[2] == 'u' &&
                hex4(r->p + 3, &lo) == 0 && lo >= 0xDC00 && lo <= 0xDFFF) {
                cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
                r->p += 6;
            } else if (cp >= 0xD800 && cp <= 0xDFFF) {
                /* a lone surrogate: Python reads it, and its writer cannot store it; nor can this one */
                free(b);
                return bad(r, "a lone surrogate");
            }
            put_utf8(b, &at, cp);
            break;
        }
        default:
            free(b);
            return bad(r, "Invalid \\escape");
        }
        r->p++;
    }
    b[at] = 0;
    *out = b;
    *len = at;
    OMXC_POST(*out && (*out)[*len] == 0 && r->p[-1] == '"');
    return 0;
}

static locale_t c_loc;

/** A number (and Infinity, -Infinity).
 * PRE: r a reader inside its text; out given.
 * POST: 0, *out a PJ_INT (it fits 64 bits) or a PJ_REAL, r->p past the number; or -1 (bad). */
static int num(rd *r, pj **out)
{
    const char *s, *q;
    int real = 0;
    char tmp[400];
    pj *v;
    OMXC_PRE(r && r->p < r->end && out);
    s = q = r->p;
    if (q < r->end && *q == '-') q++;
    if (r->end - q >= 8 && strncmp(q, "Infinity", 8) == 0) {
        r->p = q + 8;
        if (!(v = mk(PJ_REAL))) return bad(r, "out of memory");
        v->d = *s == '-' ? -INFINITY : INFINITY;
        *out = v;
        return 0;
    }
    if (q >= r->end || *q < '0' || *q > '9') return bad(r, "Expecting value");
    if (*q == '0') q++;
    else while (q < r->end && *q >= '0' && *q <= '9') q++;
    if (q < r->end && *q == '.' && q + 1 < r->end && q[1] >= '0' && q[1] <= '9') {
        real = 1;
        q++;
        while (q < r->end && *q >= '0' && *q <= '9') q++;
    }
    if (q < r->end && (*q == 'e' || *q == 'E')) {
        const char *e = q + 1;
        if (e < r->end && (*e == '+' || *e == '-')) e++;
        if (e < r->end && *e >= '0' && *e <= '9') {
            real = 1;
            q = e;
            while (q < r->end && *q >= '0' && *q <= '9') q++;
        }
    }
    if ((size_t)(q - s) >= sizeof tmp) return bad(r, "a number too long");
    memcpy(tmp, s, (size_t)(q - s));
    tmp[q - s] = 0;
    r->p = q;
    if (!(v = mk(real ? PJ_REAL : PJ_INT))) return bad(r, "out of memory");
    errno = 0;
    if (real) {
        if (!c_loc) c_loc = newlocale(LC_ALL_MASK, "C", (locale_t)0);
        v->d = c_loc ? strtod_l(tmp, NULL, c_loc) : strtod(tmp, NULL);   /* correctly rounded, as Python's float() */
    } else {
        v->i = strtoll(tmp, NULL, 10);
        if (errno == ERANGE) { free(v); return bad(r, "an integer outside 64 bits"); }
    }
    *out = v;
    OMXC_POST((v->t == PJ_INT || v->t == PJ_REAL) && r->p > s);
    return 0;
}

/** A value (see the definition). */
static int value(rd *r, pj **out);

/** An object.
 * PRE: r a reader at a '{'; out given.
 * POST: 0, *out a PJ_OBJ, r->p past its '}'; or -1 (bad), nothing allocated left. */
static int obj(rd *r, pj **out)
{
    pj *o;
    OMXC_PRE(r && r->p < r->end && *r->p == '{' && out);
    o = mk(PJ_OBJ);
    if (!o) return bad(r, "out of memory");
    r->p++;
    ws(r);
    if (r->p < r->end && *r->p == '}') { r->p++; *out = o; return 0; }
    while (1) {
        char *k;
        size_t kl;
        pj *v;
        size_t at;
        ws(r);
        if (r->p >= r->end || *r->p != '"') { pj_free(o); return bad(r, "Expecting property name enclosed in double quotes"); }
        if (str(r, &k, &kl) != 0) { pj_free(o); return -1; }
        ws(r);
        if (r->p >= r->end || *r->p != ':') { free(k); pj_free(o); return bad(r, "Expecting ':' delimiter"); }
        r->p++;
        if (value(r, &v) != 0) { free(k); pj_free(o); return -1; }
        for (at = 0; at < o->n && strcmp(o->keys[at], k) != 0; at++) {}
        if (at < o->n) { pj_free(o->v[at]); o->v[at] = v; }   /* a key given twice: the last value, the first place */
        else if (push(o, k, kl, v) != 0) { free(k); pj_free(v); pj_free(o); return bad(r, "out of memory"); }
        free(k);
        ws(r);
        if (r->p < r->end && *r->p == ',') { r->p++; continue; }
        if (r->p < r->end && *r->p == '}') { r->p++; break; }
        pj_free(o);
        return bad(r, "Expecting ',' delimiter");
    }
    *out = o;
    OMXC_POST(o->t == PJ_OBJ && r->p[-1] == '}');
    return 0;
}

/** An array.
 * PRE: r a reader at a '['; out given.
 * POST: 0, *out a PJ_ARR, r->p past its ']'; or -1 (bad), nothing allocated left. */
static int arr(rd *r, pj **out)
{
    pj *a;
    OMXC_PRE(r && r->p < r->end && *r->p == '[' && out);
    a = mk(PJ_ARR);
    if (!a) return bad(r, "out of memory");
    r->p++;
    ws(r);
    if (r->p < r->end && *r->p == ']') { r->p++; *out = a; return 0; }
    while (1) {
        pj *v;
        if (value(r, &v) != 0) { pj_free(a); return -1; }
        if (push(a, NULL, 0, v) != 0) { pj_free(v); pj_free(a); return bad(r, "out of memory"); }
        ws(r);
        if (r->p < r->end && *r->p == ',') { r->p++; continue; }
        if (r->p < r->end && *r->p == ']') { r->p++; break; }
        pj_free(a);
        return bad(r, "Expecting ',' delimiter");
    }
    *out = a;
    OMXC_POST(a->t == PJ_ARR && r->p[-1] == ']');
    return 0;
}

/** A literal: true, false, null or NaN.
 * PRE: r a reader; w the literal's text; t its kind; out given.
 * POST: 0, *out a value of kind t (NaN for PJ_REAL), r->p past the text; or -1 (bad). */
static int lit(rd *r, const char *w, int t, pj **out)
{
    size_t l;
    OMXC_PRE(r && w && *w && out && (t == PJ_TRUE || t == PJ_FALSE || t == PJ_NULL || t == PJ_REAL));
    l = strlen(w);
    if ((size_t)(r->end - r->p) < l || strncmp(r->p, w, l) != 0)
        return bad(r, "Expecting value");
    r->p += l;
    if (!(*out = mk(t))) return bad(r, "out of memory");
    if (t == PJ_REAL) (*out)->d = NAN;
    OMXC_POST((*out)->t == t);
    return 0;
}

/** A value, at most DEPTH_MAX deep.
 * PRE: r a reader, r->depth 0 to DEPTH_MAX; out given.
 * POST: 0 and *out the value, r->p past it; or -1 (bad). r->depth as it was. */
static int value(rd *r, pj **out)
{
    int st, depth;
    OMXC_PRE(r && out && r->depth >= 0 && r->depth <= DEPTH_MAX);
    depth = r->depth;
    ws(r);
    if (r->p >= r->end) return bad(r, "Expecting value");
    if (r->depth + 1 > DEPTH_MAX) return bad(r, "nested too deep");
    r->depth++;
    switch (*r->p) {
    case '{': st = obj(r, out); break;
    case '[': st = arr(r, out); break;
    case '"': {
        pj *v = mk(PJ_STR);
        if (!v) return bad(r, "out of memory");
        if ((st = str(r, &v->s, &v->slen)) != 0) free(v);
        else *out = v;
        break;
    }
    case 't': st = lit(r, "true", PJ_TRUE, out); break;
    case 'f': st = lit(r, "false", PJ_FALSE, out); break;
    case 'n': st = lit(r, "null", PJ_NULL, out); break;
    case 'N': st = lit(r, "NaN", PJ_REAL, out); break;
    default: st = num(r, out); break;
    }
    r->depth--;
    OMXC_POST(r->depth == depth && (st != 0 || *out));
    return st;
}

/* PRE and POST: pqdb_json.h. */
int pj_parse(const char *text, size_t len, pj **out, char *why, size_t why_n)
{
    rd r = { text, text + len, text, why, why_n, 0 };
    pj *v = NULL;
    OMXC_PRE(out != NULL);
    *out = NULL;
    if (!text) { if (why && why_n) snprintf(why, why_n, "no text"); return -1; }
    if (value(&r, &v) != 0)
        return -1;
    ws(&r);
    if (r.p != r.end) { pj_free(v); return bad(&r, "Extra data"); }
    *out = v;
    OMXC_POST(*out && r.p == r.end);
    return 0;
}

/* PRE and POST: pqdb_json.h. */
pj *pj_get(const pj *o, const char *k)
{
    pj *v = NULL;
    OMXC_PRE(k != NULL);
    if (!o || o->t != PJ_OBJ) return NULL;
    for (size_t i = 0; i < o->n && !v; i++)
        if (strcmp(o->keys[i], k) == 0) v = o->v[i];
    OMXC_POST(!v || o->n > 0);
    return v;
}

/* PRE and POST: pqdb_json.h. */
int pj_set(pj *o, const char *k, pj *v)
{
    int rc;
    OMXC_PRE(o && o->t == PJ_OBJ && k && v);
    for (size_t i = 0; i < o->n; i++)
        if (strcmp(o->keys[i], k) == 0) { pj_free(o->v[i]); o->v[i] = v; return 0; }
    rc = push(o, k, strlen(k), v);
    OMXC_POST(rc != 0 || pj_get(o, k) == v);
    return rc;
}

/* PRE and POST: pqdb_json.h. */
void pj_del(pj *o, const char *k)
{
    OMXC_PRE(o && o->t == PJ_OBJ && k);
    for (size_t i = 0; i < o->n; i++)
        if (strcmp(o->keys[i], k) == 0) {
            pj_free(o->v[i]);
            free(o->keys[i]);
            memmove(o->v + i, o->v + i + 1, (o->n - i - 1) * sizeof *o->v);
            memmove(o->keys + i, o->keys + i + 1, (o->n - i - 1) * sizeof *o->keys);
            o->n--;
            break;
        }
    OMXC_POST(pj_get(o, k) == NULL);
}

/* PRE and POST: pqdb_json.h. */
pj *pj_copy(const pj *v)
{
    pj *c;
    if (!v || !(c = mk(v->t))) return NULL;
    c->i = v->i; c->d = v->d;
    if (v->s) {
        if (!(c->s = malloc(v->slen + 1))) { free(c); return NULL; }
        memcpy(c->s, v->s, v->slen + 1);
        c->slen = v->slen;
    }
    for (size_t k = 0; k < v->n; k++) {
        pj *e = pj_copy(v->v[k]);
        if (!e || push(c, v->keys ? v->keys[k] : NULL, v->keys ? strlen(v->keys[k]) : 0, e) != 0) {
            pj_free(e);
            pj_free(c);
            return NULL;
        }
    }
    OMXC_POST(c->t == v->t && c->n == v->n && c->slen == v->slen);
    return c;
}

/* PRE and POST: pqdb_json.h. */
int pj_equal(const pj *a, const pj *b)
{
    int an, bn, eq;
    OMXC_PRE(!a || (a->t >= PJ_NULL && a->t <= PJ_OBJ));
    if (!a || !b) return a == b;
    an = a->t == PJ_INT || a->t == PJ_REAL || a->t == PJ_TRUE || a->t == PJ_FALSE;
    bn = b->t == PJ_INT || b->t == PJ_REAL || b->t == PJ_TRUE || b->t == PJ_FALSE;
    if (an && bn) {   /* Python: True == 1, 1 == 1.0 */
        double x = a->t == PJ_REAL ? a->d : a->t == PJ_INT ? (double)a->i : a->t == PJ_TRUE;
        double y = b->t == PJ_REAL ? b->d : b->t == PJ_INT ? (double)b->i : b->t == PJ_TRUE;
        eq = a->t == PJ_INT && b->t == PJ_INT ? a->i == b->i : x == y;
    } else if (a->t != b->t) eq = 0;
    else if (a->t == PJ_STR) eq = a->slen == b->slen && memcmp(a->s, b->s, a->slen) == 0;
    else if (a->t == PJ_NULL) eq = 1;
    else {
        eq = a->n == b->n;
        for (size_t k = 0; eq && k < a->n; k++)
            eq = a->t == PJ_ARR ? pj_equal(a->v[k], b->v[k]) : pj_equal(a->v[k], pj_get(b, a->keys[k]));
    }
    OMXC_POST(eq == 0 || eq == 1);
    return eq;
}

/** The text of a value, from *at on.
 * PRE: v a value; out holds n bytes, n >= 1, NUL-terminated at *at when *at < n.
 * POST: the text appended while it fits; out NUL-terminated inside n; *at the length the text would have. */
static void dump(const pj *v, char *out, size_t n, size_t *at)
{
    OMXC_PRE(v && out && n >= 1 && at);
#define PUT(...) do { if (*at < n) *at += (size_t)snprintf(out + *at, n - *at, __VA_ARGS__); } while (0)
    switch (v->t) {
    case PJ_NULL: PUT("null"); break;
    case PJ_TRUE: PUT("true"); break;
    case PJ_FALSE: PUT("false"); break;
    case PJ_INT: PUT("%lld", v->i); break;
    case PJ_REAL: PUT("%.17g", v->d); break;
    case PJ_STR: PUT("\"%s\"", v->s); break;
    case PJ_ARR:
        PUT("[");
        for (size_t k = 0; k < v->n; k++) { if (k) PUT(", "); dump(v->v[k], out, n, at); }
        PUT("]");
        break;
    default:
        PUT("{");
        for (size_t k = 0; k < v->n; k++) { PUT("%s\"%s\": ", k ? ", " : "", v->keys[k]); dump(v->v[k], out, n, at); }
        PUT("}");
    }
#undef PUT
    OMXC_POST(memchr(out, 0, n) != NULL);
}

/* PRE and POST: pqdb_json.h. */
void pj_dump(const pj *v, char *out, size_t n)
{
    size_t at = 0;
    OMXC_PRE(out || n == 0);
    if (!n) return;
    out[0] = 0;
    if (v) dump(v, out, n, &at);
    OMXC_POST(memchr(out, 0, n) != NULL);
}
