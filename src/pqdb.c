/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/* The qualification store's reader (this repository's qualification store spec, sections 2, 3, 4 and 6).
 * It reads no environment variable: the command and the tests do. Never called from a real-time path. */
#define _GNU_SOURCE
#include <plugin-qualification-db/pqdb.h>
#include "pqdb_record.h"
#include "pqdb_sql.h"   /* PQDB_DDL and the migrations, generated from schema/ by the Makefile */
#include "pqdb_words.h" /* PQDB_WORD_COLUMNS, generated from schema/word-columns.tsv by the Makefile */
#include "pqdb_record_map.h" /* PQ_RECORD, rendered from tools/qualification_db.py's RECORD (committed) */
#include "pqdb_json.h"

#include <omxcontract/omx_check.h>   /* OMXC_PRE, OMXC_POST: the checked conditions (omx-contract >= 0.28.0) */
#include <omxcontract/omx_domain.h>
#include <sqlite3.h>
#include <plugin-db/pin.h>   /* the digest of a file, elf-load/1 and file/1: the rehash of 3 to 4 */

#include <ctype.h>
#include <dirent.h>
#include <fcntl.h>
#include <errno.h>
#include <fnmatch.h>
#include <math.h>
#include <pwd.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#define BASE_PATH "/usr/share/omx/qualification/qualification.sqlite"
#define SYSTEM_PATH "/var/lib/omx/qualification/qualification.sqlite"
#define USER_SUFFIX "/.local/share/omx/qualification/qualification.sqlite"
#define BUSY_MS 250

/* the statuses: negative, named by pqdb_code(); a callback of pqdb_each returns a positive value of its own */
enum { S_OK = 0, S_UNREADABLE = -1, S_NOT_A_STORE = -2, S_SCHEMA_MISMATCH = -3, S_SCHEMA_OTHER = -4,
       S_DOMAIN_TOO_OLD = -5, S_WORD_UNKNOWN = -6, S_HOT_JOURNAL = -7, S_BUSY = -8, S_CONTRACT = -9, S_LAYER = -10,
       /* the writer's refusals (section 6.1), by the names its Python twin gives them */
       S_NO_FIGURES_REASON = -11, S_FILES_EMPTY = -12, S_FILES_UNORDERED = -13, S_FIELD_TYPE = -14,
       S_NOT_A_USER_LAYER = -15, S_SCHEMA_REFUSED = -16,
       /* the record's own refusals (section 3.5, 3.7), by the names its Python twin gives them */
       S_FIELD_UNMAPPED = -17, S_FIELD_ABSENT = -18, S_EMPTY_OBJECT = -19, S_ARRAY_EMPTY = -20, S_FILE_SCHEME = -21,
       S_PATH_ABSOLUTE = -22, S_FILES_DUPLICATE = -23, S_BINARY_NOT_IN_FILES = -24, S_KEY_NOT_THE_BINARY = -25,
       S_FILE_NAME = -26, S_FILE_UNREADABLE = -27,
       /* the build of a base (pqdb_put_base) */
       S_SET_ABSENT = -28, S_NOT_A_BASE = -29, S_LAST = S_NOT_A_BASE };
static const char *const CODES[] = {
    NULL, "qualification-db.unreadable", "qualification-db.not-a-store",
    "qualification-db.schema-mismatch", "qualification-db.schema-other", "qualification-db.domain-too-old",
    "qualification-db.word-unknown", "qualification-db.hot-journal", "qualification-db.busy", NULL,
    "qualification-db.layer-unknown", "qualification-db.no-figures-reason", "qualification-db.files-empty",
    "qualification-db.files-unordered", "qualification-db.field-type", "qualification-db.not-a-user-layer",
    "qualification-db.schema-refused", "qualification-db.field-unmapped", "qualification-db.field-absent",
    "qualification-db.empty-object", "qualification-db.array-empty", "qualification-db.file-scheme-unknown",
    "qualification-db.path-absolute", "qualification-db.files-duplicate", "qualification-db.binary-not-in-files",
    "qualification-db.key-not-the-binary", "qualification-db.file-name", "qualification-db.file-unreadable",
    "qualification-db.set-absent", "qualification-db.not-a-base" };

/* what a layer's file (or its -wal) was when the handle opened it, so pqdb_changed can tell it is another */
typedef struct { int present; dev_t dev; ino_t ino; off_t size; struct timespec mtime; } stamp;

struct pqdb {
    sqlite3 *base, *user;           /* base NULL: no base file, an empty base layer (pqdb_base_absent) */
    char *base_path, *user_path;    /* the layers' places, as opened; user NULL: no user layer asked for */
    stamp seen[4];                  /* base, base -wal, user, user -wal at the open */
    char groupable[16][96];         /* QUALIFICATION_GROUPABLE_CONDITIONAL_CODES of the installed qualification domain */
    int ngroupable;
    char verdict_rating[64], verdict_deciding[64], no_figures_reason[64];
    char msg[256];                  /* what the last refusal of pqdb_each said */
};

const char *pqdb_message(const pqdb *db)
{
    return db->msg[0] ? db->msg : NULL;
}

/** The name of a status (pqdb.h).
 * PRE: none: any int is a status or not one.
 * POST: NULL for 0, a positive value, a status below S_LAST and S_CONTRACT (the loader's own code is in the error's
 * code); otherwise the status's "qualification-db.<name>". */
const char *pqdb_code(int status)
{
    const char *code = status >= 0 || status < S_LAST ? NULL : CODES[-status];
    OMXC_POST(!code || strncmp(code, "qualification-db.", 17) == 0);
    return code;
}

static int fail(pqdb_error *err, int status, const char *fmt, ...)
{
    va_list ap;
    if (err) {
        err->code = pqdb_code(status);
        va_start(ap, fmt);
        vsnprintf(err->message, sizeof err->message, fmt, ap);
        va_end(ap);
    }
    return status;
}

/* the status of a SQLite failure, by its extended code */
static int status_of(sqlite3 *db)
{
    switch (sqlite3_extended_errcode(db)) {
    case SQLITE_READONLY_ROLLBACK: return S_HOT_JOURNAL;
    case SQLITE_BUSY: case SQLITE_BUSY_RECOVERY: case SQLITE_BUSY_SNAPSHOT: case SQLITE_LOCKED: return S_BUSY;
    default: return S_UNREADABLE;
    }
}
static int fail_sql(pqdb_error *err, sqlite3 *db, const char *path, const char *what)
{
    int st = status_of(db);
    if (st == S_HOT_JOURNAL)
        return fail(err, st, "%s: the layer has a hot journal (%s-journal): its writer stopped inside a transaction; "
                    "a read-only reader cannot roll it back, so nothing was changed", path, path);
    if (st == S_BUSY)
        return fail(err, st, "%s: locked by its writer for more than %d ms", path, BUSY_MS);
    return fail(err, st, "%s: %s: %s", path, what, sqlite3_errmsg(db));
}

static int exists(const char *path, int *err_no)
{
    struct stat st;
    if (stat(path, &st) == 0)
        return 1;
    *err_no = errno;
    return 0;
}

static char *uri_of(const char *path, const char *query)
{
    size_t n = strlen(path) * 3 + strlen(query) + 16;
    char *u = malloc(n), *o;
    if (!u)
        return NULL;
    o = u + sprintf(u, "file:");
    for (const char *p = path; *p; p++) {
        if (*p == '%' || *p == '?' || *p == '#')
            o += sprintf(o, "%%%02X", (unsigned char)*p);
        else
            *o++ = *p;
    }
    sprintf(o, "?%s", query);
    return u;
}

static int one_int(sqlite3 *db, const char *sql, int *val, int *got)
{
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, sql, -1, &st, NULL);
    if (rc != SQLITE_OK)
        return rc;
    rc = sqlite3_step(st);
    *got = rc == SQLITE_ROW;
    if (rc == SQLITE_ROW) { *val = sqlite3_column_int(st, 0); rc = SQLITE_OK; }
    else if (rc == SQLITE_DONE) rc = SQLITE_OK;
    sqlite3_finalize(st);
    return rc;
}

/* open one layer and read its user_version */
static int open_layer(const char *path, int user, sqlite3 **out, int *version, pqdb_error *err)
{
    char *uri = uri_of(path, user ? "mode=ro" : "mode=ro&immutable=1");
    sqlite3 *db = NULL;
    int rc, got, st;
    if (!uri)
        return fail(err, S_UNREADABLE, "%s: out of memory", path);
    rc = sqlite3_open_v2(uri, &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, NULL);
    free(uri);
    if (rc != SQLITE_OK) {
        st = fail(err, S_UNREADABLE, "%s: SQLite cannot open it: %s", path, db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return st;
    }
    sqlite3_extended_result_codes(db, 1);
    if (user)
        sqlite3_busy_timeout(db, BUSY_MS);
    rc = one_int(db, "PRAGMA user_version", version, &got);
    if (rc != SQLITE_OK) {
        st = fail_sql(err, db, path, "cannot read it");
        sqlite3_close(db);
        return st;
    }
    *out = db;
    return S_OK;
}

/* the layer's store_info: user_layer must be what the file's place says */
static int check_store(sqlite3 *db, const char *path, int want_user, pqdb_error *err)
{
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, "SELECT user_layer FROM store_info WHERE one = 1", -1, &st, NULL), have = -1;
    if (rc != SQLITE_OK) {
        if (status_of(db) != S_UNREADABLE)
            return fail_sql(err, db, path, "cannot read it");
        return fail(err, S_NOT_A_STORE, "%s: no store_info table: not a qualification store", path);
    }
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW)
        have = sqlite3_column_int(st, 0);
    sqlite3_finalize(st);
    if (rc != SQLITE_ROW && rc != SQLITE_DONE)
        return fail_sql(err, db, path, "cannot read store_info");
    if (have < 0)
        return fail(err, S_NOT_A_STORE, "%s: no store_info row: not a qualification store", path);
    if (have != want_user)
        return fail(err, S_NOT_A_STORE, "%s: it is a %s layer, opened as the %s", path, have ? "user" : "base",
                    want_user ? "user layer" : "base");
    return S_OK;
}

/* ---- the word check ---- */
typedef struct { omx_domain *d[16]; char name[16][64]; int n; } domains;

static omx_domain *domain_named(const domains *ds, const char *name)
{
    for (int i = 0; i < ds->n; i++)
        if (strcmp(ds->name[i], name) == 0)
            return ds->d[i];
    return NULL;
}
static void domains_close(domains *ds)
{
    for (int i = 0; i < ds->n; i++)
        omx_domain_close(ds->d[i]);
    ds->n = 0;
}

static int open_domains(sqlite3 *db, const char *path, const char *cdir, domains *ds, pqdb_error *err)
{
    sqlite3_stmt *st;
    int rc = sqlite3_prepare_v2(db, "SELECT domain, version FROM store_domain ORDER BY domain", -1, &st, NULL);
    if (rc != SQLITE_OK)
        return fail_sql(err, db, path, "cannot read store_domain");
    ds->n = 0;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *name = (const char *)sqlite3_column_text(st, 0), *ver = (const char *)sqlite3_column_text(st, 1);
        omx_domain_error e;
        int lrc;
        if (ds->n >= 16 || strlen(name) >= 64) {
            domains_close(ds); sqlite3_finalize(st);
            return fail(err, S_NOT_A_STORE, "%s: store_domain holds too many or too long domains", path);
        }
        lrc = cdir ? omx_domain_open_at(cdir, name, ver, &ds->d[ds->n], &e) : omx_domain_open(name, ver, &ds->d[ds->n], &e);
        if (lrc != 0) {
            int too_old = lrc == OMX_CONTRACT_CODE_PACKAGE_TOO_OLD;
            domains_close(ds); sqlite3_finalize(st);
            if (too_old)
                return fail(err, S_DOMAIN_TOO_OLD, "%s was checked against the domain %s at %s: %s", path, name, ver, e.message);
            if (err) {
                err->code = e.code;
                snprintf(err->message, sizeof err->message, "%s: %s", path, e.message);
            }
            return S_CONTRACT;
        }
        snprintf(ds->name[ds->n], 64, "%s", name);
        ds->n++;
    }
    sqlite3_finalize(st);
    if (rc != SQLITE_DONE) { domains_close(ds); return fail_sql(err, db, path, "cannot read store_domain"); }
    return S_OK;
}

typedef struct { omx_domain *d; char item[96]; } item_ref;
/* a column's items: the hosting pattern alone expands to every HOSTING_<group>_CODES item (19 today, section 3.4) */
#define MAX_ITEMS 64
typedef struct { item_ref it[MAX_ITEMS]; int n; } item_set;

static int in_items(const item_set *s, const char *word, const char *suffix)
{
    omx_domain_word_info wi;
    for (int i = 0; i < s->n; i++) {
        size_t l = strlen(s->it[i].item), m = suffix ? strlen(suffix) : 0;
        if (suffix && (l < m || strcmp(s->it[i].item + l - m, suffix) != 0))
            continue;
        if (omx_domain_word(s->it[i].d, s->it[i].item, word, &wi) == 0)
            return 1;
    }
    return 0;
}
static int has_item(const item_set *s, const char *suffix)
{
    for (int i = 0; i < s->n; i++) {
        size_t l = strlen(s->it[i].item), m = strlen(suffix);
        if (l >= m && strcmp(s->it[i].item + l - m, suffix) == 0)
            return 1;
    }
    return 0;
}
static int all_digits(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (!isdigit((unsigned char)*s))
            return 0;
    return 1;
}

/* An adapter code is `<host>.<kind>` or `<host>.<kind>-<parameter>` (section 3.4): the host a word of the host
 * profiles, the kind a word of the adapter code kinds, the parameter what the kind takes. */
static int adapter_code_ok(const item_set *s, const char *word)
{
    const char *dot = strchr(word, '.');
    char host[96];
    if (!dot || (size_t)(dot - word) >= sizeof host || !has_item(s, "ADAPTER_CODE_KINDS"))
        return 0;
    snprintf(host, sizeof host, "%.*s", (int)(dot - word), word);
    if (!in_items(s, host, "ADAPTER_HOSTS"))
        return 0;
    for (int i = 0; i < s->n; i++) {
        size_t l = strlen(s->it[i].item);
        int count;
        if (l < 18 || strcmp(s->it[i].item + l - 18, "ADAPTER_CODE_KINDS") != 0)
            continue;
        count = omx_domain_word_count(s->it[i].d, s->it[i].item);
        for (int k = 0; k < count; k++) {
            omx_domain_word_info wi;
            const char *rest = dot + 1;
            size_t kl;
            if (omx_domain_word_at(s->it[i].d, s->it[i].item, k, &wi) != 0)
                continue;
            kl = strlen(wi.word);
            if (strncmp(rest, wi.word, kl) != 0)
                continue;
            if (rest[kl] == 0)
                return strcmp(wi.word, "resp") != 0 && strcmp(wi.word, "exit") != 0 && strcmp(wi.word, "signal") != 0;
            if (rest[kl] != '-')
                continue;
            if (strcmp(wi.word, "resp") == 0 || strcmp(wi.word, "exit") == 0) {
                if (all_digits(rest + kl + 1))
                    return 1;
            } else if (strcmp(wi.word, "signal") == 0) {
                if (in_items(s, rest + kl + 1, "PROBE_SIGNALS"))
                    return 1;
            }
        }
    }
    return 0;
}

static int ident_ok(const char *s)
{
    if (!*s)
        return 0;
    for (; *s; s++)
        if (!isalnum((unsigned char)*s) && *s != '_')
            return 0;
    return 1;
}

/* the distinct words of one column, each looked up in the column's items */
static int check_column(sqlite3 *db, const char *path, const char *tbl, const char *col, const item_set *set, pqdb_error *err)
{
    sqlite3_stmt *words;
    char sql[300];
    int wrc, status = S_OK;
    snprintf(sql, sizeof sql, "SELECT DISTINCT %s FROM %s WHERE %s IS NOT NULL", col, tbl, col);
    if (sqlite3_prepare_v2(db, sql, -1, &words, NULL) != SQLITE_OK)
        return fail(err, S_NOT_A_STORE, "%s: word_check names %s.%s, which is no column of the store", path, tbl, col);
    while ((wrc = sqlite3_step(words)) == SQLITE_ROW) {
        const char *w = (const char *)sqlite3_column_text(words, 0);
        if (!in_items(set, w, NULL) && !adapter_code_ok(set, w)) {
            status = fail(err, S_WORD_UNKNOWN, "%s: %s.%s holds the word %s, which none of its items in the "
                          "installed domains holds", path, tbl, col, w);
            break;
        }
    }
    if (status == S_OK && wrc != SQLITE_DONE)
        status = fail_sql(err, db, path, "cannot read the words");
    sqlite3_finalize(words);
    return status;
}

static int check_words(sqlite3 *db, const char *path, const domains *ds, pqdb_error *err)
{
    sqlite3_stmt *wc;
    int rc = sqlite3_prepare_v2(db, "SELECT tbl, col, domain, item FROM word_check ORDER BY tbl, col, domain, item", -1, &wc, NULL);
    int pending = 0, status = S_OK;
    char tbl[64] = "", col[64] = "";
    item_set set;
    if (rc != SQLITE_OK)
        return fail_sql(err, db, path, "cannot read word_check");
    set.n = 0;
    for (;;) {
        const char *t = NULL, *c = NULL;
        rc = sqlite3_step(wc);
        if (rc == SQLITE_ROW) {
            t = (const char *)sqlite3_column_text(wc, 0);
            c = (const char *)sqlite3_column_text(wc, 1);
        } else if (rc != SQLITE_DONE) {
            status = fail_sql(err, db, path, "cannot read word_check");
            break;
        }
        if (pending && (rc == SQLITE_DONE || strcmp(t, tbl) != 0 || strcmp(c, col) != 0)) {
            status = check_column(db, path, tbl, col, &set, err);
            if (status != S_OK)
                break;
            set.n = 0;
            pending = 0;
        }
        if (rc == SQLITE_DONE)
            break;
        if (!ident_ok(t) || !ident_ok(c) || strlen(t) >= 64 || strlen(c) >= 64) {
            status = fail(err, S_NOT_A_STORE, "%s: word_check names a table or column that is no identifier", path);
            break;
        }
        {
            omx_domain *d = domain_named(ds, (const char *)sqlite3_column_text(wc, 2));
            if (!d) {
                status = fail(err, S_NOT_A_STORE, "%s: word_check names the domain %s, which store_domain does not list",
                              path, sqlite3_column_text(wc, 2));
                break;
            }
            if (set.n >= MAX_ITEMS) {
                status = fail(err, S_NOT_A_STORE, "%s: %s.%s has too many items", path, t, c);
                break;
            }
            snprintf(tbl, sizeof tbl, "%s", t);
            snprintf(col, sizeof col, "%s", c);
            set.it[set.n].d = d;
            snprintf(set.it[set.n].item, sizeof set.it[set.n].item, "%s", sqlite3_column_text(wc, 3));
            set.n++;
            pending = 1;
        }
    }
    sqlite3_finalize(wc);
    return status;
}

/* ---- the migration of a user layer (spec section 3.6) ---- */
#define MAX_TABLES 64

static int exec_sql(sqlite3 *db, const char *sql, const char *path, const char *what, pqdb_error *err)
{
    char *msg = NULL;
    if (sqlite3_exec(db, sql, NULL, NULL, &msg) == SQLITE_OK)
        return S_OK;
    int st = fail(err, S_SCHEMA_OTHER, "%s: %s: %s", path, what, msg ? msg : sqlite3_errmsg(db));
    sqlite3_free(msg);
    return st;
}
/* an exec of sqlite3_mprintf's string, freed */
static int exec_fmt(sqlite3 *db, const char *path, pqdb_error *err, const char *fmt, ...)
{
    va_list ap;
    char *sql;
    int st;
    va_start(ap, fmt);
    sql = sqlite3_vmprintf(fmt, ap);
    va_end(ap);
    if (!sql)
        return fail(err, S_UNREADABLE, "out of memory");
    st = exec_sql(db, sql, path, "the migration", err);
    sqlite3_free(sql);
    return st;
}

typedef struct { char name[MAX_TABLES][64]; int n; } names;
/* the first column of every row of a query, up to MAX_TABLES */
static int names_of(sqlite3 *db, const char *sql, names *out)
{
    sqlite3_stmt *st;
    int rc;
    out->n = 0;
    if (sqlite3_prepare_v2(db, sql, -1, &st, NULL) != SQLITE_OK)
        return -1;
    while ((rc = sqlite3_step(st)) == SQLITE_ROW && out->n < MAX_TABLES)
        snprintf(out->name[out->n++], 64, "%s", (const char *)sqlite3_column_text(st, 0));
    sqlite3_finalize(st);
    return rc == SQLITE_DONE || rc == SQLITE_ROW ? 0 : -1;
}
static int in_names(const names *n, const char *s)
{
    for (int i = 0; i < n->n; i++)
        if (strcmp(n->name[i], s) == 0)
            return 1;
    return 0;
}

/* ---- 3 to 4: the rehash of a record whose files are installed (spec section 3.8) ---- */

/* a pin's name of a file (percent-encoded where the name needs it, section 3.7) decoded into `out`; -1 when it does not fit
 * or holds a bad escape */
static int decode_name(const char *in, char *out, size_t size)
{
    size_t n = 0;
    for (; *in; in++) {
        int c = (unsigned char)*in;
        if (c == '%') {
            if (!isxdigit((unsigned char)in[1]) || !isxdigit((unsigned char)in[2]))
                return -1;
            c = (int)strtol((char[]){ in[1], in[2], 0 }, NULL, 16);
            in += 2;
        }
        if (n + 1 >= size)
            return -1;
        out[n++] = (char)c;
    }
    out[n] = '\0';
    return 0;
}

