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

/** Read a document. Read as Python's json.loads: NaN, Infinity and -Infinity are numbers; a key given twice keeps the
 * last value in the first place; an integer is a PJ_INT when it fits 64 bits (else refused); a raw control character
 * inside a string is refused.
 * PRE: out given; text holds len bytes, or is NULL (refused: "no text"); why NULL or why_n bytes.
 * POST: 0 and *out the document (pj_free frees it); or -1, *out NULL and why naming the byte where reading stopped. */
int pj_parse(const char *text, size_t len, pj **out, char *why, size_t why_n);
/** Free a value and everything it holds.
 * PRE: v NULL (a no-op) or a value of pj_parse or pj_copy, its count inside its capacity.
 * POST: none observable: v and every value, key and string under it are freed. */
void pj_free(pj *v);

/** A key's value.
 * PRE: k a key; o a PJ_OBJ, or NULL or another value (no key: NULL).
 * POST: the value of key k, or NULL. */
pj *pj_get(const pj *o, const char *k);
/** Set a key, as a dict's item.
 * PRE: o a PJ_OBJ; k a key; v a value owned by the caller.
 * POST: 0 and o[k] = v (the old value freed; a new key goes last); -1 out of memory (v not taken). */
int pj_set(pj *o, const char *k, pj *v);
/** Remove a key.
 * PRE: o a PJ_OBJ; k a key.
 * POST: the key gone (its value freed), the others in their order. */
void pj_del(pj *o, const char *k);
/** A deep copy.
 * PRE: none: v a value or NULL.
 * POST: a deep copy of v (same kind, same count), or NULL for NULL and out of memory. */
pj *pj_copy(const pj *v);
/** Python's ==.
 * PRE: none: a and b values or NULL.
 * POST: 1 when a and b are equal values (Python ==: 1 == 1.0, an object's order ignored), else 0. */
int pj_equal(const pj *a, const pj *b);
/** A value as text, for a refusal's message.
 * PRE: out holds n bytes (n 0: nothing is written); v a value or NULL ("").
 * POST: when n >= 1, out v as Python's json.dumps writes it, NUL-terminated and truncated inside n. */
void pj_dump(const pj *v, char *out, size_t n);
#endif
