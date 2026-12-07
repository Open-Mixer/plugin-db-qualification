/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/* The JSON reader of the writer (internal; the library exports pqdb_* only): a record's text to a tree of values, read
 * as Python's json.loads reads it, so the C writer and plugin-qualification-db-write see the same document. Never called
 * from a real-time path. */
#ifndef PQDB_JSON_H
#define PQDB_JSON_H
#include <stddef.h>

enum { PJ_NULL, PJ_FALSE, PJ_TRUE, PJ_INT, PJ_REAL, PJ_STR, PJ_ARR, PJ_OBJ };

typedef struct pj pj;
struct pj {
    int t;
    long long i;        /* PJ_INT */
    double d;           /* PJ_REAL */
    char *s;            /* PJ_STR: UTF-8, NUL-terminated; slen bytes (a \u0000 inside is kept, and counted) */
    size_t slen;
    size_t n, cap;      /* PJ_ARR, PJ_OBJ: n values */
    char **keys;        /* PJ_OBJ: the keys, in the order of the document (a key given twice keeps its first place) */
    pj **v;
};

/* Pre: text holds len bytes. Post: 0 and *out the document (pj_free frees it); or -1, *out NULL and why naming the
 * byte where reading stopped. Read as Python's json.loads: NaN, Infinity and -Infinity are numbers; a key given twice
 * keeps the last value in the first place; an integer is a PJ_INT when it fits 64 bits (else refused); a raw control
 * character inside a string is refused. */
int pj_parse(const char *text, size_t len, pj **out, char *why, size_t why_n);
void pj_free(pj *v);

/* Pre: o a PJ_OBJ or NULL. Post: the value of key k, or NULL. */
pj *pj_get(const pj *o, const char *k);
/* Pre: o a PJ_OBJ, v owned by the caller. Post: o[k] = v (the old value freed; a new key goes last), 0; -1 out of memory
 * (v not taken). */
int pj_set(pj *o, const char *k, pj *v);
/* Pre: o a PJ_OBJ. Post: the key gone (its value freed), the others in their order. */
void pj_del(pj *o, const char *k);
/* Post: a deep copy of v, or NULL out of memory. */
pj *pj_copy(const pj *v);
/* Post: 1 when a and b are equal values (Python ==: 1 == 1.0, an object's order ignored), else 0. */
int pj_equal(const pj *a, const pj *b);
/* Post: v as Python's json.dumps writes it (for a refusal's message), truncated to n. */
void pj_dump(const pj *v, char *out, size_t n);
#endif