/* the digests one rehash has taken, by full path and scheme: an LV2 record's files are looked for in every bundle of the
 * search path, so one manifest.ttl would be hashed once per record of the layer (a base of 5,328 records took 9 s on a
 * desk); within one migration a file is taken as it was the first time it was read (#122) */
typedef struct { char *full; int whole, rc, elf; char hex[PHD_SHA256_HEX_LEN + 1]; } digest_seen;
typedef struct { digest_seen *slot; size_t cap, n; } digest_cache;

static uint64_t fnv(const char *s, int whole)
{
    uint64_t h = 1469598103934665603ULL ^ (uint64_t)whole;
    for (; *s; s++)
        h = (h ^ (unsigned char)*s) * 1099511628211ULL;
    return h;
}

/* the slot of `full` in `scheme`, an empty one where it would go; NULL when the table cannot grow */
static digest_seen *cache_slot(digest_cache *c, const char *full, int whole)
{
    if (c->n * 2 >= c->cap) {
        size_t cap = c->cap ? c->cap * 2 : 1024;
        digest_seen *slot = calloc(cap, sizeof *slot);
        if (!slot)
            return NULL;
        for (size_t i = 0; i < c->cap; i++)
            if (c->slot[i].full) {
                size_t k = fnv(c->slot[i].full, c->slot[i].whole) & (cap - 1);
                while (slot[k].full)
                    k = (k + 1) & (cap - 1);
                slot[k] = c->slot[i];
            }
        free(c->slot);
        c->slot = slot;
        c->cap = cap;
    }
    for (size_t k = fnv(full, whole) & (c->cap - 1);; k = (k + 1) & (c->cap - 1))
        if (!c->slot[k].full || (c->slot[k].whole == whole && !strcmp(c->slot[k].full, full)))
            return &c->slot[k];
}

static void cache_free(digest_cache *c)
{
    for (size_t i = 0; i < c->cap; i++)
        free(c->slot[i].full);
    free(c->slot);
    memset(c, 0, sizeof *c);
}

/* the digest of `root`/`name` in `scheme` (PHD_PIN_FILE_SCHEME_ELF_LOAD: the file's own, phd_pin_fd_digest; FILE: all its
 * bytes), and whether it is an ELF file; -1 when it is no regular file or cannot be read. Each file once per `cache` */
static int digest_at(digest_cache *cache, const char *root, const char *name, int whole, char hex[PHD_SHA256_HEX_LEN + 1],
                     int *elf)
{
    char rel[4096], full[8400];
    struct stat st;
    digest_seen *seen;
    int fd, rc = -1;
    if (decode_name(name, rel, sizeof rel) != 0 || snprintf(full, sizeof full, "%s/%s", root, rel) >= (int)sizeof full)
        return -1;
    seen = cache ? cache_slot(cache, full, whole) : NULL;
    if (seen && seen->full) {
        memcpy(hex, seen->hex, PHD_SHA256_HEX_LEN + 1);
        *elf = seen->elf;
        return seen->rc;
    }
    hex[0] = '\0';
    *elf = 0;
    if ((fd = open(full, O_RDONLY | O_CLOEXEC)) >= 0) {
        if (fstat(fd, &st) == 0 && S_ISREG(st.st_mode)) {
            *elf = phd_pin_fd_is_elf(fd) == 1;
            rc = whole ? phd_pin_fd_digest_file(fd, hex) : phd_pin_fd_digest(fd, hex);
        }
        close(fd);
    }
    if (seen && (seen->full = strdup(full))) {
        seen->whole = whole;
        seen->rc = rc;
        seen->elf = *elf;
        memcpy(seen->hex, hex, PHD_SHA256_HEX_LEN + 1);
        cache->n++;
    }
    return rc;
}

/* the search path of a format, as plugin-qualify-sync searches it (section 3.8): the caller's CLAP or LV2 path
 * (pqdb_open_at_search), else the defaults, a leading ~ the caller's home, else getpwuid(geteuid())'s; into `dirs`,
 * ':'-separated. No environment: the command reads it and passes it */
static void search_path(const pqdb_search *search, const char *format, char *dirs, size_t size)
{
    const char *home = search ? search->home : NULL;
    const char *env = search ? (strcmp(format, "clap") ? search->lv2_path : search->clap_path) : NULL;
    const char *def = strcmp(format, "clap") ? "~/.lv2:/usr/local/lib/lv2:/usr/lib/lv2:/usr/lib64/lv2"
                                             : "~/.clap:/usr/lib/clap:/usr/lib64/clap:/usr/local/lib/clap";
    if (!home || !*home) {
        struct passwd *pw = getpwuid(geteuid());
        home = pw && pw->pw_dir && *pw->pw_dir ? pw->pw_dir : NULL;
    }
    const char *p = env && *env ? env : def;
    size_t n = 0;
    for (; *p && n + 1 < size; p++) {
        if (*p == '~' && (p == (env && *env ? env : def) || p[-1] == ':') && home) {
            n += (size_t)snprintf(dirs + n, size - n, "%s", home);
            if (n >= size) n = size - 1;
            continue;
        }
        dirs[n++] = *p;
    }
    dirs[n] = '\0';
}

typedef struct { int n; char path[64][1024]; char sha[64][PHD_SHA256_HEX_LEN + 1]; } file_list;

/* whether every file of `fl` is under `root` and its whole digest is the stored one */
static int holds_all(digest_cache *cache, const char *root, const file_list *fl)
{
    for (int i = 0; i < fl->n; i++) {
        char hex[PHD_SHA256_HEX_LEN + 1];
        int elf = 0;
        if (digest_at(cache, root, fl->path[i], 1, hex, &elf) != 0 || strcmp(hex, fl->sha[i]))
            return 0;
    }
    return 1;
}

static int by_name(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* the installed root of a record's files: for a .clap the first directory of the search path holding `binary`, for an
 * LV2 plugin the first bundle of it (its bundles in byte order of their names) holding every file of `fl`; and those
 * files the very ones (every whole digest the stored one). 1 with the root in `out`, 0 when none */
static int installed_root(digest_cache *cache, const pqdb_search *search, const char *format, const char *binary, const file_list *fl, char *out, size_t size)
{
    char dirs[8192], *save = NULL, *dir;
    search_path(search, format, dirs, sizeof dirs);
    for (dir = strtok_r(dirs, ":", &save); dir; dir = strtok_r(NULL, ":", &save)) {
        if (!strcmp(format, "clap")) {
            char hex[PHD_SHA256_HEX_LEN + 1];
            int elf = 0;
            if (digest_at(cache, dir, binary, 1, hex, &elf) == 0 && holds_all(cache, dir, fl))
                return snprintf(out, size, "%s", dir) < (int)size;
            continue;
        }
        DIR *d = opendir(dir);
        struct dirent *e;
        char **names = NULL;
        int n = 0, found = 0;
        if (!d)
            continue;
        while ((e = readdir(d))) {
            char **more;
            if (e->d_name[0] == '.' || !(more = realloc(names, (size_t)(n + 1) * sizeof *names)))
                continue;
            names = more;
            if ((names[n] = strdup(e->d_name)))
                n++;
        }
        closedir(d);
        qsort(names, (size_t)n, sizeof *names, by_name);
        for (int i = 0; i < n && !found; i++) {
            char bundle[8400];
            if (snprintf(bundle, sizeof bundle, "%s/%s", dir, names[i]) < (int)sizeof bundle && holds_all(cache, bundle, fl))
                found = snprintf(out, size, "%s", bundle) < (int)size;
        }
        for (int i = 0; i < n; i++)
            free(names[i]);
        free(names);
        if (found)
            return 1;
    }
    return 0;
}

/* every record of the v1_ tables whose files are installed and are the ones it was measured on: each ELF entry's
 * sha256 its elf-load/1 digest and its scheme elf-load/1, the key the binary entry's new digest; every other record kept
 * file/1, as the step left it. The counts on stderr. Runs inside the migration's transaction */
static int rehash(sqlite3 *db, const char *path, const pqdb_search *search, pqdb_error *err)
{
    sqlite3_stmt *rs = NULL, *fs = NULL;
    int st = S_OK, rehashed = 0, kept = 0;
    digest_cache cache = { NULL, 0, 0 };
    if (sqlite3_prepare_v2(db, "SELECT r.record_id, r.plugin_id, r.binary_path, p.format, p.uri FROM v1_record r "
                               "JOIN v1_plugin p ON p.plugin_id = r.plugin_id ORDER BY r.record_id", -1, &rs, NULL) != SQLITE_OK ||
        sqlite3_prepare_v2(db, "SELECT path, sha256 FROM v1_record_file WHERE record_id = ?1 AND scheme = 'file/1' ORDER BY ord",
                           -1, &fs, NULL) != SQLITE_OK) {
        st = fail_sql(err, db, path, "cannot read its records to rehash them");
        goto out;
    }
    while (st == S_OK && sqlite3_step(rs) == SQLITE_ROW) {
        sqlite3_int64 rid = sqlite3_column_int64(rs, 0), pid = sqlite3_column_int64(rs, 1);
        const char *binary = (const char *)sqlite3_column_text(rs, 2), *format = (const char *)sqlite3_column_text(rs, 3);
        char uri[2048], root[8400], key[PHD_SHA256_HEX_LEN + 1] = "";
        file_list *fl = calloc(1, sizeof *fl);   /* 70 KB: never on the stack of a caller's thread */
        if (!fl) {
            st = fail(err, S_UNREADABLE, "%s: out of memory", path);
            break;
        }
        snprintf(uri, sizeof uri, "%s", (const char *)sqlite3_column_text(rs, 4));
        sqlite3_reset(fs);
        sqlite3_bind_int64(fs, 1, rid);
        while (sqlite3_step(fs) == SQLITE_ROW && fl->n < 64) {
            snprintf(fl->path[fl->n], sizeof fl->path[0], "%s", (const char *)sqlite3_column_text(fs, 0));
            snprintf(fl->sha[fl->n], sizeof fl->sha[0], "%s", (const char *)sqlite3_column_text(fs, 1));
            fl->n++;
        }
        if (!fl->n || !binary || !format || !installed_root(&cache, search, format, binary, fl, root, sizeof root)) {
            free(fl);
            kept++;
            continue;
        }
        for (int i = 0; i < fl->n && st == S_OK; i++) {
            char hex[PHD_SHA256_HEX_LEN + 1];
            int elf = 0;
            if (digest_at(&cache, root, fl->path[i], 0, hex, &elf) != 0) {
                st = fail(err, S_UNREADABLE, "%s: the rehash cannot read %s/%s", path, root, fl->path[i]);
                break;
            }
            if (!elf)
                continue;
            st = exec_fmt(db, path, err, "UPDATE v1_record_file SET sha256 = %Q, scheme = 'elf-load/1' "
                                         "WHERE record_id = %lld AND path = %Q", hex, (long long)rid, fl->path[i]);
            if (!strcmp(fl->path[i], binary))
                memcpy(key, hex, sizeof key);
        }
        free(fl);
        if (st == S_OK && key[0]) {
            /* the key follows the binary entry: the plugin row of these files, or the row of that key the other records of
             * the same files already moved to */
            sqlite3_stmt *k;
            sqlite3_int64 other = 0;
            if (sqlite3_prepare_v2(db, "SELECT plugin_id FROM v1_plugin WHERE sha256 = ?1 AND format = ?2 AND uri = ?3", -1, &k,
                                   NULL) == SQLITE_OK) {
                sqlite3_bind_text(k, 1, key, -1, SQLITE_STATIC);
                sqlite3_bind_text(k, 2, format, -1, SQLITE_TRANSIENT);
                sqlite3_bind_text(k, 3, uri, -1, SQLITE_STATIC);
                if (sqlite3_step(k) == SQLITE_ROW)
                    other = sqlite3_column_int64(k, 0);
                sqlite3_finalize(k);
            }
            if (other && other != pid)
                st = exec_fmt(db, path, err, "UPDATE v1_record SET plugin_id = %lld WHERE record_id = %lld", (long long)other,
                              (long long)rid);
            else if (!other)
                st = exec_fmt(db, path, err, "UPDATE v1_plugin SET sha256 = %Q WHERE plugin_id = %lld", key, (long long)pid);
        }
        if (st == S_OK)
            rehashed++;
    }
    if (st == S_OK)
        fprintf(stderr, "plugin-qualification-db: %s: 3 to 4: %d records rehashed from their installed files (elf-load/1), "
                        "%d kept file/1 (their files absent or other)\n", path, rehashed, kept);
out:
    sqlite3_finalize(rs);
    sqlite3_finalize(fs);
    cache_free(&cache);
    return st;
}

/* the step of a layer at `from` to PQDB_SCHEMA_VERSION, NULL for none */
static const char *step_of(int from)
{
    return PQDB_SCHEMA_VERSION != 5 ? NULL : from == 1 ? PQDB_MIGRATION_1_TO_5 : from == 2 ? PQDB_MIGRATION_2_TO_5
         : from == 3 ? PQDB_MIGRATION_3_TO_5 : from == 4 ? PQDB_MIGRATION_4_TO_5 : NULL;
}

/* a layer at `from` taken to PQDB_SCHEMA_VERSION over the open handle `db`, as tools/qualification_db.py migrate does
 * it: in one transaction every table T moved aside to v1_T and given the columns of the new T it lacks, the step run over
 * the v1_ tables, the DDL run, every row copied column by column, the v1_ tables dropped, and the foreign keys, the store
 * (a `user` layer's or the base's) and every word checked against the installed domains before COMMIT; any failure rolls
 * back and leaves the layer as it was. `path` names the layer in what is said */
static int migrate_db(sqlite3 *db, const char *path, int from, int user, const char *cdir, const pqdb_search *search,
                      pqdb_error *err)
{
    const char *step = step_of(from);
    sqlite3 *mem = NULL;
    domains ds;
    names old, tables, drop;
    int st, v = 0, got = 0, rc;
    if (!step)
        return fail(err, S_SCHEMA_OTHER, "%s: user_version %d, this reader reads %d and has no migration from %d", path,
                    from, PQDB_SCHEMA_VERSION, from);
    if (sqlite3_open_v2(":memory:", &mem, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK ||
        sqlite3_exec(mem, PQDB_DDL, NULL, NULL, NULL) != SQLITE_OK ||
        names_of(mem, "SELECT name FROM sqlite_master WHERE type = 'table' ORDER BY rowid", &tables)) {
        sqlite3_close(mem);
        return fail(err, S_UNREADABLE, "%s: the reader's DDL does not build", path);
    }
    if ((st = exec_sql(db, "PRAGMA foreign_keys = OFF; PRAGMA legacy_alter_table = ON; BEGIN EXCLUSIVE", path,
                       "cannot begin the migration", err)) != S_OK)
        goto out;
    if (one_int(db, "PRAGMA user_version", &v, &got) != SQLITE_OK || !got) {
        st = fail_sql(err, db, path, "cannot read it");
        goto rollback;
    }
    if (v != from) {   /* another process migrated it meanwhile */
        sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
        st = S_OK;
        goto out;
    }
    if (names_of(db, "SELECT type || ' \"' || replace(name, '\"', '\"\"') || '\"' FROM sqlite_master "
                     "WHERE type IN ('index', 'trigger') AND sql IS NOT NULL", &drop) ||
        names_of(db, "SELECT name FROM sqlite_master WHERE type = 'table' AND name NOT LIKE 'sqlite_%'", &old)) {
        st = fail_sql(err, db, path, "cannot read its schema");
        goto rollback;
    }
    for (int i = 0; i < drop.n; i++)
        if ((st = exec_fmt(db, path, err, "DROP %s", drop.name[i])) != S_OK)
            goto rollback;
    for (int i = 0; i < old.n; i++)
        if ((st = exec_fmt(db, path, err, "ALTER TABLE \"%w\" RENAME TO \"v1_%w\"", old.name[i], old.name[i])) != S_OK)
            goto rollback;
    for (int i = 0; i < tables.n; i++) {
        sqlite3_stmt *c;
        if (!in_names(&old, tables.name[i]))
            continue;
        if (sqlite3_prepare_v2(mem, "SELECT name, type FROM pragma_table_info(?)", -1, &c, NULL) != SQLITE_OK) {
            st = fail(err, S_UNREADABLE, "%s: cannot read the reader's DDL", path);
            goto rollback;
        }
        sqlite3_bind_text(c, 1, tables.name[i], -1, SQLITE_STATIC);
        while (sqlite3_step(c) == SQLITE_ROW) {
            const char *col = (const char *)sqlite3_column_text(c, 0), *ty = (const char *)sqlite3_column_text(c, 1);
            char *q = sqlite3_mprintf("SELECT count(*) FROM pragma_table_info('v1_%q') WHERE name = %Q", tables.name[i], col);
            int have = 0, g = 0;
            if (!q || one_int(db, q, &have, &g) != SQLITE_OK) {
                sqlite3_free(q);
                sqlite3_finalize(c);
                st = fail_sql(err, db, path, "cannot read its columns");
                goto rollback;
            }
            sqlite3_free(q);
            if (!have && (st = exec_fmt(db, path, err, "ALTER TABLE \"v1_%w\" ADD COLUMN \"%w\" %s", tables.name[i], col, ty)) != S_OK) {
                sqlite3_finalize(c);
                goto rollback;
            }
        }
        sqlite3_finalize(c);
    }
    if ((st = exec_sql(db, step, path, "the migration's step", err)) != S_OK)
        goto rollback;
    if (from < 4 && (st = rehash(db, path, search, err)) != S_OK)   /* the rehash is the step of 3 to 4 alone */
        goto rollback;
    for (int i = 0; i < old.n; i++) {
        char *q;
        int left = 0, g = 0;
        if (in_names(&tables, old.name[i]))
            continue;
        q = sqlite3_mprintf("SELECT count(*) FROM sqlite_master WHERE type = 'table' AND name = 'v1_%q'", old.name[i]);
        if (!q || one_int(db, q, &left, &g) != SQLITE_OK) left = 1;
        sqlite3_free(q);
        if (left) {
            st = fail(err, S_NOT_A_STORE, "%s: the migration from %d has no place for the table %s", path, from, old.name[i]);
            goto rollback;
        }
    }
    if ((st = exec_sql(db, PQDB_DDL, path, "the DDL", err)) != S_OK)
        goto rollback;
    for (int i = 0; i < tables.n; i++) {
        char *q, *list;
        sqlite3_stmt *l;
        if (!in_names(&old, tables.name[i]))
            continue;
        q = sqlite3_mprintf("SELECT group_concat('\"' || replace(name, '\"', '\"\"') || '\"', ', ') FROM pragma_table_info(%Q)",
                            tables.name[i]);
        if (!q || sqlite3_prepare_v2(mem, q, -1, &l, NULL) != SQLITE_OK || sqlite3_step(l) != SQLITE_ROW) {
            sqlite3_free(q);
            st = fail(err, S_UNREADABLE, "%s: cannot read the reader's DDL", path);
            goto rollback;
        }
        sqlite3_free(q);
        list = sqlite3_mprintf("%s", (const char *)sqlite3_column_text(l, 0));
        sqlite3_finalize(l);
        st = list ? exec_fmt(db, path, err, "INSERT INTO \"%w\" (%s) SELECT %s FROM \"v1_%w\"", tables.name[i], list, list,
                             tables.name[i]) : fail(err, S_UNREADABLE, "out of memory");
        sqlite3_free(list);
        if (st != S_OK)
            goto rollback;
    }
    for (int i = 0; i < old.n; i++)
        if ((st = exec_fmt(db, path, err, "DROP TABLE IF EXISTS \"v1_%w\"", old.name[i])) != S_OK)
            goto rollback;
    {
        sqlite3_stmt *fk;
        if (sqlite3_prepare_v2(db, "PRAGMA foreign_key_check", -1, &fk, NULL) != SQLITE_OK) {
            st = fail_sql(err, db, path, "cannot check the foreign keys");
            goto rollback;
        }
        rc = sqlite3_step(fk);
        sqlite3_finalize(fk);
        if (rc != SQLITE_DONE) {
            st = fail(err, S_NOT_A_STORE, "%s: the migration from %d leaves foreign keys unmet", path, from);
            goto rollback;
        }
    }
    if ((st = check_store(db, path, user, err)) != S_OK || (st = open_domains(db, path, cdir, &ds, err)) != S_OK)
        goto rollback;
    st = check_words(db, path, &ds, err);
    domains_close(&ds);
    if (st != S_OK)
        goto rollback;
    if ((st = exec_fmt(db, path, err, "PRAGMA user_version = %d; COMMIT", PQDB_SCHEMA_VERSION)) != S_OK)
        goto rollback;
    goto out;
rollback:
    sqlite3_exec(db, "ROLLBACK", NULL, NULL, NULL);
out:
    sqlite3_close(mem);
    return st;
}

/* the user layer at `from`, taken to PQDB_SCHEMA_VERSION in place: a backup copy beside it (<layer>.user_version-<from>),
 * then migrate_db over the file */
static int migrate_user(const char *path, int from, const char *cdir, const pqdb_search *search, pqdb_error *err)
{
    char bak[4200];
    sqlite3 *db = NULL, *copy = NULL;
    sqlite3_backup *b;
    int st, rc;
    if (!step_of(from))
        return fail(err, S_SCHEMA_OTHER, "%s: user_version %d, this reader reads %d and has no migration from %d", path,
                    from, PQDB_SCHEMA_VERSION, from);
    if (snprintf(bak, sizeof bak, "%s.user_version-%d", path, from) >= (int)sizeof bak)
        return fail(err, S_UNREADABLE, "%s: the path is too long", path);
    if (sqlite3_open_v2(path, &db, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        st = fail(err, S_SCHEMA_OTHER, "%s: user_version %d, and this reader cannot open it to migrate it to %d: %s "
                  "(its writer migrates it)", path, from, PQDB_SCHEMA_VERSION, db ? sqlite3_errmsg(db) : "out of memory");
        sqlite3_close(db);
        return st;
    }
    sqlite3_extended_result_codes(db, 1);
    sqlite3_busy_timeout(db, BUSY_MS);
    if (sqlite3_open_v2(bak, &copy, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK ||
        !(b = sqlite3_backup_init(copy, "main", db, "main"))) {
        st = fail(err, S_UNREADABLE, "%s: cannot write the backup %s: %s", path, bak, sqlite3_errmsg(copy));
        sqlite3_close(copy);
        sqlite3_close(db);
        return st;
    }
    rc = sqlite3_backup_step(b, -1);
    sqlite3_backup_finish(b);
    if (rc != SQLITE_DONE) {
        st = fail(err, S_UNREADABLE, "%s: cannot write the backup %s: %s", path, bak, sqlite3_errmsg(copy));
        sqlite3_close(copy);
        sqlite3_close(db);
        return st;
    }
    sqlite3_close(copy);
    st = migrate_db(db, path, from, 1, cdir, search, err);
    sqlite3_close(db);
    return st;
}

/* a base at `from`, older than the reader (spec section 3.6, #122): its open handle `file` copied into an in-memory
 * database and migrated there, never on disk (the base is read-only, the records package's); *out the copy at
 * PQDB_SCHEMA_VERSION, which the open reads as the base */
static int migrate_base(sqlite3 *file, const char *path, int from, const char *cdir, const pqdb_search *search,
                        sqlite3 **out, pqdb_error *err)
{
    sqlite3 *mem = NULL;
    sqlite3_backup *b;
    int st, rc;
    *out = NULL;
    if (sqlite3_open_v2(":memory:", &mem, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK ||
        !(b = sqlite3_backup_init(mem, "main", file, "main"))) {
        st = fail(err, S_UNREADABLE, "%s: cannot copy it to migrate it from %d to %d: %s", path, from, PQDB_SCHEMA_VERSION,
                  mem ? sqlite3_errmsg(mem) : "out of memory");
        sqlite3_close(mem);
        return st;
    }
    rc = sqlite3_backup_step(b, -1);
    sqlite3_backup_finish(b);
    if (rc != SQLITE_DONE) {
        st = fail(err, S_UNREADABLE, "%s: cannot copy it to migrate it from %d to %d: %s", path, from, PQDB_SCHEMA_VERSION,
                  sqlite3_errmsg(mem));
        sqlite3_close(mem);
        return st;
    }
    sqlite3_extended_result_codes(mem, 1);
    if ((st = migrate_db(mem, path, from, 0, cdir, search, err)) != S_OK) {
        sqlite3_close(mem);
        return st;
    }
    *out = mem;
    return S_OK;
}

/* ---- the files as opened (pqdb_changed) ---- */
static void stamp_of(const char *path, const char *suffix, stamp *out)
{
    char full[4096];
    struct stat st;
    memset(out, 0, sizeof *out);
    if (!path || snprintf(full, sizeof full, "%s%s", path, suffix) >= (int)sizeof full || stat(full, &st) != 0)
        return;
    out->present = 1;
    out->dev = st.st_dev;
    out->ino = st.st_ino;
    out->size = st.st_size;
    out->mtime = st.st_mtim;
}

static void stamps_of(const pqdb *db, stamp out[4])
{
    stamp_of(db->base_path, "", &out[0]);
    stamp_of(db->base_path, "-wal", &out[1]);
    stamp_of(db->user_path, "", &out[2]);
    stamp_of(db->user_path, "-wal", &out[3]);
}

static int stamp_same(const stamp *a, const stamp *b)
{
    return a->present == b->present && (!a->present || (a->dev == b->dev && a->ino == b->ino && a->size == b->size &&
           a->mtime.tv_sec == b->mtime.tv_sec && a->mtime.tv_nsec == b->mtime.tv_nsec));
}

int pqdb_changed(const pqdb *db)
{
    stamp now[4];
    if (!db)
        return 0;
    stamps_of(db, now);
    for (int i = 0; i < 4; i++)
        if (!stamp_same(&now[i], &db->seen[i]))
            return 1;
    return 0;
}

/* the groupable codes (section 6.0): the qualification domain declares them, once, and the reader reads them at open */
#define GROUPABLE_ITEM "QUALIFICATION_GROUPABLE_CONDITIONAL_CODES"
#define GROUPABLE_SINCE "0.1.2"
static int read_groupable(pqdb *db, const char *cdir, pqdb_error *err)
{
    omx_domain *d;
    omx_domain_error e;
    int lrc = cdir ? omx_domain_open_at(cdir, "qualification", GROUPABLE_SINCE, &d, &e)
                   : omx_domain_open("qualification", GROUPABLE_SINCE, &d, &e);
    int count;
    if (lrc != 0) {
        if (lrc == OMX_CONTRACT_CODE_PACKAGE_TOO_OLD)
            return fail(err, S_DOMAIN_TOO_OLD, "the qualification domain is older than %s, which declares " GROUPABLE_ITEM ": %s",
                        GROUPABLE_SINCE, e.message);
        if (err) {
            err->code = e.code;
            snprintf(err->message, sizeof err->message, "the qualification domain: %s", e.message);
        }
        return S_CONTRACT;
    }
    count = omx_domain_word_count(d, GROUPABLE_ITEM);
    if (count < 0 || count > (int)(sizeof db->groupable / sizeof db->groupable[0])) {
        omx_domain_close(d);
        return fail(err, S_DOMAIN_TOO_OLD, "the qualification domain holds no item " GROUPABLE_ITEM " the reader can hold");
    }
    for (int k = 0; k < count; k++) {
        omx_domain_word_info wi;
        if (omx_domain_word_at(d, GROUPABLE_ITEM, k, &wi) == 0)
            snprintf(db->groupable[db->ngroupable++], sizeof db->groupable[0], "%s", wi.word);
    }
    omx_domain_close(d);
    return S_OK;
}

/* ---- open ---- */
static int open_internal(const char *base, const char *user, const char *cdir, const pqdb_search *search, pqdb **out,
                         pqdb_error *err)
{
    pqdb *db;
    int vb = 0, vu = 0, st, e, have_base;
    domains ds;
    *out = NULL;
    /* only ENOENT is an absent base, an empty layer; any other reason the file cannot be reached (ENOTDIR, EACCES, ...)
     * leaves it refused by name below */
    have_base = exists(base, &e);
    if (!have_base && e != ENOENT)
        return fail(err, S_UNREADABLE, "%s: the base database cannot be read: %s", base, strerror(e));
    db = calloc(1, sizeof *db);
    if (!db)
        return fail(err, S_UNREADABLE, "out of memory");
    /* the files as they are before any is opened: a change from here on is a change pqdb_changed answers */
    db->base_path = strdup(base);
    db->user_path = user ? strdup(user) : NULL;
    if (!db->base_path || (user && !db->user_path)) {
        st = fail(err, S_UNREADABLE, "out of memory");
        goto bad;
    }
    stamps_of(db, db->seen);
    if (have_base && (st = open_layer(base, 0, &db->base, &vb, err)) != S_OK)
        goto bad;
    if (db->base && vb > 0 && vb < PQDB_SCHEMA_VERSION) {   /* an older base is migrated in memory, its file untouched */
        sqlite3 *mem;
        if ((st = migrate_base(db->base, base, vb, cdir, search, &mem, err)) != S_OK)
            goto bad;
        sqlite3_close(db->base);
        db->base = mem;
        vb = PQDB_SCHEMA_VERSION;
    }
    if (user) {
        if (exists(user, &e)) {
            if ((st = open_layer(user, 1, &db->user, &vu, err)) != S_OK)
                goto bad;
            if (vu > 0 && vu < PQDB_SCHEMA_VERSION) {   /* an older user layer is migrated, then opened again */
                sqlite3_close(db->user);
                db->user = NULL;
                if ((st = migrate_user(user, vu, cdir, search, err)) != S_OK ||
                    (st = open_layer(user, 1, &db->user, &vu, err)) != S_OK)
                    goto bad;
                stamps_of(db, db->seen);   /* the migration is this open's own write, not a change */
            }
        } else if (e != ENOENT && e != ENOTDIR) {
            st = fail(err, S_UNREADABLE, "%s: %s", user, strerror(e));
            goto bad;
        }
    }
    if (db->base && db->user && vb != vu) {
        st = fail(err, S_SCHEMA_MISMATCH, "the base %s is at user_version %d and the user layer %s at %d", base, vb, user, vu);
        goto bad;
    }
    for (int i = 0; i < 2; i++) {
        int v = i ? vu : vb;
        const char *p = i ? user : base;
        if (!(i ? db->user : db->base))
            continue;
        if (v == 0) { st = fail(err, S_NOT_A_STORE, "%s: user_version 0: not a qualification store", p); goto bad; }
        if (v != PQDB_SCHEMA_VERSION) {
            st = fail(err, S_SCHEMA_OTHER, "%s: user_version %d, this reader reads %d", p, v, PQDB_SCHEMA_VERSION);
            goto bad;
        }
        if ((st = check_store(i ? db->user : db->base, p, i, err)) != S_OK)
            goto bad;
    }
    for (int i = 0; i < 2; i++) {
        sqlite3 *h = i ? db->user : db->base;
        if (!h)
            continue;
        if ((st = open_domains(h, i ? user : base, cdir, &ds, err)) != S_OK)
            goto bad;
        st = check_words(h, i ? user : base, &ds, err);
        domains_close(&ds);
        if (st != S_OK)
            goto bad;
    }
    if ((st = read_groupable(db, cdir, err)) != S_OK)
        goto bad;
    *out = db;
    return S_OK;
bad:
    pqdb_close(db);
    return st;
}

int pqdb_open_at(const char *base, const char *user, const char *contract_dir, pqdb **out, pqdb_error *err)
{
    return open_internal(base, user, contract_dir, NULL, out, err);
}

int pqdb_open_at_search(const char *base, const char *user, const char *contract_dir, const pqdb_search *search,
                        pqdb **out, pqdb_error *err)
{
    return open_internal(base, user, contract_dir, search, out, err);
}

int pqdb_open(pqdb_scope scope, pqdb **out, pqdb_error *err)
{
    char path[4096];
    const char *user = SYSTEM_PATH;
    *out = NULL;
    if (scope == PQDB_SCOPE_USER) {
        struct passwd *pw = getpwuid(geteuid());
        if (!pw || !pw->pw_dir || strlen(pw->pw_dir) + sizeof USER_SUFFIX > sizeof path)
            return fail(err, S_UNREADABLE, "no home directory in the password database for the effective user");
        snprintf(path, sizeof path, "%s" USER_SUFFIX, pw->pw_dir);
        user = path;
    } else if (scope != PQDB_SCOPE_SYSTEM) {
        return fail(err, S_UNREADABLE, "unknown scope %d", (int)scope);
    }
    return open_internal(BASE_PATH, user, NULL, NULL, out, err);
}

int pqdb_base_absent(const pqdb *db)
{
    return db && !db->base;
}

void pqdb_close(pqdb *db)
{
    if (!db)
        return;
    sqlite3_close(db->base);
    sqlite3_close(db->user);
    free(db->base_path);
    free(db->user_path);
    free(db);
}

/* ---- results ---- */
/* A layer answers for a cell with the record that claims it (section 4): a cell of a record without the claim is no
   result. In the base, when a set of the reference tier and a set of another tier both hold a key at a cell, the
   reference tier's record holds the claim; the join below reads it through claim's primary key. */
static const char *const SELECT =
    "SELECT p.sha256, p.format, p.uri, r.offer, r.host_class, s.name, "
    "r.pkg_format, r.pkg_name, r.pkg_version, r.pkg_release, r.pkg_distro, r.pkg_arch, "
    "c.rate, c.quantum, c.outcome, c.cost_median, c.cost_percentile_p, c.cost_percentile_value, "
    "c.latency_measured_frames, c.latency_declared_frames, c.mem_first_instance_kb, c.mem_per_instance_kb, "
    "r.binary_path, r.layout_scheme, r.layout_sha256, r.tested_version, r.unpinnable "
    "FROM cell c JOIN record r ON r.record_id = c.record_id JOIN plugin p ON p.plugin_id = r.plugin_id "
    "JOIN claim cl ON cl.plugin_id = r.plugin_id AND cl.offer = r.offer AND cl.host_class = r.host_class "
    "AND cl.rate = c.rate AND cl.quantum = c.quantum AND cl.record_id = r.record_id "
    "LEFT JOIN record_set s ON s.set_id = r.set_id "
    "WHERE (?1 IS NULL OR p.sha256 = ?1) AND (?2 IS NULL OR p.format = ?2) AND (?3 IS NULL OR p.uri = ?3) "
    "AND (?4 IS NULL OR r.offer = ?4) AND (?5 IS NULL OR r.host_class = ?5) AND (?6 < 0 OR c.rate = ?6) "
    "AND (?7 < 0 OR c.quantum = ?7) AND (?8 IS NULL OR r.pkg_format = ?8) AND (?9 IS NULL OR r.pkg_name = ?9) "
    "AND (?10 IS NULL OR r.pkg_version = ?10) AND (?11 IS NULL OR r.pkg_release = ?11) "
    "AND (?12 IS NULL OR r.pkg_distro = ?12) AND (?13 IS NULL OR r.pkg_arch = ?13) "
    "AND (?14 IS NULL OR r.binary_path = ?14) "
    "ORDER BY p.sha256, p.format, p.uri, r.offer, r.host_class, c.rate, c.quantum";

static const char *const SHADOWED =
    "SELECT 1 FROM record r JOIN plugin p ON p.plugin_id = r.plugin_id "
    "WHERE p.sha256 = ?1 AND p.format = ?2 AND p.uri = ?3 AND r.offer = ?4 AND r.host_class = ?5 LIMIT 1";

static int walk_layer(pqdb *owner, sqlite3 *h, const char *layer, sqlite3 *shadow_db, const pqdb_query *q,
                      int (*each)(const pqdb_result *, void *), void *ctx)
{
    sqlite3_stmt *st, *sh = NULL;
    const char *qs[11] = { q->sha256, q->format, q->uri, q->offer, q->host_class, NULL, NULL, q->pkg_format, q->pkg_name,
                           q->pkg_version, q->pkg_release };
    const char *qs2[2] = { q->pkg_distro, q->pkg_arch };
    int rc, ret = 0;
    if (sqlite3_prepare_v2(h, SELECT, -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    if (shadow_db && sqlite3_prepare_v2(shadow_db, SHADOWED, -1, &sh, NULL) != SQLITE_OK) {
        ret = status_of(shadow_db);
        sqlite3_finalize(st);
        return ret;
    }
    for (int i = 0; i < 11; i++)
        if (i != 5 && i != 6 && qs[i])
            sqlite3_bind_text(st, i + 1, qs[i], -1, SQLITE_STATIC);
    sqlite3_bind_int(st, 6, q->rate);
    sqlite3_bind_int(st, 7, q->quantum);
    for (int i = 0; i < 2; i++)
        if (qs2[i])
            sqlite3_bind_text(st, 12 + i, qs2[i], -1, SQLITE_STATIC);
    if (q->binary_path)
        sqlite3_bind_text(st, 14, q->binary_path, -1, SQLITE_STATIC);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        pqdb_result r;
        const char *t[6];
        memset(&r, 0, sizeof r);
        for (int i = 0; i < 5; i++)
            t[i] = (const char *)sqlite3_column_text(st, i);
        if (sh) {
            int hit;
            sqlite3_reset(sh);
            for (int i = 0; i < 5; i++)
                sqlite3_bind_text(sh, i + 1, t[i], -1, SQLITE_STATIC);
            hit = sqlite3_step(sh);
            if (hit == SQLITE_ROW)
                continue;
            if (hit != SQLITE_DONE) { ret = status_of(shadow_db); break; }
        }
        r.layer = layer;
        r.sha256 = t[0]; r.format = t[1]; r.uri = t[2]; r.offer = t[3]; r.host_class = t[4];
        r.set = (const char *)sqlite3_column_text(st, 5);
        r.pkg_format = (const char *)sqlite3_column_text(st, 6); r.pkg_name = (const char *)sqlite3_column_text(st, 7);
        r.pkg_version = (const char *)sqlite3_column_text(st, 8); r.pkg_release = (const char *)sqlite3_column_text(st, 9);
        r.pkg_distro = (const char *)sqlite3_column_text(st, 10); r.pkg_arch = (const char *)sqlite3_column_text(st, 11);
        r.rate = sqlite3_column_int(st, 12);
        r.quantum = sqlite3_column_int(st, 13);
        r.outcome = (const char *)sqlite3_column_text(st, 14);
        if (sqlite3_column_type(st, 15) != SQLITE_NULL && sqlite3_column_type(st, 17) != SQLITE_NULL) {
            r.has_cost = 1;
            r.cost_median_ns = sqlite3_column_double(st, 15);
            r.cost_p = sqlite3_column_type(st, 16) == SQLITE_NULL ? 0 : sqlite3_column_int(st, 16);
            r.cost_p_ns = sqlite3_column_double(st, 17);
            if (!isfinite(r.cost_median_ns) || !isfinite(r.cost_p_ns)) {     /* JSON has no Infinity: refused by name */
                snprintf(owner->msg, sizeof owner->msg, "%s layer, %s %s (offer %s, class %s): the column %s holds a number that is not finite",
                         layer, r.format, r.uri, r.offer, r.host_class, isfinite(r.cost_median_ns) ? "cost_percentile_value" : "cost_median");
                ret = S_NOT_A_STORE;
                break;
            }
        }
        if (sqlite3_column_type(st, 18) != SQLITE_NULL || sqlite3_column_type(st, 19) != SQLITE_NULL) {
            r.has_latency = 1;
            r.latency_frames = (long)sqlite3_column_int64(st, sqlite3_column_type(st, 18) != SQLITE_NULL ? 18 : 19);
        }
        if (sqlite3_column_type(st, 20) != SQLITE_NULL && sqlite3_column_type(st, 21) != SQLITE_NULL) {
            r.has_memory = 1;
            r.mem_first_kb = (long)sqlite3_column_int64(st, 20);
            r.mem_per_instance_kb = (long)sqlite3_column_int64(st, 21);
        }
        r.binary_path = (const char *)sqlite3_column_text(st, 22);
        r.layout_scheme = (const char *)sqlite3_column_text(st, 23);
        r.layout_sha256 = (const char *)sqlite3_column_text(st, 24);
        r.tested_version = (const char *)sqlite3_column_text(st, 25);
        r.unpinnable = sqlite3_column_int(st, 26) == 1;
        if ((ret = each(&r, ctx)) != 0)
            break;
    }
    if (ret == 0 && rc != SQLITE_DONE && rc != SQLITE_ROW)
        ret = status_of(h);
    sqlite3_finalize(sh);
    sqlite3_finalize(st);
    return ret;
}

int pqdb_each(const pqdb *db, const pqdb_query *q, int (*each)(const pqdb_result *, void *), void *ctx)
{
    int ret = 0, want_user = 1, want_base = 1;
    sqlite3 *shadow = db->user;
    if (q->layer) {
        /* a named layer is that layer's records alone, none shadowed (section 8, change 3, case 19) */
        if (strcmp(q->layer, "user") == 0) want_base = 0;
        else if (strcmp(q->layer, "base") == 0) want_user = 0, shadow = NULL;
        else return S_LAYER;
    }
    if (want_user && db->user && (ret = walk_layer((pqdb *)db, db->user, "user", NULL, q, each, ctx)) != 0)
        return ret;
    return want_base && db->base ? walk_layer((pqdb *)db, db->base, "base", shadow, q, each, ctx) : 0;
}

/* the list of the record a result is a cell of: the record_file rows in ord order (section 3.7), with each entry's scheme
   (section 3.8); the caller of pqdb_files has no use for it */
typedef struct { int (*each)(const char *, const char *, void *); void *ctx; } files_plain;
static int files_plain_each(const char *path, const char *sha256, const char *scheme, void *ctx)
{
    const files_plain *p = ctx;
    (void)scheme;
    return p->each(path, sha256, p->ctx);
}

int pqdb_files_scheme(const pqdb *db, const pqdb_result *r, int (*each)(const char *path, const char *sha256, const char *scheme, void *), void *ctx)
{
    sqlite3 *h = strcmp(r->layer, "user") == 0 ? db->user : db->base;
    sqlite3_stmt *st;
    int rc, ret = 0;
    if (!h)
        return 0;
    if (sqlite3_prepare_v2(h, "SELECT f.path, f.sha256, f.scheme FROM record_file f "
                           "JOIN claim cl ON cl.record_id = f.record_id JOIN plugin p ON p.plugin_id = cl.plugin_id "
                           "WHERE p.sha256 = ?1 AND p.format = ?2 AND p.uri = ?3 AND cl.offer = ?4 AND cl.host_class = ?5 "
                           "AND cl.rate = ?6 AND cl.quantum = ?7 ORDER BY f.ord", -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    sqlite3_bind_text(st, 1, r->sha256, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, r->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, r->uri, -1, SQLITE_STATIC); sqlite3_bind_text(st, 4, r->offer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, r->host_class, -1, SQLITE_STATIC); sqlite3_bind_int(st, 6, r->rate);
    sqlite3_bind_int(st, 7, r->quantum);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW)
        if ((ret = each((const char *)sqlite3_column_text(st, 0), (const char *)sqlite3_column_text(st, 1),
                        (const char *)sqlite3_column_text(st, 2), ctx)) != 0)
            break;
    if (ret == 0 && rc != SQLITE_DONE && rc != SQLITE_ROW)
        ret = status_of(h);
    sqlite3_finalize(st);
    return ret;
}

int pqdb_files(const pqdb *db, const pqdb_result *r, int (*each)(const char *path, const char *sha256, void *), void *ctx)
{
    files_plain p = { each, ctx };
    return pqdb_files_scheme(db, r, files_plain_each, &p);
}

int pqdb_verdicts(const pqdb *db, const pqdb_result *r, int (*each)(const char *host, const pqdb_verdict *, void *), void *ctx)
{
    sqlite3 *h = strcmp(r->layer, "user") == 0 ? db->user : db->base;
    sqlite3_stmt *st;
    int rc, ret = 0;
    if (!h)
        return 0;
    if (sqlite3_prepare_v2(h, "SELECT v.host, v.rating, v.deciding, v.measured, v.qualified FROM verdict v "
                           "JOIN claim cl ON cl.record_id = v.record_id JOIN plugin p ON p.plugin_id = cl.plugin_id "
                           "WHERE p.sha256 = ?1 AND p.format = ?2 AND p.uri = ?3 AND cl.offer = ?4 AND cl.host_class = ?5 "
                           "AND cl.rate = ?6 AND cl.quantum = ?7 ORDER BY v.ord", -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    sqlite3_bind_text(st, 1, r->sha256, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, r->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, r->uri, -1, SQLITE_STATIC); sqlite3_bind_text(st, 4, r->offer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, r->host_class, -1, SQLITE_STATIC); sqlite3_bind_int(st, 6, r->rate);
    sqlite3_bind_int(st, 7, r->quantum);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        pqdb_verdict v;
        v.rating = (const char *)sqlite3_column_text(st, 1);
        v.deciding = (const char *)sqlite3_column_text(st, 2);
        v.measured = sqlite3_column_int(st, 3);
        v.qualified = sqlite3_column_int(st, 4);
        if ((ret = each((const char *)sqlite3_column_text(st, 0), &v, ctx)) != 0)
            break;
    }
    if (ret == 0 && rc != SQLITE_DONE && rc != SQLITE_ROW)
        ret = status_of(h);
    sqlite3_finalize(st);
    return ret;
}

int pqdb_verdict_of(const pqdb *db, const pqdb_result *r, const char *host, pqdb_verdict *out)
{
    pqdb *w = (pqdb *)db;     /* the two text buffers are the handle's, valid until the next call */
    sqlite3 *h = strcmp(r->layer, "user") == 0 ? db->user : db->base;
    sqlite3_stmt *st;
    int rc;
    if (!h)
        return 1;
    if (sqlite3_prepare_v2(h, "SELECT v.rating, v.deciding, v.measured, v.qualified FROM verdict v "
                           "JOIN claim cl ON cl.record_id = v.record_id JOIN plugin p ON p.plugin_id = cl.plugin_id "
                           "WHERE p.sha256 = ?1 AND p.format = ?2 AND p.uri = ?3 AND cl.offer = ?4 AND cl.host_class = ?5 "
                           "AND cl.rate = ?6 AND cl.quantum = ?7 AND v.host = ?8", -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    sqlite3_bind_text(st, 1, r->sha256, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, r->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, r->uri, -1, SQLITE_STATIC); sqlite3_bind_text(st, 4, r->offer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, r->host_class, -1, SQLITE_STATIC); sqlite3_bind_int(st, 6, r->rate);
    sqlite3_bind_int(st, 7, r->quantum); sqlite3_bind_text(st, 8, host, -1, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        snprintf(w->verdict_rating, sizeof w->verdict_rating, "%s", sqlite3_column_text(st, 0));
        out->rating = w->verdict_rating;
        if (sqlite3_column_type(st, 1) == SQLITE_NULL) {
            out->deciding = NULL;
        } else {
            snprintf(w->verdict_deciding, sizeof w->verdict_deciding, "%s", sqlite3_column_text(st, 1));
            out->deciding = w->verdict_deciding;
        }
        out->measured = sqlite3_column_int(st, 2);
        out->qualified = sqlite3_column_int(st, 3);
        rc = 0;
    } else {
        rc = rc == SQLITE_DONE ? 1 : status_of(h);
    }
    sqlite3_finalize(st);
    return rc;
}

/* ---- the pin (section 3.7) ---- */
/* the conditional reasons that leave a plugin groupable: the words of the domain's item, read at open */
static int groupable(const pqdb *db, const char *code)
{
    for (int i = 0; i < db->ngroupable; i++)
        if (strcmp(db->groupable[i], code) == 0)
            return 1;
    return 0;
}

/* the record a result is a cell of, by its claim; 0 for none */
static long long record_of(sqlite3 *h, const pqdb_result *r, int *status)
{
    sqlite3_stmt *st;
    long long rid = 0;
    int rc;
    *status = 0;
    if (sqlite3_prepare_v2(h, "SELECT cl.record_id FROM claim cl JOIN plugin p ON p.plugin_id = cl.plugin_id "
                           "WHERE p.sha256 = ?1 AND p.format = ?2 AND p.uri = ?3 AND cl.offer = ?4 AND cl.host_class = ?5 "
                           "AND cl.rate = ?6 AND cl.quantum = ?7", -1, &st, NULL) != SQLITE_OK) {
        *status = status_of(h);
        return 0;
    }
    sqlite3_bind_text(st, 1, r->sha256, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, r->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, r->uri, -1, SQLITE_STATIC); sqlite3_bind_text(st, 4, r->offer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, r->host_class, -1, SQLITE_STATIC); sqlite3_bind_int(st, 6, r->rate);
    sqlite3_bind_int(st, 7, r->quantum);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW)
        rid = sqlite3_column_int64(st, 0);
    else if (rc != SQLITE_DONE)
        *status = status_of(h);
    sqlite3_finalize(st);
    return rid;
}

/* the word the host's verdict gives, before the steps: NULL for none */
static const char *verdict_word(const pqdb *db, sqlite3 *h, long long rid, const char *host, int *status)
{
    sqlite3_stmt *st;
    const char *word = NULL;
    int rc, ord, measured, conditional = 0, all_groupable = 1;
    char rating[32];
    *status = 0;
    if (sqlite3_prepare_v2(h, "SELECT ord, measured, rating FROM verdict WHERE record_id = ?1 AND host = ?2", -1, &st, NULL)
        != SQLITE_OK) {
        *status = status_of(h);
        return NULL;
    }
    sqlite3_bind_int64(st, 1, rid);
    sqlite3_bind_text(st, 2, host, -1, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc != SQLITE_ROW) {
        if (rc != SQLITE_DONE)
            *status = status_of(h);
        sqlite3_finalize(st);
        return NULL;
    }
    ord = sqlite3_column_int(st, 0);
    measured = sqlite3_column_int(st, 1);
    snprintf(rating, sizeof rating, "%s", sqlite3_column_text(st, 2));
    sqlite3_finalize(st);
    if (!measured)
        return NULL;
    if (strcmp(rating, "suitable") == 0)
        return "in-process";
    if (strcmp(rating, "unsuitable") == 0)
        return "refused";
    if (strcmp(rating, "conditional") != 0)
        return NULL;                                   /* unknown: no opinion */
    if (sqlite3_prepare_v2(h, "SELECT code FROM reason WHERE record_id = ?1 AND verdict_ord = ?2 AND rating = 'conditional'",
                           -1, &st, NULL) != SQLITE_OK) {
        *status = status_of(h);
        return NULL;
    }
    sqlite3_bind_int64(st, 1, rid);
    sqlite3_bind_int(st, 2, ord);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        conditional++;
        if (!groupable(db, (const char *)sqlite3_column_text(st, 0)))
            all_groupable = 0;
    }
    if (rc != SQLITE_DONE)
        *status = status_of(h);
    sqlite3_finalize(st);
    word = conditional > 0 && all_groupable ? "in-process" : "isolated";
    return *status ? NULL : word;
}

/* the verdict the history adjustment of the record gives the host (record_history, history_verdict): the latest block of
   the class (any class for NULL) that holds a verdict of the host. 1 and *word set (NULL for an adjusted null) when there
   is one, 0 when there is none, a refusal status otherwise */
static int adjusted_word(sqlite3 *h, long long rid, const char *host, const char *klass, const char **word)
{
    sqlite3_stmt *st;
    int rc, found = 0;
    static const char *const WORDS[] = { "in-process", "isolated", "refused" };
    *word = NULL;
    if (sqlite3_prepare_v2(h, "SELECT hv.adjusted FROM history_verdict hv JOIN record_history rh ON rh.record_id = hv.record_id "
                           "AND rh.ord = hv.history_ord WHERE hv.record_id = ?1 AND hv.host = ?2 AND (?3 IS NULL OR rh.host_class = ?3) "
                           "ORDER BY hv.history_ord DESC LIMIT 1", -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    sqlite3_bind_int64(st, 1, rid);
    sqlite3_bind_text(st, 2, host, -1, SQLITE_STATIC);
    if (klass)
        sqlite3_bind_text(st, 3, klass, -1, SQLITE_STATIC);
    else
        sqlite3_bind_null(st, 3);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        found = 1;
        if (sqlite3_column_type(st, 0) != SQLITE_NULL)
            for (int i = 0; i < 3; i++)
                if (strcmp((const char *)sqlite3_column_text(st, 0), WORDS[i]) == 0)
                    *word = WORDS[i];
    } else if (rc != SQLITE_DONE) {
        found = status_of(h);
    }
    sqlite3_finalize(st);
    return found;
}

int pqdb_pin_of(const pqdb *db, const pqdb_result *r, const char *host, const char *history_class, pqdb_pin *out)
{
    sqlite3 *h = strcmp(r->layer, "user") == 0 ? db->user : db->base;
    sqlite3_stmt *st;
    long long rid;
    int status, rc, isolated_seen = 0, pool_seen = 0;
    const char *verdict, *pool = NULL;
    out->verdict = out->pool = NULL;
    if (!h)
        return 1;
    if (r->unpinnable || !r->layout_scheme || !r->layout_sha256)
        return 1;
    rid = record_of(h, r, &status);
    if (status)
        return status;
    if (!rid)
        return 1;
    verdict = verdict_word(db, h, rid, host, &status);
    if (status)
        return status;
    /* the steps, in the run's order; of a step named twice the first is the one plugin-qualify reads (steps.find) */
    if (sqlite3_prepare_v2(h, "SELECT step, result FROM run_step WHERE record_id = ?1 ORDER BY ord", -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    sqlite3_bind_int64(st, 1, rid);
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        const char *step = (const char *)sqlite3_column_text(st, 0), *result = (const char *)sqlite3_column_text(st, 1);
        if (strcmp(step, "isolated") == 0 && !isolated_seen) {
            isolated_seen = 1;
            /* refused stands whatever the verdict gave; isolated says the plugin ran alone, not that it must, so it
             * never stands over the verdict's in-process (spec section 3.7, #131) */
            if (strcmp(result, "refused") == 0)
                verdict = "refused";
            else if (strcmp(result, "isolated") == 0)
                verdict = verdict && strcmp(verdict, "in-process") == 0 ? verdict : "isolated";
            else
                verdict = NULL;
        } else if (strcmp(step, "pool") == 0 && !pool_seen) {
            pool_seen = 1;
            pool = strcmp(result, "cores") == 0 ? "cores" : strcmp(result, "off") == 0 ? "off" : NULL;
        }
    }
    if (rc != SQLITE_DONE) {
        sqlite3_finalize(st);
        return status_of(h);
    }
    sqlite3_finalize(st);
    /* the history adjustment, as the store records it, stands over the measured word */
    {
        const char *adjusted;
        int got = adjusted_word(h, rid, host, history_class, &adjusted);
        if (got < 0)
            return got;
        if (got == 1)
            verdict = adjusted;
    }
    out->verdict = verdict;
    out->pool = verdict && strcmp(verdict, "refused") == 0 ? NULL : pool;
    return 0;
}

/* ---- a quick check that ran with no figures (section 6.0) ---- */
static int no_figures_in(pqdb *db, sqlite3 *h, const char *format, const char *uri, const char *host, int n,
                         const char *const *path, const char *const *sha256)
{
    sqlite3_stmt *st, *fs;
    int rc, found = 0;
    if (!h)
        return 0;
    if (sqlite3_prepare_v2(h, "SELECT nf_id, reason FROM no_figures WHERE format = ?1 AND uri = ?2 AND host = ?3", -1, &st, NULL)
        != SQLITE_OK)
        return status_of(h);
    sqlite3_bind_text(st, 1, format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, uri, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, host, -1, SQLITE_STATIC);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) {
        long long nf = sqlite3_column_int64(st, 0);
        int k = 0, same = 1, frc;
        snprintf(db->no_figures_reason, sizeof db->no_figures_reason, "%s", sqlite3_column_text(st, 1));
        if (sqlite3_prepare_v2(h, "SELECT path, sha256 FROM no_figures_file WHERE nf_id = ?1 ORDER BY ord", -1, &fs, NULL) != SQLITE_OK) {
            sqlite3_finalize(st);
            return status_of(h);
        }
        sqlite3_bind_int64(fs, 1, nf);
        while ((frc = sqlite3_step(fs)) == SQLITE_ROW) {
            if (k >= n || strcmp((const char *)sqlite3_column_text(fs, 0), path[k]) ||
                strcmp((const char *)sqlite3_column_text(fs, 1), sha256[k]))
                same = 0;
            k++;
        }
        sqlite3_finalize(fs);
        if (frc != SQLITE_DONE) {
            sqlite3_finalize(st);
            return status_of(h);
        }
        found = same && k == n;
    } else if (rc != SQLITE_DONE) {
        found = status_of(h);
    }
    sqlite3_finalize(st);
    return found;
}

int pqdb_no_figures_of(const pqdb *db, const char *format, const char *uri, const char *host, int n,
                       const char *const *path, const char *const *sha256, const char **reason)
{
    pqdb *w = (pqdb *)db;
    int got;
    *reason = NULL;
    if (!db || !format || !uri || !host || n <= 0)
        return 0;
    /* the user layer first, then the base (section 4) */
    got = no_figures_in(w, db->user, format, uri, host, n, path, sha256);
    if (got == 0)
        got = no_figures_in(w, db->base, format, uri, host, n, path, sha256);
    if (got == 1)
        *reason = w->no_figures_reason;
    return got;
}

/* ---- whole records ---- */
int pqdb_record_json(const pqdb *db, const pqdb_result *r, char **json, pqdb_error *err)
{
    sqlite3 *h = strcmp(r->layer, "user") == 0 ? db->user : db->base;
    sqlite3_stmt *st;
    long long rid = 0;
    int rc, found = 0;
    char why[200];
    *json = NULL;
    if (!h)
        return fail(err, S_UNREADABLE, "the %s layer is not open: no record to read", r->layer);
    if (sqlite3_prepare_v2(h, "SELECT cl.record_id FROM claim cl JOIN plugin p ON p.plugin_id = cl.plugin_id "
                           "WHERE p.sha256 = ?1 AND p.format = ?2 AND p.uri = ?3 AND cl.offer = ?4 AND cl.host_class = ?5 "
                           "AND cl.rate = ?6 AND cl.quantum = ?7", -1, &st, NULL) != SQLITE_OK) {
        rc = status_of(h);
        return fail(err, rc, "cannot read the record of %s: %s", r->uri, sqlite3_errmsg(h));
    }
    sqlite3_bind_text(st, 1, r->sha256, -1, SQLITE_STATIC); sqlite3_bind_text(st, 2, r->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, r->uri, -1, SQLITE_STATIC); sqlite3_bind_text(st, 4, r->offer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, r->host_class, -1, SQLITE_STATIC); sqlite3_bind_int(st, 6, r->rate);
    sqlite3_bind_int(st, 7, r->quantum);
    rc = sqlite3_step(st);
    if (rc == SQLITE_ROW) { found = 1; rid = sqlite3_column_int64(st, 0); }
    sqlite3_finalize(st);
    if (!found)
        return fail(err, S_UNREADABLE, "no record of %s %s (offer %s, class %s) at %d/%d in the %s layer", r->format, r->uri,
                    r->offer, r->host_class, r->rate, r->quantum, r->layer);
    rc = pqdb_record_document(h, rid, json, why, sizeof why);
    if (rc == -2)     /* a value no document can hold: the store is not what the writer writes */
        return fail(err, S_NOT_A_STORE, "%s layer: %s", r->layer, why);
    if (rc != 0)
        return fail(err, S_UNREADABLE, "%s", why);
    return S_OK;
}

/* ---- counts ---- */
typedef struct { char *format, *uri; int offered; } plug;
typedef struct { plug *p; size_t n, cap; } plugs;

static int plug_cmp(const void *a, const void *b)
{
    const plug *x = a, *y = b;
    int c = strcmp(x->format, y->format);
    return c ? c : strcmp(x->uri, y->uri);
}
static int collect_plugins(sqlite3 *h, sqlite3 *shadow_db, plugs *out)
{
    sqlite3_stmt *st, *sh = NULL;
    int rc, ret = S_OK;
    if (sqlite3_prepare_v2(h, "SELECT p.format, p.uri, r.offer, r.host_class, p.sha256, "
                           "EXISTS (SELECT 1 FROM tier_offered t WHERE t.record_id = r.record_id) "
                           "FROM record r JOIN plugin p ON p.plugin_id = r.plugin_id "
                           /* a record that claims no cell answers for nothing and is not counted (section 4) */
                           "WHERE EXISTS (SELECT 1 FROM claim cl WHERE cl.plugin_id = r.plugin_id AND cl.offer = r.offer "
                           "AND cl.host_class = r.host_class AND cl.record_id = r.record_id)", -1, &st, NULL) != SQLITE_OK)
        return status_of(h);
    if (shadow_db && sqlite3_prepare_v2(shadow_db, SHADOWED, -1, &sh, NULL) != SQLITE_OK) {
        ret = status_of(shadow_db);
        sqlite3_finalize(st);
        return ret;
    }
    while ((rc = sqlite3_step(st)) == SQLITE_ROW) {
        plug *p;
        if (sh) {     /* a base record the user layer has a record of the shadow key for is hidden (section 4) */
            int hit;
            sqlite3_reset(sh);
            sqlite3_bind_text(sh, 1, (const char *)sqlite3_column_text(st, 4), -1, SQLITE_STATIC);
            sqlite3_bind_text(sh, 2, (const char *)sqlite3_column_text(st, 0), -1, SQLITE_STATIC);
            sqlite3_bind_text(sh, 3, (const char *)sqlite3_column_text(st, 1), -1, SQLITE_STATIC);
            sqlite3_bind_text(sh, 4, (const char *)sqlite3_column_text(st, 2), -1, SQLITE_STATIC);
            sqlite3_bind_text(sh, 5, (const char *)sqlite3_column_text(st, 3), -1, SQLITE_STATIC);
            hit = sqlite3_step(sh);
            if (hit == SQLITE_ROW)
                continue;
            if (hit != SQLITE_DONE) { ret = status_of(shadow_db); break; }
        }
        if (out->n == out->cap) {
            size_t cap = out->cap ? out->cap * 2 : 256;
            plug *np = realloc(out->p, cap * sizeof *np);
            if (!np) { ret = S_UNREADABLE; break; }
            out->p = np; out->cap = cap;
        }
        p = &out->p[out->n];
        p->format = strdup((const char *)sqlite3_column_text(st, 0));
        p->uri = strdup((const char *)sqlite3_column_text(st, 1));
        p->offered = sqlite3_column_int(st, 5);
        if (!p->format || !p->uri) { free(p->format); free(p->uri); ret = S_UNREADABLE; break; }
        out->n++;
    }
    if (ret == S_OK && rc != SQLITE_DONE && rc != SQLITE_ROW)
        ret = status_of(h);
    sqlite3_finalize(sh);
    sqlite3_finalize(st);
    return ret;
}

int pqdb_counts(const pqdb *db, const char *layer, int (*each)(const char *format, long plugins, long offered, long not_offered, void *),
                void *ctx)
{
    plugs all = { NULL, 0, 0 };
    int ret = S_OK, want_user = 1, want_base = 1;
    sqlite3 *shadow = db->user;
    if (layer) {
        if (strcmp(layer, "user") == 0) want_base = 0;
        else if (strcmp(layer, "base") == 0) want_user = 0, shadow = NULL;
        else return S_LAYER;
    }
    if (want_user && db->user)
        ret = collect_plugins(db->user, NULL, &all);
    if (ret == S_OK && want_base && db->base)
        ret = collect_plugins(db->base, shadow, &all);
    if (ret == S_OK && all.n > 0) {
        size_t i = 0, w = 0;
        qsort(all.p, all.n, sizeof *all.p, plug_cmp);
        /* a plugin is a format and a uri: records of one count once, and it is offered when any of them is */
        for (i = 0; i < all.n; i++) {
            if (w > 0 && plug_cmp(&all.p[w - 1], &all.p[i]) == 0) {
                all.p[w - 1].offered |= all.p[i].offered;
                free(all.p[i].format); free(all.p[i].uri);
            } else {
                all.p[w++] = all.p[i];
            }
        }
        for (i = 0; i < w && ret == S_OK;) {
            long plugins = 0, offered = 0;
            size_t j = i;
            while (j < w && strcmp(all.p[j].format, all.p[i].format) == 0) {
                plugins++;
                offered += all.p[j].offered != 0;
                j++;
            }
            ret = each(all.p[i].format, plugins, offered, plugins - offered, ctx);
            i = j;
        }
        for (i = 0; i < w; i++) { free(all.p[i].format); free(all.p[i].uri); }
    }
    free(all.p);
    return ret;
}

/* ==== the writer (section 6.1): a quick check's record with no figures, and the delete of a record ====
 * The C twin of tools/qualification_db.py's put_no_figures and delete: the same rows in the same order, so a layer
 * either one writes is the same database (test/test_writer_parity.sh holds them equal). NEVER IN A REAL-TIME PATH. */

#define RECORD_SCHEMA "plugin-qualify.qualification-record/1"
#define FILE_SCHEME_WHOLE "file/1"
#define WRITER_DOMAINS_MAX 16
#define WORD_ROWS_MAX 1024
/* a status this library returns: 0, or one of its refusals (the POST of every writer step) */
#define PQDB_STATUS(st) ((st) <= S_OK && (st) >= S_LAST)
/* the writer's steps run inside ONE transaction on the layer (layer_write): SQLite is out of autocommit there */
#define IN_WRITE_TXN(h) ((h) != NULL && sqlite3_get_autocommit(h) == 0)

/* the domains the word columns name, each opened once from the contract directory; the version recorded is its own */
typedef struct { omx_domain *d[WRITER_DOMAINS_MAX]; char name[WRITER_DOMAINS_MAX][64]; int n; } wdomains;
typedef struct { const char *tbl, *col, *domain, *item; } word_row;

/** Close the domains of ds.
 * PRE: ds holds 0 to WRITER_DOMAINS_MAX open domains.
 * POST: each closed, ds->n 0. */
static void wdomains_close(wdomains *ds)
{
    OMXC_PRE(ds && ds->n >= 0 && ds->n <= WRITER_DOMAINS_MAX);
    for (int i = 0; i < ds->n; i++)
        omx_domain_close(ds->d[i]);
    ds->n = 0;
    OMXC_POST(ds->n == 0);
}

/** Open every domain the word columns name.
 * PRE: ds empty (ds->n 0).
 * POST: S_OK and every domain PQDB_WORD_COLUMNS names, opened from cdir (NULL: the installed directory), sorted by name;
 * or a refusal with the loader's own code, ds closed (ds->n 0). */
static int wdomains_open(const char *cdir, wdomains *ds, pqdb_error *err)
{
    OMXC_PRE(ds && ds->n == 0);
    for (size_t c = 0; c < sizeof PQDB_WORD_COLUMNS / sizeof PQDB_WORD_COLUMNS[0]; c++) {
        const char *p = PQDB_WORD_COLUMNS[c].items;
        while (*p) {
            const char *colon = strchr(p, ':'), *end = strchr(p, ' ');
            char name[64];
            int have = 0;
            if (!end) end = p + strlen(p);
            if (!colon || colon > end || (size_t)(colon - p) >= sizeof name) {
                wdomains_close(ds);
                return fail(err, S_NOT_A_STORE, "word-columns.tsv: %s.%s: %.*s is not <domain>:<ITEM>",
                            PQDB_WORD_COLUMNS[c].tbl, PQDB_WORD_COLUMNS[c].col, (int)(end - p), p);
            }
            snprintf(name, sizeof name, "%.*s", (int)(colon - p), p);
            for (int i = 0; i < ds->n; i++)
                have |= strcmp(ds->name[i], name) == 0;
            if (!have) {
                omx_domain_error e;
                int lrc;
                if (ds->n >= WRITER_DOMAINS_MAX) {
                    wdomains_close(ds);
                    return fail(err, S_NOT_A_STORE, "word-columns.tsv names more than %d domains", WRITER_DOMAINS_MAX);
                }
                lrc = cdir ? omx_domain_open_at(cdir, name, NULL, &ds->d[ds->n], &e) : omx_domain_open(name, NULL, &ds->d[ds->n], &e);
                if (lrc != 0) {
                    wdomains_close(ds);
                    if (err) { err->code = e.code; snprintf(err->message, sizeof err->message, "%s", e.message); }
                    return S_CONTRACT;
                }
                snprintf(ds->name[ds->n], 64, "%s", name);
                ds->n++;
            }
            p = *end ? end + 1 : end;
        }
    }
    /* by name, as the store_domain rows go in */
    for (int i = 1; i < ds->n; i++)
        for (int j = i; j > 0 && strcmp(ds->name[j - 1], ds->name[j]) > 0; j--) {
            omx_domain *td = ds->d[j]; char tn[64];
            memcpy(tn, ds->name[j], 64); memcpy(ds->name[j], ds->name[j - 1], 64); memcpy(ds->name[j - 1], tn, 64);
            ds->d[j] = ds->d[j - 1]; ds->d[j - 1] = td;
        }
    OMXC_POST(ds->n > 0 && ds->n <= WRITER_DOMAINS_MAX);
    return S_OK;
}

/** The open domain called by the first len bytes of name.
 * PRE: ds open; name holds len bytes.
 * POST: that domain, or NULL when ds holds none of that name. */
static omx_domain *wdomain_named(const wdomains *ds, const char *name, size_t len)
{
    omx_domain *d = NULL;
    int at = -1;
    OMXC_PRE(ds && (name || len == 0));
    for (int i = 0; i < ds->n && !d; i++)
        if (strlen(ds->name[i]) == len && strncmp(ds->name[i], name, len) == 0) {
            d = ds->d[i];
            at = i;
        }
    OMXC_POST(d ? at >= 0 && ds->d[at] == d : at < 0);
    return d;
}

/** The items of one word column.
 * PRE: ds open; tbl, col and set given (tbl.col not in PQDB_WORD_COLUMNS: the set is empty).
 * POST: S_OK and set holds the column's items, at most MAX_ITEMS, a pattern expanded to every item of its domain that
 * matches it; S_CONTRACT (contract.item.absent) when an item, or every match of a pattern, is not in its domain. */
static int column_items(const wdomains *ds, const char *tbl, const char *col, item_set *set, pqdb_error *err)
{
    OMXC_PRE(ds && tbl && col && set);
    set->n = 0;
    for (size_t c = 0; c < sizeof PQDB_WORD_COLUMNS / sizeof PQDB_WORD_COLUMNS[0]; c++) {
        const char *p;
        if (strcmp(PQDB_WORD_COLUMNS[c].tbl, tbl) != 0 || strcmp(PQDB_WORD_COLUMNS[c].col, col) != 0)
            continue;
        for (p = PQDB_WORD_COLUMNS[c].items; *p;) {
            const char *colon = strchr(p, ':'), *end = strchr(p, ' ');
            omx_domain *d;
            char item[96];
            int found = 0;
            if (!end) end = p + strlen(p);
            d = wdomain_named(ds, p, (size_t)(colon - p));
            snprintf(item, sizeof item, "%.*s", (int)(end - colon - 1), colon + 1);
            for (int k = 0, n = omx_domain_item_count(d); k < n; k++) {
                const char *name = omx_domain_item_at(d, k);
                if (strchr(item, '*') ? fnmatch(item, name, 0) != 0 : strcmp(item, name) != 0)
                    continue;
                if (set->n >= MAX_ITEMS)
                    return fail(err, S_NOT_A_STORE, "%s.%s has more than %d items", tbl, col, MAX_ITEMS);
                set->it[set->n].d = d;
                snprintf(set->it[set->n].item, sizeof set->it[set->n].item, "%s", name);
                set->n++;
                found = 1;
            }
            if (!found) {
                if (err) {
                    err->code = "contract.item.absent";
                    snprintf(err->message, sizeof err->message, "the %.*s domain holds no item %s", (int)(colon - p), p, item);
                }
                return S_CONTRACT;
            }
            p = *end ? end + 1 : end;
        }
    }
    OMXC_POST(set->n >= 0 && set->n <= MAX_ITEMS);
    return S_OK;
}

/** The item names of a column, ", "-joined and sorted, as the Python's Checker.describe says them.
 * PRE: set holds 0 to MAX_ITEMS items; out holds size bytes, size >= 1.
 * POST: out the names, NUL-terminated inside its size (truncated when longer). */
static void describe(const item_set *set, char *out, size_t size)
{
    const char *names[MAX_ITEMS];
    size_t at = 0;
    int n;
    OMXC_PRE(set && set->n >= 0 && set->n <= MAX_ITEMS && out && size >= 1);
    n = set->n;
    for (int i = 0; i < n; i++)
        names[i] = set->it[i].item;
    for (int i = 1; i < n; i++)
        for (int j = i; j > 0 && strcmp(names[j - 1], names[j]) > 0; j--) { const char *t = names[j]; names[j] = names[j - 1]; names[j - 1] = t; }
    out[0] = 0;
    for (int i = 0; i < n && at < size; i++)
        at += (size_t)snprintf(out + at, size - at, "%s%s", i ? ", " : "", names[i]);
    OMXC_POST(memchr(out, 0, size) != NULL);
}

/** The qsort order of word rows: by table, column, domain, then item.
 * PRE: a and b word rows, every field a string.
 * POST: < 0, 0 or > 0 as a sorts before, with or after b; 0 only when the items are equal too. */
static int word_row_cmp(const void *a, const void *b)
{
    const word_row *x = a, *y = b;
    int c;
    OMXC_PRE(x && y && x->tbl && y->tbl && x->col && y->col && x->domain && y->domain && x->item && y->item);
    if (!(c = strcmp(x->tbl, y->tbl)) && !(c = strcmp(x->col, y->col)) && !(c = strcmp(x->domain, y->domain)))
        c = strcmp(x->item, y->item);
    OMXC_POST(c != 0 || strcmp(x->item, y->item) == 0);
    return c;
}

/** The word check rows, written from the work space write_words gives (see the definition). */
static int write_words_rows(sqlite3 *h, const char *path, const wdomains *ds, word_row *rows, item_set *sets, pqdb_error *err);

/** The word check rows of a layer (the Python's _words).
 * PRE: h in a write transaction; ds open.
 * POST: S_OK, h still in it, store_domain holds each domain at its version and word_check every (table, column, domain,
 * item) of the word columns, once each, in sorted order; or a refusal. */
static int write_words(sqlite3 *h, const char *path, const wdomains *ds, pqdb_error *err)
{
    enum { NCOLS = sizeof PQDB_WORD_COLUMNS / sizeof PQDB_WORD_COLUMNS[0] };
    word_row *rows;
    item_set *sets;
    int st;
    OMXC_PRE(IN_WRITE_TXN(h) && path && ds && ds->n > 0);
    rows = calloc(WORD_ROWS_MAX, sizeof *rows);
    sets = calloc(NCOLS, sizeof *sets);   /* the rows point into these: freed when the rows are written */
    st = write_words_rows(h, path, ds, rows, sets, err);
    free(rows);
    free(sets);
    OMXC_POST(PQDB_STATUS(st) && (st != S_OK || IN_WRITE_TXN(h)));
    return st;
}

/** The body of write_words, over its work space.
 * PRE: h in a write transaction; ds open; rows WORD_ROWS_MAX rows and sets one set per word column, or either NULL
 * (out of memory: refused).
 * POST: S_OK, h still in it, the rows write_words names written, at least one word_check row; or a refusal. */
static int write_words_rows(sqlite3 *h, const char *path, const wdomains *ds, word_row *rows, item_set *sets, pqdb_error *err)
{
    int n = 0, st, k = 0;
    sqlite3_stmt *ins = NULL;
    OMXC_PRE(IN_WRITE_TXN(h) && path && ds);
    if (!rows || !sets)
        return fail(err, S_UNREADABLE, "out of memory");
    for (size_t c = 0; c < sizeof PQDB_WORD_COLUMNS / sizeof PQDB_WORD_COLUMNS[0]; c++) {
        if ((st = column_items(ds, PQDB_WORD_COLUMNS[c].tbl, PQDB_WORD_COLUMNS[c].col, &sets[c], err)) != S_OK)
            return st;
        for (int i = 0; i < sets[c].n; i++) {
            const char *dname = NULL;
            for (int j = 0; j < ds->n; j++)
                if (ds->d[j] == sets[c].it[i].d) dname = ds->name[j];
            if (n >= WORD_ROWS_MAX)
                return fail(err, S_NOT_A_STORE, "the word columns hold more than %d items", WORD_ROWS_MAX);
            rows[n++] = (word_row){ PQDB_WORD_COLUMNS[c].tbl, PQDB_WORD_COLUMNS[c].col, dname, sets[c].it[i].item };
        }
    }
    qsort(rows, (size_t)n, sizeof rows[0], word_row_cmp);
    if ((st = exec_sql(h, "DELETE FROM word_check; DELETE FROM store_domain;", path, "the word check", err)) != S_OK)
        return st;
    if (sqlite3_prepare_v2(h, "INSERT INTO store_domain (domain, version) VALUES (?, ?)", -1, &ins, NULL) != SQLITE_OK)
        return fail(err, S_SCHEMA_REFUSED, "%s: store_domain: %s", path, sqlite3_errmsg(h));
    for (int i = 0; i < ds->n; i++) {
        sqlite3_bind_text(ins, 1, ds->name[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(ins, 2, omx_domain_version(ds->d[i]), -1, SQLITE_STATIC);
        if (sqlite3_step(ins) != SQLITE_DONE) { sqlite3_finalize(ins); return fail(err, S_SCHEMA_REFUSED, "%s: store_domain: %s", path, sqlite3_errmsg(h)); }
        sqlite3_reset(ins);
    }
    sqlite3_finalize(ins);
    if (sqlite3_prepare_v2(h, "INSERT INTO word_check (tbl, col, domain, item) VALUES (?, ?, ?, ?)", -1, &ins, NULL) != SQLITE_OK)
        return fail(err, S_SCHEMA_REFUSED, "%s: word_check: %s", path, sqlite3_errmsg(h));
    for (int i = 0; i < n; i++) {
        if (i && word_row_cmp(&rows[i - 1], &rows[i]) == 0)
            continue;   /* a set: an item named twice for one column is one row */
        sqlite3_bind_text(ins, 1, rows[i].tbl, -1, SQLITE_STATIC);
        sqlite3_bind_text(ins, 2, rows[i].col, -1, SQLITE_STATIC);
        sqlite3_bind_text(ins, 3, rows[i].domain, -1, SQLITE_STATIC);
        sqlite3_bind_text(ins, 4, rows[i].item, -1, SQLITE_STATIC);
        if (sqlite3_step(ins) != SQLITE_DONE) { sqlite3_finalize(ins); return fail(err, S_SCHEMA_REFUSED, "%s: word_check: %s", path, sqlite3_errmsg(h)); }
        sqlite3_reset(ins);
        k++;
    }
    sqlite3_finalize(ins);
    if (k == 0)
        return fail(err, S_NOT_A_STORE, "the word columns name no item");
    OMXC_POST(k > 0 && k <= n && IN_WRITE_TXN(h));
    return S_OK;
}

/** The file of a scope's layer.
 * PRE: out holds size bytes, size >= 1; place NULL or its layer NULL for the production places.
 * POST: S_OK and out the layer's file, a non-empty path; or a refusal (too long, no home, an unknown scope). */
static int layer_of(pqdb_scope scope, const pqdb_place *place, char *out, size_t size, pqdb_error *err)
{
    OMXC_PRE(out && size >= 1);
    if (place && place->layer) {
        if (snprintf(out, size, "%s", place->layer) >= (int)size)
            return fail(err, S_UNREADABLE, "%s: the path is too long", place->layer);
        OMXC_POST(strcmp(out, place->layer) == 0);
        return S_OK;
    }
    if (scope == PQDB_SCOPE_SYSTEM) {
        snprintf(out, size, "%s", SYSTEM_PATH);
        OMXC_POST(out[0] == '/');
        return S_OK;
    }
    if (scope == PQDB_SCOPE_USER) {
        struct passwd *pw = getpwuid(geteuid());
        if (!pw || !pw->pw_dir || strlen(pw->pw_dir) + sizeof USER_SUFFIX > size)
            return fail(err, S_UNREADABLE, "no home directory in the password database for the effective user");
        snprintf(out, size, "%s" USER_SUFFIX, pw->pw_dir);
        OMXC_POST(out[0] != 0);
        return S_OK;
    }
    return fail(err, S_UNREADABLE, "unknown scope %d", (int)scope);
}

/** Open an existing layer to write it.
 * PRE: path an existing file; out given.
 * POST: S_OK and *out the layer opened read-write in autocommit with foreign keys on, at PQDB_SCHEMA_VERSION (an older
 * one migrated first, as the reader does), and a user layer; or a refusal and *out NULL. */
static int writer_open_layer(const char *path, const char *cdir, sqlite3 **out, pqdb_error *err)
{
    sqlite3 *h = NULL;
    int v = 0, got = 0, st, layer = -1;
    OMXC_PRE(path && out);
    *out = NULL;
    for (int pass = 0; pass < 2; pass++) {
        if (sqlite3_open_v2(path, &h, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
            st = fail(err, S_NOT_A_STORE, "%s: %s", path, h ? sqlite3_errmsg(h) : "out of memory");
            sqlite3_close(h);
            return st;
        }
        sqlite3_extended_result_codes(h, 1);
        sqlite3_busy_timeout(h, BUSY_MS);
        if (one_int(h, "PRAGMA user_version", &v, &got) != SQLITE_OK) {
            st = fail(err, S_NOT_A_STORE, "%s: %s", path, sqlite3_errmsg(h));
            sqlite3_close(h);
            return st;
        }
        if (v == 0) { sqlite3_close(h); return fail(err, S_NOT_A_STORE, "%s: user_version 0: not a qualification store", path); }
        if (v == PQDB_SCHEMA_VERSION || pass == 1)
            break;
        sqlite3_close(h);
        h = NULL;
        if (v > PQDB_SCHEMA_VERSION)
            return fail(err, S_SCHEMA_OTHER, "%s: user_version %d, this writer writes %d", path, v, PQDB_SCHEMA_VERSION);
        if ((st = migrate_user(path, v, cdir, NULL, err)) != S_OK)
            return st;
    }
    if (v != PQDB_SCHEMA_VERSION) {
        sqlite3_close(h);
        return fail(err, S_SCHEMA_OTHER, "%s: user_version %d, this writer writes %d", path, v, PQDB_SCHEMA_VERSION);
    }
    if (one_int(h, "SELECT user_layer FROM store_info", &layer, &got) != SQLITE_OK || !got || layer != 1) {
        sqlite3_close(h);
        return fail(err, S_NOT_A_USER_LAYER, "%s: store_info does not say a user layer", path);
    }
    if ((st = exec_sql(h, "PRAGMA foreign_keys = ON", path, "foreign keys", err)) != S_OK) {
        sqlite3_close(h);
        return st;
    }
    *out = h;
    OMXC_POST(*out && sqlite3_get_autocommit(*out) && v == PQDB_SCHEMA_VERSION && layer == 1);
    return S_OK;
}

typedef int (*layer_write_fn)(sqlite3 *h, const char *path, void *ctx, pqdb_error *err);

/** One write of a layer, in ONE transaction.
 * PRE: path the layer's file; write the step to run.
 * POST: S_OK and write(ctx) committed on the layer: an existing one opened (and migrated) then BEGIN IMMEDIATE; a missing
 * one made from the DDL in a temporary file beside it and renamed over the name, so a reader never sees half a layer.
 * Or a refusal, and nothing written, not even the file. */
static int layer_write(const char *path, const char *cdir, layer_write_fn write, void *ctx, pqdb_error *err)
{
    char dir[4096], tmp[4200], ver[64];
    sqlite3 *h = NULL;
    int st, e, made = 0, fd;
    char *slash;
    OMXC_PRE(path && *path && write);
    if (exists(path, &e)) {
        if ((st = writer_open_layer(path, cdir, &h, err)) != S_OK)
            return st;
        if ((st = exec_sql(h, "BEGIN IMMEDIATE", path, "begin", err)) == S_OK) {
            st = write(h, path, ctx, err);
            if (st == S_OK && (st = exec_sql(h, "COMMIT", path, "commit", err)) != S_OK)
                st = fail(err, S_SCHEMA_REFUSED, "%s: %s", path, sqlite3_errmsg(h));
            if (st != S_OK)
                sqlite3_exec(h, "ROLLBACK", NULL, NULL, NULL);
        }
        sqlite3_close(h);
        OMXC_POST(PQDB_STATUS(st));
        return st;
    }
    if (e != ENOENT && e != ENOTDIR)
        return fail(err, S_UNREADABLE, "%s: %s", path, strerror(e));
    snprintf(dir, sizeof dir, "%s", path);
    slash = strrchr(dir, '/');
    if (slash) *slash = 0; else snprintf(dir, sizeof dir, ".");
    for (char *p = dir + 1; ; p++) {   /* mkdir -p, remembering whether the last one was made (to undo on a refusal) */
        char c = *p;
        if (c != '/' && c != 0)
            continue;
        *p = 0;
        if (mkdir(dir, 0755) == 0) made = 1;
        else if (errno != EEXIST) { st = fail(err, S_UNREADABLE, "%s: %s", dir, strerror(errno)); *p = c; return st; }
        else made = 0;
        *p = c;
        if (!c) break;
    }
    if (snprintf(tmp, sizeof tmp, "%s/.qualification-XXXXXX.tmp", dir) >= (int)sizeof tmp)
        return fail(err, S_UNREADABLE, "%s: the path is too long", dir);
    if ((fd = mkstemps(tmp, 4)) < 0)
        return fail(err, S_UNREADABLE, "%s: %s", dir, strerror(errno));
    close(fd);
    unlink(tmp);
    if (sqlite3_open_v2(tmp, &h, SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE, NULL) != SQLITE_OK) {
        st = fail(err, S_UNREADABLE, "%s: %s", tmp, h ? sqlite3_errmsg(h) : "out of memory");
        goto undo;
    }
    sqlite3_extended_result_codes(h, 1);
    snprintf(ver, sizeof ver, "PRAGMA user_version = %d", PQDB_SCHEMA_VERSION);
    if ((st = exec_sql(h, "PRAGMA page_size = 4096", tmp, "page size", err)) != S_OK ||
        (st = exec_sql(h, "PRAGMA journal_mode = DELETE", tmp, "journal mode", err)) != S_OK ||
        (st = exec_sql(h, "PRAGMA foreign_keys = ON", tmp, "foreign keys", err)) != S_OK ||
        (st = exec_sql(h, PQDB_DDL, tmp, "the DDL", err)) != S_OK ||
        (st = exec_sql(h, "BEGIN", tmp, "begin", err)) != S_OK ||
        (st = exec_sql(h, "INSERT INTO store_info (one, user_layer, record_schema, built_from) VALUES (1, 1, '"
                       RECORD_SCHEMA "', NULL)", tmp, "store_info", err)) != S_OK)
        goto undo;
    if ((st = write(h, path, ctx, err)) != S_OK)
        goto undo;
    if ((st = exec_sql(h, "COMMIT", tmp, "commit", err)) != S_OK || (st = exec_sql(h, ver, tmp, "user_version", err)) != S_OK)
        goto undo;
    sqlite3_close(h);
    h = NULL;
    if (rename(tmp, path) != 0) {
        st = fail(err, S_UNREADABLE, "%s: %s", path, strerror(errno));
        goto undo;
    }
    OMXC_POST(exists(path, &e));
    return S_OK;
undo:
    if (h) sqlite3_close(h);
    unlink(tmp);
    {
        char j[4300];
        snprintf(j, sizeof j, "%s-journal", tmp);
        unlink(j);
    }
    if (made)
        rmdir(dir);
    OMXC_POST(st != S_OK && PQDB_STATUS(st));
    return st;
}

typedef struct {
    const wdomains *ds;
    const char *format, *uri, *host, *reason, *at;
    int n;
    const char *const *path, *const *sha256;
} nf_job;

/** The rows of a record with no figures (the Python's put_no_figures write()).
 * PRE: h in a write transaction; ctx an nf_job of n >= 1 files.
 * POST: S_OK, h still in it: the word check rows, the plugin's earlier no-figures record of the host removed and this
 * one inserted with its files in order, scheme file/1; or a refusal (schema-refused). */
static int nf_write(sqlite3 *h, const char *path, void *ctx, pqdb_error *err)
{
    const nf_job *j = ctx;
    sqlite3_stmt *st = NULL;
    sqlite3_int64 nf;
    int s;
    OMXC_PRE(IN_WRITE_TXN(h) && j && j->n >= 1 && j->path && j->sha256);
    if ((s = write_words(h, path, j->ds, err)) != S_OK)
        return s;
    if (sqlite3_prepare_v2(h, "DELETE FROM no_figures WHERE format = ? AND uri = ? AND host = ?", -1, &st, NULL) != SQLITE_OK)
        goto refused;
    sqlite3_bind_text(st, 1, j->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, j->uri, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, j->host, -1, SQLITE_STATIC);
    if (sqlite3_step(st) != SQLITE_DONE)
        goto refused;
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(h, "INSERT INTO no_figures (format, uri, host, reason, at) VALUES (?, ?, ?, ?, ?)", -1, &st, NULL) != SQLITE_OK)
        goto refused;
    sqlite3_bind_text(st, 1, j->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, j->uri, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, j->host, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 4, j->reason, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 5, j->at, -1, SQLITE_STATIC);
    if (sqlite3_step(st) != SQLITE_DONE)
        goto refused;
    sqlite3_finalize(st);
    nf = sqlite3_last_insert_rowid(h);
    if (sqlite3_prepare_v2(h, "INSERT INTO no_figures_file (nf_id, ord, path, sha256, scheme) VALUES (?, ?, ?, ?, ?)", -1, &st, NULL) != SQLITE_OK)
        goto refused;
    for (int i = 0; i < j->n; i++) {
        sqlite3_bind_int64(st, 1, nf);
        sqlite3_bind_int(st, 2, i);
        sqlite3_bind_text(st, 3, j->path[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, j->sha256[i], -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 5, FILE_SCHEME_WHOLE, -1, SQLITE_STATIC);
        if (sqlite3_step(st) != SQLITE_DONE)
            goto refused;
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    OMXC_POST(IN_WRITE_TXN(h));
    return S_OK;
refused:
    s = fail(err, S_SCHEMA_REFUSED, "no_figures: %s", sqlite3_errmsg(h));
    sqlite3_finalize(st);
    return s;
}

/** The word check of one value of a column.
 * PRE: ds open; tbl.col a word column; code a refusal status.
 * POST: S_OK when word is one of the column's items (or an adapter code it takes); else `code` naming the items, or the
 * column's own refusal. */
static int check_value(const wdomains *ds, const char *tbl, const char *col, const char *word, int code, pqdb_error *err)
{
    item_set set;
    char names[1024];
    int st;
    OMXC_PRE(ds && tbl && col && code < 0 && code >= S_LAST);
    st = column_items(ds, tbl, col, &set, err);
    if (st == S_OK && !(word && *word && (in_items(&set, word, NULL) || adapter_code_ok(&set, word)))) {
        describe(&set, names, sizeof names);
        if (code == S_NO_FIGURES_REASON)
            st = fail(err, code, "'%s' is no word of %s", word ? word : "", names);
        else
            st = fail(err, code, "%s.%s: '%s' is no word of %s", tbl, col, word ? word : "", names);
    }
    OMXC_POST(PQDB_STATUS(st));
    return st;
}

/* Pre/Post: pqdb.h (PRE and POST there). */
int pqdb_put_no_figures(pqdb_scope scope, const pqdb_place *place, const char *format, const char *uri, const char *host,
                        const char *reason, const char *at, int n, const char *const *path, const char *const *sha256,
                        pqdb_error *err)
{
    char file[4096];
    wdomains ds = { .n = 0 };
    nf_job j = { &ds, format, uri, host, reason, at, n, path, sha256 };
    int st;
    OMXC_PRE((scope == PQDB_SCOPE_USER || scope == PQDB_SCOPE_SYSTEM || (place && place->layer)) &&
             (n < 1 || (path && sha256)));
    if ((st = layer_of(scope, place, file, sizeof file, err)) != S_OK)
        return st;
    if ((st = wdomains_open(place ? place->contract_dir : NULL, &ds, err)) != S_OK)
        return st;
    if (!reason || !*reason)
        st = fail(err, S_NO_FIGURES_REASON, "a record with no figures names the reason its check ended with: none was given");
    else if ((st = check_value(&ds, "no_figures", "reason", reason, S_NO_FIGURES_REASON, err)) != S_OK) {}
    else if ((st = check_value(&ds, "no_figures", "format", format, S_WORD_UNKNOWN, err)) != S_OK) {}
    else if ((st = check_value(&ds, "no_figures", "host", host, S_WORD_UNKNOWN, err)) != S_OK) {}
    else if (n <= 0 || !path || !sha256)
        st = fail(err, S_FILES_EMPTY, "the files of a record with no figures, in byte order of the path");
    else if (!uri || !at)
        st = fail(err, S_FIELD_TYPE, "a record with no figures names its uri and the time its check ended");
    else {
        for (int i = 0; i < n && st == S_OK; i++) {
            if (!path[i] || !sha256[i])
                st = fail(err, S_FIELD_TYPE, "file %d has no path or no sha256", i);
            else if (i && strcmp(path[i - 1], path[i]) > 0)
                st = fail(err, S_FILES_UNORDERED, "the files of a record with no figures, in byte order of the path");
        }
        if (st == S_OK)
            st = layer_write(file, place ? place->contract_dir : NULL, nf_write, &j, err);
    }
    wdomains_close(&ds);
    OMXC_POST(PQDB_STATUS(st) && ds.n == 0);
    return st;
}

typedef struct { const char *sha256, *format, *uri, *offer, *host_class; } del_job;

/** The delete of one record.
 * PRE: h in a write transaction; ctx a del_job, every field given.
 * POST: S_OK, h still in it: the record of the key gone, and its plugin row when no record of it is left; or a refusal
 * (schema-refused). */
static int del_write(sqlite3 *h, const char *path, void *ctx, pqdb_error *err)
{
    const del_job *j = ctx;
    sqlite3_stmt *st = NULL;
    sqlite3_int64 pid = 0;
    int have = 0, s;
    (void)path;
    OMXC_PRE(IN_WRITE_TXN(h) && j && j->sha256 && j->format && j->uri && j->offer && j->host_class);
    if (sqlite3_prepare_v2(h, "SELECT plugin_id FROM plugin WHERE sha256 = ? AND format = ? AND uri = ?", -1, &st, NULL) != SQLITE_OK)
        goto refused;
    sqlite3_bind_text(st, 1, j->sha256, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 2, j->format, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, j->uri, -1, SQLITE_STATIC);
    if ((s = sqlite3_step(st)) == SQLITE_ROW) { pid = sqlite3_column_int64(st, 0); have = 1; }
    else if (s != SQLITE_DONE) goto refused;
    sqlite3_finalize(st);
    st = NULL;
    if (!have)
        return S_OK;
    if (sqlite3_prepare_v2(h, "DELETE FROM record WHERE plugin_id = ? AND offer = ? AND host_class = ?", -1, &st, NULL) != SQLITE_OK)
        goto refused;
    sqlite3_bind_int64(st, 1, pid);
    sqlite3_bind_text(st, 2, j->offer, -1, SQLITE_STATIC);
    sqlite3_bind_text(st, 3, j->host_class, -1, SQLITE_STATIC);
    if (sqlite3_step(st) != SQLITE_DONE)
        goto refused;
    sqlite3_finalize(st);
    if (sqlite3_prepare_v2(h, "DELETE FROM plugin WHERE plugin_id = ?1 AND NOT EXISTS (SELECT 1 FROM record WHERE plugin_id = ?1)",
                           -1, &st, NULL) != SQLITE_OK)
        goto refused;
    sqlite3_bind_int64(st, 1, pid);
    if (sqlite3_step(st) != SQLITE_DONE)
        goto refused;
    sqlite3_finalize(st);
    OMXC_POST(IN_WRITE_TXN(h));
    return S_OK;
refused:
    s = fail(err, S_SCHEMA_REFUSED, "record: %s", sqlite3_errmsg(h));
    sqlite3_finalize(st);
    return s;
}

/* Pre/Post: pqdb.h (PRE and POST there). */
int pqdb_delete(pqdb_scope scope, const pqdb_place *place, const char *sha256, const char *format, const char *uri,
                const char *offer, const char *host_class, pqdb_error *err)
{
    char file[4096];
    del_job j = { sha256, format, uri, offer, host_class };
    int st, e;
    size_t len = sha256 ? strlen(sha256) : 0;
    OMXC_PRE(scope == PQDB_SCOPE_USER || scope == PQDB_SCOPE_SYSTEM || (place && place->layer));
    if (len != 64 || strspn(sha256, "0123456789abcdef") != 64)
        st = fail(err, S_FIELD_TYPE, "--sha256: '%s' is not 64 lower-case hex digits", sha256 ? sha256 : "");
    else if (!format || !uri || !offer || !host_class)
        st = fail(err, S_FIELD_TYPE, "a record's key is its sha256, format, uri, offer and host class: one is missing");
    else if ((st = layer_of(scope, place, file, sizeof file, err)) != S_OK) {}
    else if (!exists(file, &e))
        st = S_OK;   /* no layer, no record: nothing to delete, and no error */
    else
        st = layer_write(file, place ? place->contract_dir : NULL, del_write, &j, err);
    OMXC_POST(PQDB_STATUS(st));
    return st;
}

/* ==== the writer: a record with figures (section 6.1), the C twin of tools/qualification_db.py's put ====
 * The record is walked through PQ_RECORD (src/pqdb_record_map.h, RECORD rendered: the one mapping), into a tree of rows
 * built and refused exactly as the Python's Emitter builds and refuses them, then inserted depth first in the same
 * order, so the rowids (record_id, reason_id) are the same and a layer either writer makes is the same database. */

/* a column's value: t 0 NULL, 1 integer, 2 real, 3 text (s, sl bytes) */
typedef struct { const char *col; int t; long long i; double d; const char *s; size_t sl; } pcol;
typedef struct prow prow;
struct prow { const char *table; pcol *c; int nc, cc; const pq_node *link; prow **k; int nk, ck; };

/** A new row.
 * PRE: table a table's name.
 * POST: an empty row of table (no column, no kid), or NULL out of memory. */
static prow *prow_new(const char *table)
{
    prow *r;
    OMXC_PRE(table && *table);
    r = calloc(1, sizeof *r);
    if (r) r->table = table;
    OMXC_POST(!r || (r->table == table && r->nc == 0 && r->nk == 0));
    return r;
}
/** Free a row and its tree.
 * PRE: r NULL (a no-op) or a row of prow_new, its counts inside their capacities.
 * POST: none observable: r, its columns and every kid are freed. */
static void prow_free(prow *r)
{
    if (!r) return;
    OMXC_PRE(r->nk >= 0 && r->nk <= r->ck && r->nc >= 0 && r->nc <= r->cc);
    for (int i = 0; i < r->nk; i++) prow_free(r->k[i]);
    free(r->k);
    free(r->c);
    free(r);
}
/** Set a column of a row, as a dict's item.
 * PRE: r a row; col a column's name; t 0 NULL, 1 integer, 2 real, 3 text (s, sl bytes).
 * POST: 0 and col holds the value (an earlier value of it replaced in its place); -1 out of memory, r unchanged. */
static int prow_set(prow *r, const char *col, int t, long long i, double d, const char *s, size_t sl)
{
    int at;
    OMXC_PRE(r && col && t >= 0 && t <= 3 && (t != 3 || s));
    for (at = 0; at < r->nc && strcmp(r->c[at].col, col) != 0; at++) {}
    if (at == r->nc) {
        if (r->nc == r->cc) {
            int cc = r->cc ? r->cc * 2 : 16;
            pcol *nc = realloc(r->c, (size_t)cc * sizeof *nc);
            if (!nc) return -1;
            r->c = nc; r->cc = cc;
        }
        r->nc++;
    }
    r->c[at] = (pcol){ col, t, i, d, s, sl };
    OMXC_POST(at < r->nc && r->c[at].col == col && r->c[at].t == t);
    return 0;
}
/** A column of a row.
 * PRE: r a row; col a column's name.
 * POST: the column col of r, or NULL when r has none. */
static const pcol *prow_get(const prow *r, const char *col)
{
    const pcol *c = NULL;
    OMXC_PRE(r && col);
    for (int i = 0; i < r->nc && !c; i++)
        if (strcmp(r->c[i].col, col) == 0) c = &r->c[i];
    OMXC_POST(!c || strcmp(c->col, col) == 0);
    return c;
}
/** Give a row a kid.
 * PRE: p a row; kid a row no other row holds.
 * POST: 0 and kid appended to p's kids (p owns it now); -1 out of memory (kid not taken). */
static int prow_kid(prow *p, prow *kid)
{
    OMXC_PRE(p && kid && p != kid);
    if (p->nk == p->ck) {
        int ck = p->ck ? p->ck * 2 : 8;
        prow **nk = realloc(p->k, (size_t)ck * sizeof *nk);
        if (!nk) return -1;
        p->k = nk; p->ck = ck;
    }
    p->k[p->nk++] = kid;
    OMXC_POST(p->nk <= p->ck && p->k[p->nk - 1] == kid);
    return 0;
}

/* where the leaves go: the rows of the scope's tables (the record and the plugin, or one row), and the row that takes
 * the scope's kids */
typedef struct { prow *tab[2]; int ntab; prow *kids; } pscope;

enum { NWORDCOLS = sizeof PQDB_WORD_COLUMNS / sizeof PQDB_WORD_COLUMNS[0] };
typedef struct { const wdomains *ds; pqdb_error *err; item_set *sets; char done[NWORDCOLS]; } pemit;

/** The word column of a table's column.
 * PRE: tbl and col names.
 * POST: the index of tbl.col in PQDB_WORD_COLUMNS, or -1 when it is no word column. */
static int word_col(const char *tbl, const char *col)
{
    int at = -1;
    OMXC_PRE(tbl && col);
    for (int c = 0; c < NWORDCOLS && at < 0; c++)
        if (strcmp(PQDB_WORD_COLUMNS[c].tbl, tbl) == 0 && strcmp(PQDB_WORD_COLUMNS[c].col, col) == 0)
            at = c;
    OMXC_POST(at >= -1 && at < NWORDCOLS);
    return at;
}

/** Whether a word is one of a word column's items. The column's items are resolved once per write.
 * PRE: c a word column (0 <= c < NWORDCOLS); word and ok given; desc NULL or dn bytes, dn >= 1.
 * POST: S_OK, *ok whether word is one of its items' (or an adapter code it takes), the items named in desc when not;
 * or the column's refusal. */
static int word_ok(pemit *e, int c, const char *word, int *ok, char *desc, size_t dn)
{
    int st;
    OMXC_PRE(e && c >= 0 && c < NWORDCOLS && word && ok && (!desc || dn >= 1));
    if (!e->done[c]) {
        if ((st = column_items(e->ds, PQDB_WORD_COLUMNS[c].tbl, PQDB_WORD_COLUMNS[c].col, &e->sets[c], e->err)) != S_OK)
            return st;
        e->done[c] = 1;
    }
    *ok = in_items(&e->sets[c], word, NULL) || adapter_code_ok(&e->sets[c], word);
    if (!*ok && desc)
        describe(&e->sets[c], desc, dn);
    OMXC_POST(e->done[c] && (*ok == 0 || *ok == 1));
    return S_OK;
}

/** A refusal of the record, as the Python's Emitter.refuse words it: `record: <path>: <why>`.
 * PRE: code a refusal status; fmt a format for the arguments.
 * POST: code, and err (when given) holds its name and the message. */
static int prefuse(pqdb_error *err, int code, const char *path, const char *fmt, ...)
{
    char why[200];
    va_list ap;
    int st;
    OMXC_PRE(code < 0 && code >= S_LAST && fmt);
    va_start(ap, fmt);
    vsnprintf(why, sizeof why, fmt, ap);
    va_end(ap);
    st = fail(err, code, "record: %s: %s", path && *path ? path : "(root)", why);
    OMXC_POST(st == code);
    return st;
}

/** The path of a field under its object's path.
 * PRE: out holds n bytes, n >= 1; key a field's name; path NULL or "" at the root.
 * POST: out `<path>.<key>`, or key at the root, NUL-terminated inside n (truncated when longer). */
static void subpath(char *out, size_t n, const char *path, const char *key)
{
    OMXC_PRE(out && n >= 1 && key);
    if (path && *path) snprintf(out, n, "%s.%s", path, key);
    else snprintf(out, n, "%s", key);
    OMXC_POST(memchr(out, 0, n) != NULL);
}

/** Set a column of the scope's row of a table.
 * PRE: e and s given, s holding one or two rows; table and col names.
 * POST: S_OK and the column set in the scope's row of table; a refusal when the map names a table the scope has not (a
 * fault of the rendering, never of the record) or out of memory. */
static int scope_set(pemit *e, pscope *s, const char *table, const char *col, int t, long long i, double d, const char *str, size_t sl)
{
    int st = 1;   /* no status yet (a status is 0 or negative) */
    OMXC_PRE(e && s && s->ntab >= 1 && s->ntab <= 2 && table && col);
    for (int k = 0; k < s->ntab && st == 1; k++)
        if (strcmp(s->tab[k]->table, table) == 0)
            st = prow_set(s->tab[k], col, t, i, d, str, sl) == 0 ? S_OK : fail(e->err, S_UNREADABLE, "out of memory");
    if (st == 1)
        st = fail(e->err, S_SCHEMA_REFUSED, "record: the record map writes %s.%s where no %s row is", table, col, table);
    OMXC_POST(PQDB_STATUS(st));
    return st;
}

/** A value emitted by its node's kind (see the definition). */
static int p_emit(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path);
/** An object emitted (see the definition). */
static int p_obj(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path);

/** Whether a value is of a leaf's kind, as the Python's _type_ok says (a bool is no int; an int is a real).
 * PRE: v a value.
 * POST: 1 when it is, else 0. */
static int kind_ok(int kind, const pj *v)
{
    int ok;
    OMXC_PRE(v != NULL);
    switch (kind) {
    case PQ_K_BOOL: ok = v->t == PJ_TRUE || v->t == PJ_FALSE; break;
    case PQ_K_INT: ok = v->t == PJ_INT; break;
    case PQ_K_REAL: ok = v->t == PJ_INT || v->t == PJ_REAL; break;
    default: ok = v->t == PJ_STR; break;
    }
    OMXC_POST(ok == 0 || ok == 1);
    return ok;
}
/** The name of a leaf's kind, as a refusal says it.
 * PRE: kind a PQ_K_* (any other is text).
 * POST: "bool", "int", "real" or "text". */
static const char *kind_name(int kind)
{
    const char *name;
    OMXC_PRE(kind == PQ_K_TEXT || kind == PQ_K_INT || kind == PQ_K_REAL || kind == PQ_K_BOOL);
    name = kind == PQ_K_BOOL ? "bool" : kind == PQ_K_INT ? "int" : kind == PQ_K_REAL ? "real" : "text";
    OMXC_POST(name && *name);
    return name;
}

/** A leaf emitted.
 * PRE: n a leaf, a Present or a Sentence; v its value; e and s given.
 * POST: S_OK and the value checked (type, scheme, word) and set in the scope's row; or the Python's refusal of it
 * (field-type, file-scheme-unknown, word-unknown). */
static int p_leaf(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path)
{
    char got[96], desc[1024];
    int c, ok, st;
    OMXC_PRE(e && n && v && s && (n->type == PQ_N_LEAF || n->type == PQ_N_PRESENT || n->type == PQ_N_SENTENCE));
    if (n->type == PQ_N_SENTENCE)
        return S_OK;
    if (n->type == PQ_N_PRESENT) {
        if (v->t != PJ_STR || v->slen == 0)
            return prefuse(e->err, S_FIELD_TYPE, path, "expected non-empty text");
        return scope_set(e, s, n->table, n->col, 1, 1, 0, NULL, 0);
    }
    if (v->t == PJ_NULL && n->nullable)
        return scope_set(e, s, n->table, n->col, 0, 0, 0, NULL, 0);
    if (!kind_ok(n->kind, v)) {
        pj_dump(v, got, sizeof got);
        return prefuse(e->err, S_FIELD_TYPE, path, "expected %s, got %s", kind_name(n->kind), got);
    }
    if (n->schemes) {
        size_t l = strlen(v->s);
        const char *p = n->schemes;
        int found = 0;
        while (*p && !found) {
            const char *sp = strchr(p, ' ');
            size_t w = sp ? (size_t)(sp - p) : strlen(p);
            found = w == l && strncmp(p, v->s, l) == 0 && l == v->slen;
            p += w + (sp ? 1 : 0);
        }
        if (!found) {
            char names[128];
            size_t at = 0;
            for (p = n->schemes; *p && at < sizeof names - 2; p++)
                at += (size_t)snprintf(names + at, sizeof names - at, *p == ' ' ? ", " : "%c", *p);
            return prefuse(e->err, S_FILE_SCHEME, path, "'%s' is no scheme of plugin-db's pin.h: %s", v->s, names);
        }
    }
    if (v->t == PJ_STR && (c = word_col(n->table, n->col)) >= 0) {
        if ((st = word_ok(e, c, v->s, &ok, desc, sizeof desc)) != S_OK)
            return st;
        if (!ok)
            return prefuse(e->err, S_WORD_UNKNOWN, path, "'%s' is no word of %s", v->s, desc);
    }
    switch (v->t) {
    case PJ_TRUE: st = scope_set(e, s, n->table, n->col, 1, 1, 0, NULL, 0); break;
    case PJ_FALSE: st = scope_set(e, s, n->table, n->col, 1, 0, 0, NULL, 0); break;
    case PJ_INT: st = scope_set(e, s, n->table, n->col, 1, v->i, 0, NULL, 0); break;
    case PJ_REAL: st = scope_set(e, s, n->table, n->col, 2, 0, v->d, NULL, 0); break;
    default: st = scope_set(e, s, n->table, n->col, 3, 0, 0, v->s, v->slen); break;
    }
    OMXC_POST(PQDB_STATUS(st));
    return st;
}

/** A row of an array (or the one row of a single array): its constant, its ord, its item.
 * PRE: n an array node; el its element; s a scope with a row for kids.
 * POST: S_OK and the row appended to the scope's kids; or the refusal of the row (nothing appended). */
static int p_row(pemit *e, const pq_node *n, pj *el, pscope *s, const char *path, int ord, int with_ord)
{
    prow *r;
    pscope child;
    int st = S_OK, before;
    OMXC_PRE(e && n && n->type == PQ_N_ARR && el && s && s->kids);
    before = s->kids->nk;
    r = prow_new(n->table);
    child = (pscope){ { r }, 1, r };
    if (!r || (n->const_col && prow_set(r, n->const_col, n->const_is_int ? 1 : 3, n->const_int, 0, n->const_text,
                                         n->const_text ? strlen(n->const_text) : 0) != 0) ||
        (with_ord && prow_set(r, "ord", 1, ord, 0, NULL, 0) != 0)) {
        prow_free(r);
        return fail(e->err, S_UNREADABLE, "out of memory");
    }
    r->link = n;
    if (PQ_RECORD[n->item].type == PQ_N_OBJ)
        st = p_obj(e, &PQ_RECORD[n->item], el, &child, path);
    else
        st = p_leaf(e, &PQ_RECORD[n->item], el, &child, path);
    if (st == S_OK && prow_kid(s->kids, r) != 0)
        st = fail(e->err, S_UNREADABLE, "out of memory");
    if (st != S_OK && (s->kids->nk == 0 || s->kids->k[s->kids->nk - 1] != r))
        prow_free(r);
    OMXC_POST(st == S_OK ? s->kids->nk == before + 1 && s->kids->k[before] == r
                         : PQDB_STATUS(st) && s->kids->nk == before);
    return st;
}

/** An array emitted (the Python's arr()/one()).
 * PRE: n an array node; v its value; e and s given.
 * POST: S_OK, the flag set and the rows appended to the scope's kids in order; or field-type, array-empty, or a row's
 * refusal. */
static int p_arr(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path)
{
    char p[512];
    int st;
    OMXC_PRE(e && n && n->type == PQ_N_ARR && v && s);
    if (n->single)
        return p_row(e, n, v, s, path, 0, 0);   /* the Python's one(): its item's object refuses anything else */
    if (v->t != PJ_ARR)
        return prefuse(e->err, S_FIELD_TYPE, path, "expected an array");
    if (n->flag_table && (st = scope_set(e, s, n->flag_table, n->flag_col, 1, 1, 0, NULL, 0)) != S_OK)
        return st;
    if (v->n == 0 && !n->always)
        return prefuse(e->err, S_ARRAY_EMPTY, path, "a present empty array is refused: this array is present only with rows");
    for (size_t i = 0; i < v->n; i++) {
        snprintf(p, sizeof p, "%s[%zu]", path, i);
        if ((st = p_row(e, n, v->v[i], s, p, (int)i, n->ord)) != S_OK)
            return st;
    }
    OMXC_POST(v->t == PJ_ARR);
    return S_OK;
}

/** A map emitted (the Python's map()).
 * PRE: n a map node; v its value; e and s given.
 * POST: S_OK, a named value emitted into the scope, every other name a row of the map's table appended to the scope's
 * kids in the document's order; or field-type, empty-object, word-unknown. */
static int p_map(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path)
{
    char p[512], desc[1024];
    int st, ok, c;
    OMXC_PRE(e && n && n->type == PQ_N_MAP && v && s && s->kids);
    if (v->t != PJ_OBJ)
        return prefuse(e->err, S_FIELD_TYPE, path, "expected an object");
    if (v->n == 0 && !n->always && !n->flag_table)
        return prefuse(e->err, S_EMPTY_OBJECT, path, "an empty object is refused");
    if (n->flag_table && (st = scope_set(e, s, n->flag_table, n->flag_col, 1, 1, 0, NULL, 0)) != S_OK)
        return st;
    for (size_t i = 0; i < v->n; i++) {
        const char *name = v->keys[i];
        pj *val = v->v[i];
        const pq_node *named = NULL;
        prow *r;
        snprintf(p, sizeof p, "%s.%s", path, name);
        for (int k = 0; k < n->count; k++)
            if (strcmp(PQ_RECORD[n->first + k].key, name) == 0) named = &PQ_RECORD[n->first + k];
        if (named) {
            if ((st = p_emit(e, named, val, s, p)) != S_OK)
                return st;
            continue;
        }
        if (!(r = prow_new(n->table)))
            return fail(e->err, S_UNREADABLE, "out of memory");
        r->link = n;
        st = S_OK;
        if (n->const_col && prow_set(r, n->const_col, n->const_is_int ? 1 : 3, n->const_int, 0, n->const_text,
                                     n->const_text ? strlen(n->const_text) : 0) != 0)
            st = fail(e->err, S_UNREADABLE, "out of memory");
        if (st == S_OK && n->param) {
            if (prow_set(r, "name", 3, 0, 0, name, strlen(name)) != 0)
                st = fail(e->err, S_UNREADABLE, "out of memory");
            else if ((c = word_col(n->table, "name")) >= 0 && (st = word_ok(e, c, name, &ok, desc, sizeof desc)) == S_OK && !ok)
                st = prefuse(e->err, S_WORD_UNKNOWN, p, "'%s' is no word of %s", name, desc);
            if (st != S_OK) {}
            else if (val->t == PJ_TRUE || val->t == PJ_FALSE || val->t == PJ_NULL)
                st = prefuse(e->err, S_FIELD_TYPE, p, "a param is a number or a word");
            else if (val->t == PJ_INT)
                st = prow_set(r, "number", 1, val->i, 0, NULL, 0) == 0 ? S_OK : fail(e->err, S_UNREADABLE, "out of memory");
            else if (val->t == PJ_REAL)
                st = prow_set(r, "number", 2, 0, val->d, NULL, 0) == 0 ? S_OK : fail(e->err, S_UNREADABLE, "out of memory");
            else if (val->t == PJ_STR) {
                c = word_col(n->table, "word");
                if (c < 0) { describe(&(item_set){ .n = 0 }, desc, sizeof desc); ok = 0; st = S_OK; }
                else st = word_ok(e, c, val->s, &ok, desc, sizeof desc);
                if (st == S_OK && !ok)
                    st = prefuse(e->err, S_WORD_UNKNOWN, p, "'%s' is no word of %s", val->s, desc);
                else if (st == S_OK && prow_set(r, "word", 3, 0, 0, val->s, val->slen) != 0)
                    st = fail(e->err, S_UNREADABLE, "out of memory");
            } else
                st = prefuse(e->err, S_FIELD_TYPE, p, "a param is a number or a word");
        } else if (st == S_OK) {
            if (val->t != PJ_STR)
                st = prefuse(e->err, S_FIELD_TYPE, p, "expected text");
            else if (prow_set(r, n->col_a, 3, 0, 0, name, strlen(name)) != 0 || prow_set(r, n->col_b, 3, 0, 0, val->s, val->slen) != 0)
                st = fail(e->err, S_UNREADABLE, "out of memory");
            else if ((c = word_col(n->table, n->col_a)) >= 0 && (st = word_ok(e, c, name, &ok, desc, sizeof desc)) == S_OK && !ok)
                st = prefuse(e->err, S_WORD_UNKNOWN, p, "'%s' is no word of %s", name, desc);
        }
        if (st == S_OK && prow_kid(s->kids, r) != 0)
            st = fail(e->err, S_UNREADABLE, "out of memory");
        if (st != S_OK) {
            if (s->kids->nk == 0 || s->kids->k[s->kids->nk - 1] != r)
                prow_free(r);
            return st;
        }
    }
    OMXC_POST(v->t == PJ_OBJ);
    return S_OK;
}

/** An object emitted (the Python's obj()).
 * PRE: n an object node; v its value; e and s given.
 * POST: S_OK: no key outside the node's fields, every field in the node's order emitted, an absent flagged map's flag set
 * to 0; or a refusal: a key no field names first (field-unmapped), then an absent required field (field-absent), or a
 * field's own. */
static int p_obj(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path)
{
    char p[512];
    int st;
    OMXC_PRE(e && n && n->type == PQ_N_OBJ && v && s);
    if (v->t != PJ_OBJ)
        return prefuse(e->err, S_FIELD_TYPE, path, "expected an object");
    if (v->n == 0)
        return prefuse(e->err, S_EMPTY_OBJECT, path, "an empty object is refused");
    for (size_t i = 0; i < v->n; i++) {
        int k;
        for (k = 0; k < n->count && strcmp(PQ_RECORD[n->first + k].key, v->keys[i]) != 0; k++) {}
        if (k == n->count) {
            subpath(p, sizeof p, path, v->keys[i]);
            return prefuse(e->err, S_FIELD_UNMAPPED, p, "no column holds this field");
        }
    }
    for (int k = 0; k < n->count; k++) {
        const pq_node *f = &PQ_RECORD[n->first + k];
        pj *cv = pj_get(v, f->key);
        subpath(p, sizeof p, path, f->key);
        if (cv) {
            if ((st = p_emit(e, f, cv, s, p)) != S_OK)
                return st;
            continue;
        }
        if (f->req)
            return prefuse(e->err, S_FIELD_ABSENT, p, "a required field is absent");
        if (f->type == PQ_N_MAP && f->flag_table && (st = scope_set(e, s, f->flag_table, f->flag_col, 1, 0, 0, NULL, 0)) != S_OK)
            return st;
    }
    OMXC_POST(v->t == PJ_OBJ && v->n > 0);
    return S_OK;
}

/** A value emitted by its node's kind (the Python's Emitter.emit).
 * PRE: n a node of PQ_RECORD; v its value; e and s given.
 * POST: what p_obj, p_arr, p_map or p_leaf answers for it: S_OK or a refusal. */
static int p_emit(pemit *e, const pq_node *n, pj *v, pscope *s, const char *path)
{
    int st;
    OMXC_PRE(e && n && v && s && n->type >= PQ_N_OBJ && n->type <= PQ_N_SENTENCE);
    switch (n->type) {
    case PQ_N_OBJ: st = p_obj(e, n, v, s, path); break;
    case PQ_N_ARR: st = p_arr(e, n, v, s, path); break;
    case PQ_N_MAP: st = p_map(e, n, v, s, path); break;
    default: st = p_leaf(e, n, v, s, path); break;
    }
    OMXC_POST(PQDB_STATUS(st));
    return st;
}

/** Two dict.get results compared as Python compares them (an absent key is None, as a null).
 * PRE: none: a and b are values or NULL (absent).
 * POST: 1 when they are equal, else 0. */
static int pj_eq_get(const pj *a, const pj *b)
{
    static const pj null_v = { .t = PJ_NULL };
    int eq = pj_equal(a ? a : &null_v, b ? b : &null_v);
    OMXC_POST(eq == 0 || eq == 1);
    return eq;
}

/** The record as the base reads its file digests (section 3.9; the Python's as_pinned): an entry that holds pinDigest
 * holds its sha256 and scheme instead, and the binary's key is that entry's.
 * PRE: rec a JSON object.
 * POST: 0 and no entry of binary.files holds a pinDigest object; -1 out of memory. */
static int as_pinned(pj *rec)
{
    pj *binary, *files;
    int any = 0;
    OMXC_PRE(rec && rec->t == PJ_OBJ);
    binary = pj_get(rec, "binary");
    if (!binary || binary->t != PJ_OBJ || !(files = pj_get(binary, "files")) || files->t != PJ_ARR)
        return 0;
    for (size_t i = 0; i < files->n; i++) {
        pj *pd = files->v[i]->t == PJ_OBJ ? pj_get(files->v[i], "pinDigest") : NULL;
        any |= pd && pd->t == PJ_OBJ;
    }
    if (!any)
        return 0;
    for (size_t i = 0; i < files->n; i++) {
        pj *en = files->v[i], *pd, *sha, *sch, *nul;
        if (en->t != PJ_OBJ || !(pd = pj_get(en, "pinDigest")) || pd->t != PJ_OBJ)
            continue;
        pd = pj_copy(pd);
        if (!pd) return -1;
        pj_del(en, "pinDigest");
        sha = pj_get(pd, "sha256") ? pj_copy(pj_get(pd, "sha256")) : calloc(1, sizeof(pj));
        sch = pj_get(pd, "scheme") ? pj_copy(pj_get(pd, "scheme")) : calloc(1, sizeof(pj));
        pj_free(pd);
        if (!sha || !sch || pj_set(en, "sha256", sha) != 0) { pj_free(sha); pj_free(sch); return -1; }
        if (pj_set(en, "scheme", sch) != 0) { pj_free(sch); return -1; }
        if (pj_eq_get(pj_get(en, "path"), pj_get(binary, "path"))) {
            if (!(nul = pj_copy(pj_get(en, "sha256"))) || pj_set(binary, "sha256", nul) != 0) { pj_free(nul); return -1; }
        }
    }
    any = 0;
    for (size_t i = 0; i < files->n; i++) {
        pj *pd = files->v[i]->t == PJ_OBJ ? pj_get(files->v[i], "pinDigest") : NULL;
        any |= pd && pd->t == PJ_OBJ;
    }
    OMXC_POST(!any);
    return 0;
}

/** Section 3.7 (the Python's check_binary): the path relative, the list unique and ascending by path as bytes, the
 * binary one of its entries and the key that entry's SHA-256.
 * PRE: the walk accepted binary: path, sha256 and files there, the path text and files an array.
 * POST: S_OK when all of that holds; else path-absolute, files-empty, files-duplicate, files-unordered,
 * binary-not-in-files or key-not-the-binary. */
static int check_binary(pqdb_error *err, const pj *binary)
{
    const pj *path, *files, *entry = NULL;
    char p[64];
    OMXC_PRE(binary && pj_get(binary, "path") && pj_get(binary, "path")->t == PJ_STR && pj_get(binary, "files") &&
             pj_get(binary, "files")->t == PJ_ARR && pj_get(binary, "sha256"));
    path = pj_get(binary, "path");
    files = pj_get(binary, "files");
    if (path->s[0] == '/')
        return prefuse(err, S_PATH_ABSOLUTE, "binary.path", "'%s' is not relative to the item's install root", path->s);
    if (files->n == 0)
        return prefuse(err, S_FILES_EMPTY, "binary.files", "the list holds no file");
    for (size_t i = 1; i < files->n; i++)
        for (size_t j = 0; j < i; j++)
            if (pj_equal(pj_get(files->v[i], "path"), pj_get(files->v[j], "path"))) {
                snprintf(p, sizeof p, "binary.files[%zu].path", i);
                return prefuse(err, S_FILES_DUPLICATE, p, "'%s' is in the list twice", pj_get(files->v[i], "path")->s);
            }
    for (size_t i = 1; i < files->n; i++) {
        const pj *a = pj_get(files->v[i - 1], "path"), *b = pj_get(files->v[i], "path");
        size_t m = a->slen < b->slen ? a->slen : b->slen;
        int c = memcmp(a->s, b->s, m);
        if (c > 0 || (c == 0 && a->slen > b->slen)) {
            snprintf(p, sizeof p, "binary.files[%zu].path", i);
            return prefuse(err, S_FILES_UNORDERED, p, "'%s' comes after '%s': the list is ascending by path, as bytes", b->s, a->s);
        }
    }
    for (size_t i = 0; i < files->n && !entry; i++)
        if (pj_equal(pj_get(files->v[i], "path"), path))
            entry = files->v[i];
    if (!entry)
        return prefuse(err, S_BINARY_NOT_IN_FILES, "binary.path", "'%s' is no entry of binary.files", path->s);
    if (!pj_equal(pj_get(entry, "sha256"), pj_get(binary, "sha256")))
        return prefuse(err, S_KEY_NOT_THE_BINARY, "binary.sha256", "%s is not the SHA-256 of the entry '%s' (%s)",
                       pj_get(binary, "sha256")->s, path->s, pj_get(entry, "sha256")->s);
    OMXC_POST(entry && files->n > 0 && path->s[0] != '/');
    return S_OK;
}

/** Bind a column's value.
 * PRE: st prepared; at one of its parameters (1 to its count); c a column, t 0 to 3.
 * POST: SQLITE_OK and c's value bound there (NULL, integer, real or text of its bytes), or SQLite's code of the failure
 * (never SQLITE_RANGE). */
static int bind_col(sqlite3_stmt *st, int at, const pcol *c)
{
    int rc;
    OMXC_PRE(st && c && c->t >= 0 && c->t <= 3 && at >= 1 && at <= sqlite3_bind_parameter_count(st));
    switch (c->t) {
    case 1: rc = sqlite3_bind_int64(st, at, c->i); break;
    case 2: rc = sqlite3_bind_double(st, at, c->d); break;
    case 3: rc = sqlite3_bind_text(st, at, c->s, (int)c->sl, SQLITE_STATIC); break;
    default: rc = sqlite3_bind_null(st, at); break;
    }
    OMXC_POST(rc != SQLITE_RANGE);
    return rc;
}

/** Insert one row.
 * PRE: h in a write transaction; table a table; c nc >= 1 columns.
 * POST: S_OK, h still in it, one row of table with the columns (in their order), *rowid (when given) its rowid; or
 * schema-refused naming SQLite's reason. */
static int insert_cols(sqlite3 *h, const char *table, const pcol *c, int nc, sqlite3_int64 *rowid, pqdb_error *err)
{
    char *sql;
    sqlite3_stmt *st = NULL;
    int s = S_OK;
    size_t at = 0, cap;
    OMXC_PRE(IN_WRITE_TXN(h) && table && c && nc >= 1);
    cap = 64 + strlen(table);
    for (int i = 0; i < nc; i++) cap += strlen(c[i].col) + 8;
    if (!(sql = malloc(cap)))
        return fail(err, S_UNREADABLE, "out of memory");
    at += (size_t)snprintf(sql + at, cap - at, "INSERT INTO %s (", table);
    for (int i = 0; i < nc; i++) at += (size_t)snprintf(sql + at, cap - at, "%s%s", i ? ", " : "", c[i].col);
    at += (size_t)snprintf(sql + at, cap - at, ") VALUES (");
    for (int i = 0; i < nc; i++) at += (size_t)snprintf(sql + at, cap - at, "%s?", i ? ", " : "");
    snprintf(sql + at, cap - at, ")");
    if (sqlite3_prepare_v2(h, sql, -1, &st, NULL) != SQLITE_OK)
        s = fail(err, S_SCHEMA_REFUSED, "record: %s: %s", table, sqlite3_errmsg(h));
    for (int i = 0; s == S_OK && i < nc; i++)
        if (bind_col(st, i + 1, &c[i]) != SQLITE_OK)
            s = fail(err, S_SCHEMA_REFUSED, "record: %s.%s: %s", table, c[i].col, sqlite3_errmsg(h));
    if (s == S_OK && sqlite3_step(st) != SQLITE_DONE)
        s = fail(err, S_SCHEMA_REFUSED, "record: %s", sqlite3_errmsg(h));
    if (s == S_OK && rowid)
        *rowid = sqlite3_last_insert_rowid(h);
    sqlite3_finalize(st);
    free(sql);
    OMXC_POST(PQDB_STATUS(s) && (s != S_OK || ((!rowid || *rowid > 0) && IN_WRITE_TXN(h))));
    return s;
}

/* the values a row's links read from the rows above it (the Python's `parent` dict): present or not, and the value */
typedef struct { int has[4]; long long v[4]; } plinks;   /* record_id, ord, history_ord, reason_id */
/** The slot of plinks a link's source reads.
 * PRE: source a link's source name.
 * POST: 0 record_id, 1 ord, 2 history_ord, 3 reason_id; -1 for a source no row above gives. */
static int link_slot(const char *source)
{
    int slot;
    OMXC_PRE(source != NULL);
    slot = !strcmp(source, "record_id") ? 0 : !strcmp(source, "ord") ? 1 : !strcmp(source, "history_ord") ? 2
         : !strcmp(source, "reason_id") ? 3 : -1;
    OMXC_POST(slot >= -1 && slot <= 3);
    return slot;
}

/** A row and its kids inserted depth first (the Python's _insert_tree).
 * PRE: h in a write transaction; r a row with its link node; parent the links of the row above.
 * POST: S_OK, h still in it, r and every kid inserted, each kid after its parent, with the links it reads; or a refusal
 * (schema-refused, out of memory). */
static int insert_tree(sqlite3 *h, prow *r, const plinks *parent, pqdb_error *err)
{
    plinks me;
    sqlite3_int64 rowid = 0;
    const pcol *ord;
    int st;
    OMXC_PRE(IN_WRITE_TXN(h) && r && r->link && parent);
    me = *parent;
    for (int k = 0; k < r->link->nby; k++) {
        int slot = link_slot(r->link->by[k].source);
        if (slot < 0 || !parent->has[slot])
            return fail(err, S_SCHEMA_REFUSED, "record: %s links %s to %s, which the row above has not", r->table,
                        r->link->by[k].child, r->link->by[k].source);
        /* has[] 2: present as None (an ord the row above did not have) */
        if (prow_set(r, r->link->by[k].child, parent->has[slot] == 2 ? 0 : 1, parent->v[slot], 0, NULL, 0) != 0)
            return fail(err, S_UNREADABLE, "out of memory");
    }
    if ((st = insert_cols(h, r->table, r->c, r->nc, &rowid, err)) != S_OK)
        return st;
    ord = prow_get(r, "ord");
    me.has[1] = ord && ord->t == 1 ? 1 : 2;
    me.v[1] = ord && ord->t == 1 ? ord->i : 0;
    if (!strcmp(r->table, "record_history")) { me.has[2] = me.has[1]; me.v[2] = me.v[1]; }
    if (!strcmp(r->table, "reason")) { me.has[3] = 1; me.v[3] = rowid; }
    for (int i = 0; i < r->nk; i++)
        if ((st = insert_tree(h, r->k[i], &me, err)) != S_OK)
            return st;
    OMXC_POST(rowid > 0 && IN_WRITE_TXN(h));
    return S_OK;
}

/** The plugin row of a key (sha256, format, uri): the one the store holds, or a new one (the Python's _plugin).
 * PRE: h in a write transaction; plugin a plugin row holding sha256, format and uri; pid and had given.
 * POST: S_OK, *pid > 0 the plugin's id and *had 1 when the store held it (0: inserted now), h still in the transaction;
 * or a refusal. */
static int plugin_of(sqlite3 *h, const prow *plugin, sqlite3_int64 *pid, int *had, pqdb_error *err)
{
    sqlite3_stmt *st = NULL;
    int s;
    OMXC_PRE(IN_WRITE_TXN(h) && plugin && pid && had && prow_get(plugin, "sha256") && prow_get(plugin, "format") &&
             prow_get(plugin, "uri"));
    *had = 0;
    if (sqlite3_prepare_v2(h, "SELECT plugin_id FROM plugin WHERE sha256 = ? AND format = ? AND uri = ?", -1, &st, NULL) != SQLITE_OK)
        return fail(err, S_SCHEMA_REFUSED, "record: %s", sqlite3_errmsg(h));
    bind_col(st, 1, prow_get(plugin, "sha256")); bind_col(st, 2, prow_get(plugin, "format")); bind_col(st, 3, prow_get(plugin, "uri"));
    if ((s = sqlite3_step(st)) == SQLITE_ROW) { *pid = sqlite3_column_int64(st, 0); *had = 1; }
    else if (s != SQLITE_DONE) { s = fail(err, S_SCHEMA_REFUSED, "record: %s", sqlite3_errmsg(h)); sqlite3_finalize(st); return s; }
    sqlite3_finalize(st);
    if (!*had && (s = insert_cols(h, "plugin", plugin->c, plugin->nc, pid, err)) != S_OK)
        return s;
    OMXC_POST(*pid > 0 && IN_WRITE_TXN(h));
    return S_OK;
}

/** The record row and its tree (the Python's _insert_record): the record's leaves, then set_id, host_class, offer,
 * name and plugin_id (the Python's cols.update order), then every row under it.
 * PRE: h in a write transaction; rec the record's rows; pid > 0; host_class, offer, name and rid given; has_set 0 (a
 * layer's record: set_id NULL) or 1 (a base's: set_id the set's id > 0).
 * POST: S_OK, *rid > 0 the record's id and h still in the transaction; or a refusal. */
static int insert_record(sqlite3 *h, const prow *rec, sqlite3_int64 pid, int has_set, sqlite3_int64 set_id,
                         const char *host_class, const char *offer, const char *name, sqlite3_int64 *rid, pqdb_error *err)
{
    plinks top = { { 1, 0, 0, 0 }, { 0, 0, 0, 0 } };
    pcol *rc;
    int nrc, s;
    OMXC_PRE(IN_WRITE_TXN(h) && rec && pid > 0 && host_class && offer && name && rid && (has_set == 0 || set_id > 0));
    nrc = rec->nc;
    if (!(rc = malloc(((size_t)nrc + 5) * sizeof *rc)))
        return fail(err, S_UNREADABLE, "out of memory");
    memcpy(rc, rec->c, (size_t)nrc * sizeof *rc);
    rc[nrc++] = has_set ? (pcol){ "set_id", 1, set_id, 0, NULL, 0 } : (pcol){ "set_id", 0, 0, 0, NULL, 0 };
    rc[nrc++] = (pcol){ "host_class", 3, 0, 0, host_class, strlen(host_class) };
    rc[nrc++] = (pcol){ "offer", 3, 0, 0, offer, strlen(offer) };
    rc[nrc++] = (pcol){ "name", 3, 0, 0, name, strlen(name) };
    rc[nrc++] = (pcol){ "plugin_id", 1, pid, 0, NULL, 0 };
    s = insert_cols(h, "record", rc, nrc, rid, err);
    free(rc);
    if (s != S_OK)
        return s;
    top.v[0] = *rid;
    for (int i = 0; i < rec->nk; i++)
        if ((s = insert_tree(h, rec->k[i], &top, err)) != S_OK)
            return s;
    OMXC_POST(*rid > 0 && IN_WRITE_TXN(h));
    return S_OK;
}

typedef struct { const wdomains *ds; prow *rec, *plugin; const char *offer, *host_class, *name; } put_job;

/** The rows of a record with figures (the Python's _write).
 * PRE: h in a write transaction; ctx a put_job whose plugin row holds format, uri and sha256.
 * POST: S_OK, h still in it: the word check rows; the plugin's figure-less records gone; the plugin row found or
 * inserted; the layer's record of the key replaced by this one and its tree; one claim per cell. Or a refusal. */
static int put_write(sqlite3 *h, const char *path, void *ctx, pqdb_error *err)
{
    const put_job *j = ctx;
    const pcol *fmt, *uri;
    sqlite3_stmt *st = NULL;
    sqlite3_int64 pid = 0, rid = 0;
    int s, have = 0;
    OMXC_PRE(IN_WRITE_TXN(h) && j && j->rec && j->plugin && j->offer && j->host_class && j->name &&
             prow_get(j->plugin, "format") && prow_get(j->plugin, "uri") && prow_get(j->plugin, "sha256"));
    fmt = prow_get(j->plugin, "format");
    uri = prow_get(j->plugin, "uri");
    if ((s = write_words(h, path, j->ds, err)) != S_OK)
        return s;
    if (sqlite3_prepare_v2(h, "DELETE FROM no_figures WHERE format = ? AND uri = ?", -1, &st, NULL) != SQLITE_OK)
        goto refused;
    bind_col(st, 1, fmt); bind_col(st, 2, uri);
    if (sqlite3_step(st) != SQLITE_DONE) goto refused;
    sqlite3_finalize(st);
    st = NULL;
    if ((s = plugin_of(h, j->plugin, &pid, &have, err)) != S_OK)
        return s;
    if (have) {
        if (sqlite3_prepare_v2(h, "DELETE FROM record WHERE plugin_id = ? AND offer = ? AND host_class = ?", -1, &st, NULL) != SQLITE_OK)
            goto refused;
        sqlite3_bind_int64(st, 1, pid);
        sqlite3_bind_text(st, 2, j->offer, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 3, j->host_class, -1, SQLITE_STATIC);
        if (sqlite3_step(st) != SQLITE_DONE) goto refused;
        sqlite3_finalize(st);
        st = NULL;
    }
    if ((s = insert_record(h, j->rec, pid, 0, 0, j->host_class, j->offer, j->name, &rid, err)) != S_OK)
        return s;
    if (sqlite3_prepare_v2(h, "INSERT INTO claim (record_id, plugin_id, offer, host_class, rate, quantum) VALUES (?, ?, ?, ?, ?, ?)",
                           -1, &st, NULL) != SQLITE_OK)
        goto refused;
    for (int i = 0; i < j->rec->nk; i++) {
        const prow *cell = j->rec->k[i];
        if (strcmp(cell->table, "cell") != 0)
            continue;
        sqlite3_bind_int64(st, 1, rid);
        sqlite3_bind_int64(st, 2, pid);
        sqlite3_bind_text(st, 3, j->offer, -1, SQLITE_STATIC);
        sqlite3_bind_text(st, 4, j->host_class, -1, SQLITE_STATIC);
        bind_col(st, 5, prow_get(cell, "rate"));
        bind_col(st, 6, prow_get(cell, "quantum"));
        if (sqlite3_step(st) != SQLITE_DONE) goto refused;
        sqlite3_reset(st);
    }
    sqlite3_finalize(st);
    OMXC_POST(pid > 0 && rid > 0 && IN_WRITE_TXN(h));
    return S_OK;
refused:
    s = fail(err, S_SCHEMA_REFUSED, "record: %s", sqlite3_errmsg(h));
    sqlite3_finalize(st);
    return s;
}

/** A record's JSON to its rows, refusing by name (the Python's parse_record: section 3.5, the words and fields, and 3.7,
 * the binary).
 * PRE: e given, its domains open and its sets allocated; record given when len > 0; doc, rec and plugin given.
 * POST: S_OK, *doc the parsed record (pinned) and *rec, *plugin its record and plugin rows (the plugin's sha256, format
 * and uri set); or a refusal. Either way the caller frees *doc, *rec and *plugin (NULL when not made). */
static int parse_record(pemit *e, const char *record, size_t len, pj **doc, prow **rec, prow **plugin)
{
    char why[160];
    int st;
    OMXC_PRE(e && e->ds && e->sets && (record || len == 0) && doc && rec && plugin);
    *doc = NULL; *rec = NULL; *plugin = NULL;
    if (pj_parse(record, record ? len : 0, doc, why, sizeof why) != 0)
        return fail(e->err, S_FILE_UNREADABLE, "the record: %s", why);
    if ((*doc)->t != PJ_OBJ) return prefuse(e->err, S_FIELD_TYPE, "", "expected an object");
    if (as_pinned(*doc) != 0) return fail(e->err, S_UNREADABLE, "out of memory");
    if (!(*rec = prow_new("record")) || !(*plugin = prow_new("plugin"))) return fail(e->err, S_UNREADABLE, "out of memory");
    {
        pscope top = { { *rec, *plugin }, 2, *rec };
        if ((st = p_obj(e, &PQ_RECORD[0], *doc, &top, "")) != S_OK)
            return st;
    }
    if (strcmp(pj_get(*doc, "schema")->s, RECORD_SCHEMA) != 0)
        return prefuse(e->err, S_FIELD_UNMAPPED, "schema", "expected " RECORD_SCHEMA);
    /* section 6.2: a CLAP record holds the host extensions the run offered; an LV2 record none */
    if (strcmp(prow_get(*plugin, "format")->s, "clap") != 0 && prow_get(*rec, "host_extensions"))
        return prefuse(e->err, S_FIELD_UNMAPPED, "hostExtensions", "no column holds this field of a %s record",
                       prow_get(*plugin, "format")->s);
    if ((st = check_binary(e->err, pj_get(*doc, "binary"))) != S_OK)
        return st;
    OMXC_POST(*doc && *rec && *plugin && prow_get(*plugin, "sha256") && prow_get(*plugin, "format") && prow_get(*plugin, "uri"));
    return S_OK;
}

/* Pre/Post: pqdb.h (PRE and POST there). The order of the checks is the Python put's, so a record both refuse is refused
 * under one name. */
int pqdb_put(pqdb_scope scope, const pqdb_place *place, const char *offer, const char *host_class, const char *record,
             size_t len, pqdb_error *err)
{
    char file[4096], desc[1024], suffix[128];
    wdomains ds = { .n = 0 };
    pemit e = { &ds, err, NULL, { 0 } };
    prow *rec = NULL, *plugin = NULL;
    pj *doc = NULL;
    const char *names[2] = { "offer", "host_class" }, *words[2] = { offer, host_class };
    int st, ok;
    OMXC_PRE((scope == PQDB_SCOPE_USER || scope == PQDB_SCOPE_SYSTEM || (place && place->layer)) &&
             (record || len == 0));
    if ((st = layer_of(scope, place, file, sizeof file, err)) != S_OK)
        return st;
    if ((st = wdomains_open(place ? place->contract_dir : NULL, &ds, err)) != S_OK)
        return st;
    if (!(e.sets = calloc(NWORDCOLS, sizeof *e.sets))) { st = fail(err, S_UNREADABLE, "out of memory"); goto out; }
    for (int k = 0; k < 2; k++) {
        int c = word_col("record", names[k]);
        if (!words[k]) { st = prefuse(err, S_WORD_UNKNOWN, names[k], "None is no word of the column"); goto out; }
        if ((st = word_ok(&e, c, words[k], &ok, desc, sizeof desc)) != S_OK) goto out;
        if (!ok) { st = prefuse(err, S_WORD_UNKNOWN, names[k], "'%s' is no word of %s", words[k], desc); goto out; }
    }
    if ((st = parse_record(&e, record, len, &doc, &rec, &plugin)) != S_OK)
        goto out;
    {
        const pcol *pf = prow_get(rec, "probe_file");
        size_t sl = (size_t)snprintf(suffix, sizeof suffix, ".%s.probe.json", offer);
        char name[1024];
        if (strchr(pf->s, '/') || pf->sl < sl || strcmp(pf->s + pf->sl - sl, suffix) != 0 || pf->sl == sl ||
            pf->sl - sl >= sizeof name) {
            st = prefuse(err, S_FILE_NAME, "probe.file", "'%s': the name is <name>%s", pf->s, suffix);
            goto out;
        }
        snprintf(name, sizeof name, "%.*s", (int)(pf->sl - sl), pf->s);
        put_job j = { &ds, rec, plugin, offer, host_class, name };
        st = layer_write(file, place ? place->contract_dir : NULL, put_write, &j, err);
    }
out:
    prow_free(rec);
    prow_free(plugin);
    pj_free(doc);
    free(e.sets);
    wdomains_close(&ds);
    OMXC_POST(PQDB_STATUS(st) && ds.n == 0);
    return st;
}

/** The refusal of a record of a set named by its file: err->message `<label>: <why>`, the `record: ` the record's own
 * refusals start with taken off.
 * PRE: label given.
 * POST: st, and err (when given) a message that starts with label (truncated to the message's size). */
static int relabel(pqdb_error *err, int st, const char *label)
{
    char was[sizeof err->message];
    OMXC_PRE(label != NULL);
    if (err) {
        const char *why = err->message;
        snprintf(was, sizeof was, "%s", strncmp(why, "record: ", 8) == 0 ? why + 8 : why);
        snprintf(err->message, sizeof err->message, "%s: %s", label, was);
    }
    OMXC_POST(!err || err->message[0] != 0);
    return st;
}

/** Open a base being built to write its records.
 * PRE: path given; out given.
 * POST: S_OK and *out the base opened read-write in autocommit with foreign keys on: store_info says a base
 * (user_layer 0) and its user_version is 0 (the builder sets it last) or PQDB_SCHEMA_VERSION; or a refusal
 * (qualification-db.not-a-store, qualification-db.not-a-base) and *out NULL. */
static int base_open(const char *path, sqlite3 **out, pqdb_error *err)
{
    sqlite3 *h = NULL;
    int v = -1, got = 0, layer = -1, st;
    OMXC_PRE(path && out);
    *out = NULL;
    if (sqlite3_open_v2(path, &h, SQLITE_OPEN_READWRITE, NULL) != SQLITE_OK) {
        st = fail(err, S_NOT_A_STORE, "%s: %s", path, h ? sqlite3_errmsg(h) : "out of memory");
        sqlite3_close(h);
        return st;
    }
    sqlite3_extended_result_codes(h, 1);
    sqlite3_busy_timeout(h, BUSY_MS);
    if (one_int(h, "PRAGMA user_version", &v, &got) != SQLITE_OK) {
        st = fail(err, S_NOT_A_STORE, "%s: %s", path, sqlite3_errmsg(h));
        sqlite3_close(h);
        return st;
    }
    if (v != 0 && v != PQDB_SCHEMA_VERSION) {
        sqlite3_close(h);
        return fail(err, S_NOT_A_BASE, "%s: user_version %d: no base being built at %d", path, v, PQDB_SCHEMA_VERSION);
    }
    if (one_int(h, "SELECT user_layer FROM store_info", &layer, &got) != SQLITE_OK || !got || layer != 0) {
        sqlite3_close(h);
        return fail(err, S_NOT_A_BASE, "%s: store_info does not say a base", path);
    }
    if ((st = exec_sql(h, "PRAGMA foreign_keys = ON", path, "foreign keys", err)) != S_OK) {
        sqlite3_close(h);
        return st;
    }
    *out = h;
    OMXC_POST(*out && sqlite3_get_autocommit(*out) && (v == 0 || v == PQDB_SCHEMA_VERSION) && layer == 0);
    return S_OK;
}

/* Pre/Post: pqdb.h (PRE and POST there). Each record is checked as pqdb_put checks it, then its offer (the file name's),
 * in the order records-db.py checked them before it wrote through the command. */
int pqdb_put_base(const char *base, const char *set_class, const char *set_name, const char *contract_dir, int n,
                  const char *const *records, const char *const *names, const char *const *offers, int *refused_at,
                  pqdb_error *err)
{
    wdomains ds = { .n = 0 };
    pemit e = { &ds, err, NULL, { 0 } };
    sqlite3 *h = NULL;
    sqlite3_stmt *q = NULL;
    sqlite3_int64 sid = 0;
    char label[1024], desc[1024];
    int st, at = -1, wc = word_col("record", "offer");
    OMXC_PRE(base && set_class && set_name && n >= 0 && (n == 0 || (records && names && offers)));
    if ((st = wdomains_open(contract_dir, &ds, err)) != S_OK)
        goto out;
    if (!(e.sets = calloc(NWORDCOLS, sizeof *e.sets))) { st = fail(err, S_UNREADABLE, "out of memory"); goto out; }
    if ((st = base_open(base, &h, err)) != S_OK)
        goto out;
    if (sqlite3_prepare_v2(h, "SELECT set_id FROM record_set WHERE host_class = ? AND name = ?", -1, &q, NULL) != SQLITE_OK) {
        st = fail(err, S_NOT_A_BASE, "%s: %s", base, sqlite3_errmsg(h));
        goto out;
    }
    sqlite3_bind_text(q, 1, set_class, -1, SQLITE_STATIC);
    sqlite3_bind_text(q, 2, set_name, -1, SQLITE_STATIC);
    if (sqlite3_step(q) == SQLITE_ROW) sid = sqlite3_column_int64(q, 0);
    sqlite3_finalize(q);
    if (sid <= 0) { st = fail(err, S_SET_ABSENT, "%s: the base holds no set %s/%s", base, set_class, set_name); goto out; }
    if ((st = exec_sql(h, "BEGIN IMMEDIATE", base, "begin", err)) != S_OK)
        goto out;
    for (int i = 0; i < n && st == S_OK; i++) {
        pj *doc = NULL;
        prow *rec = NULL, *plugin = NULL;
        sqlite3_int64 pid = 0, rid = 0;
        int had, ok;
        snprintf(label, sizeof label, "%s/%s/%s.%s.qualification.json", set_class, set_name, names[i] ? names[i] : "",
                 offers[i] ? offers[i] : "");
        if (!records[i] || !names[i] || !offers[i] || !*names[i] || !*offers[i])
            st = prefuse(err, S_FILE_NAME, "(file name)", "the name is <name>.<offer>.qualification.json");
        else if ((st = parse_record(&e, records[i], strlen(records[i]), &doc, &rec, &plugin)) == S_OK &&
                 (st = word_ok(&e, wc, offers[i], &ok, desc, sizeof desc)) == S_OK && !ok)
            st = prefuse(err, S_WORD_UNKNOWN, "(file name)", "'%s' is no word of %s", offers[i], desc);
        if (st == S_OK && (st = plugin_of(h, plugin, &pid, &had, err)) == S_OK)
            st = insert_record(h, rec, pid, 1, sid, set_class, offers[i], names[i], &rid, err);
        if (st != S_OK) {
            relabel(err, st, label);
            at = i;
        }
        prow_free(rec);
        prow_free(plugin);
        pj_free(doc);
    }
    if (st == S_OK && (st = exec_sql(h, "COMMIT", base, "commit", err)) != S_OK)
        st = fail(err, S_SCHEMA_REFUSED, "%s: %s", base, sqlite3_errmsg(h));
    if (st != S_OK)
        sqlite3_exec(h, "ROLLBACK", NULL, NULL, NULL);
out:
    if (h) sqlite3_close(h);
    free(e.sets);
    wdomains_close(&ds);
    if (refused_at) *refused_at = at;
    OMXC_POST(PQDB_STATUS(st) && ds.n == 0 && (st != S_OK || at == -1));
    return st;
}
