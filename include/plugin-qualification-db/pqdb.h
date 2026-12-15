/* SPDX-License-Identifier: GPL-3.0-or-later */
/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */
/** @file
 * The qualification store's reader and writer (this repository's qualification store spec, sections 6 and 6.1).
 *
 * NEVER IN A REAL-TIME PATH. Every function here allocates, reads files and takes locks. A program reads a plugin's
 * figures when the plugin is added, outside its audio thread, and copies them. A handle is used by one thread at a
 * time; a program with several threads opens one handle each.
 *
 * Errors are strings by name: a refusal gives `pqdb_error.code` (`qualification-db.unreadable`, ... or a code of the
 * contract loader, passed through) and a message naming the file. A status is 0 or non-zero; `pqdb_code(status)`
 * gives the name of a refusal of this library.
 */
#ifndef PLUGIN_QUALIFICATION_DB_PQDB_H
#define PLUGIN_QUALIFICATION_DB_PQDB_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PQDB_SCHEMA_VERSION 5

typedef struct pqdb pqdb;                          /* an opened base and user layer; opaque */
typedef enum { PQDB_SCOPE_USER, PQDB_SCOPE_SYSTEM } pqdb_scope;

typedef struct { const char *code; char message[256]; } pqdb_error;  /* names the code, the file and the reason */

/* 0, or a refusal (non-zero; err->code names it). Production: the installed base and the scope's user layer; no path, no environment. */
int  pqdb_open(pqdb_scope scope, pqdb **out, pqdb_error *err);
/* TEST AND COMMAND ONLY: the base, the user layer (NULL: none) and the contract directory, given (NULL: the installed one). */
int  pqdb_open_at(const char *base, const char *user, const char *contract_dir, pqdb **out, pqdb_error *err);
/* TEST AND COMMAND ONLY: where the rehash of a layer from 3 to 4 looks for a record's installed files (spec section 3.8):
   the home a leading ~ stands for, and the CLAP and LV2 search paths, each ':'-separated. A NULL field (or search NULL)
   is the default: the home of getpwuid(geteuid()), the format's default path. The library reads no environment: the
   command and the tests read HOME, CLAP_PATH and LV2_PATH and pass them here. */
typedef struct { const char *home, *clap_path, *lv2_path; } pqdb_search;
/* TEST AND COMMAND ONLY: pqdb_open_at, the rehash searching `search` */
int  pqdb_open_at_search(const char *base, const char *user, const char *contract_dir, const pqdb_search *search,
                         pqdb **out, pqdb_error *err);
/* 1 when the open found no base file: the base layer is empty (the store has no base records until the records migration
   ships), and every answer is the user layer's alone. Only ENOENT is absent: a base that exists and cannot be used is a refusal. */
int  pqdb_base_absent(const pqdb *db);
void pqdb_close(pqdb *db);
const char *pqdb_code(int status);                 /* the name of a refusal: "qualification-db.unreadable" ...; NULL for 0 and for a
                                                      status that carries the loader's own code (err->code) */

/* A query with every field optional: a string of NULL, and a rate or quantum of -1, is "any". 0 is not "any": a zeroed
   query asks for rate 0 and quantum 0 and matches nothing. Start from PQDB_QUERY_ANY and set the fields you filter on:
   pqdb_query q = PQDB_QUERY_ANY; q.sha256 = ...; */
/* positional, in the struct's order: valid C and C++11 (designated initializers are C++20); tests check the fields */
#define PQDB_QUERY_ANY { NULL, NULL, NULL, NULL, NULL, -1, -1, NULL, NULL, NULL, NULL, NULL, NULL, NULL, NULL }
typedef struct {
    const char *sha256, *format, *uri, *offer, *host_class;
    int rate, quantum;
    const char *pkg_format, *pkg_name, *pkg_version, *pkg_release, *pkg_distro, *pkg_arch;
    const char *binary_path;                        /* the main binary's path below its install root, as stored (exact) */
    const char *layer;                              /* "user": the scope's user layer only, no shadowing; "base": the base only;
                                                       NULL: both, merged (section 4). Any other name is refused:
                                                       qualification-db.layer-unknown */
} pqdb_query;

typedef struct {
    const char *layer;                              /* "user" or "base" */
    const char *sha256, *format, *uri, *offer, *host_class, *set;   /* set: NULL in the user layer */
    const char *pkg_format, *pkg_name, *pkg_version, *pkg_release, *pkg_distro, *pkg_arch;  /* NULL: not known */
    const char *binary_path;                        /* the record's, below its install root */
    const char *layout_scheme, *layout_sha256;      /* NULL: the record holds no layout */
    const char *tested_version;                     /* NULL: not known */
    int unpinnable;                                 /* 1 when the record's binary is unpinnable, else 0 */
    int rate, quantum;
    const char *outcome;                            /* the cell's outcome word */
    double cost_median_ns, cost_p_ns;  int cost_p; int has_cost;
    long latency_frames; int has_latency;           /* measured frames, else declared */
    long mem_first_kb, mem_per_instance_kb; int has_memory;
} pqdb_result;

/* Calls each(result, ctx) for every result the query matches, user first, a base result only when the user layer has
   no record of its shadow key (section 4), in key order. A non-zero return of each stops the walk and is returned. */
int  pqdb_each(const pqdb *db, const pqdb_query *q, int (*each)(const pqdb_result *, void *), void *ctx);

/* The per-file list of a result's record (what a pin matches on), in its order (ascending by path, bytewise), as
   each(path, sha256, ctx). Every cell of a record gives the same list. The strings are valid until each returns; the
   reader hashes nothing, the caller compares the list with what it hashed. A non-zero return of each stops the walk
   and is returned. 0, or a refusal status. */
int  pqdb_files(const pqdb *db, const pqdb_result *r, int (*each)(const char *path, const char *sha256, void *), void *ctx);
/* The same list with the scheme each sha256 was taken in (section 3.8): each(path, sha256, scheme, ctx), scheme "file/1"
   or "elf-load/1"; the strings are valid until each returns. A caller compares an entry with the installed file's digest
   in THAT scheme (phd_pin_fd_digest for elf-load/1, phd_pin_fd_digest_file for file/1). A non-zero return of each stops
   the walk and is returned. 0, or a refusal status. Added at 0.1.10; the soname is kept. */
int  pqdb_files_scheme(const pqdb *db, const pqdb_result *r,
                       int (*each)(const char *path, const char *sha256, const char *scheme, void *), void *ctx);

/* What the last refusal of pqdb_each said (the layer, the record, the column), or NULL; valid until the next call on the
   handle. pqdb_each refuses a figure that is not finite (a REAL of Infinity) as qualification-db.not-a-store. */
const char *pqdb_message(const pqdb *db);

/* A number as JSON.stringify writes it (2 for 2.0, 1e-7, 0.1, 0 for -0), under the C locale whatever the program's, as
   pqdb_record_json writes its numbers. 0, or -1 for a value that is not finite or does not fit in `n` bytes. */
int  pqdb_number(double value, char *out, size_t n);

/* The record of a result as one JSON document of `plugin-qualify.qualification-record/1`, as this repository's
   qualification store spec (section 5) has its exporter write it: the same bytes as the Python exporter's, the sentences
   of section 3.5 absent. `*json` is memory the caller frees with free(). 0, or a refusal status with `err` filled; on a
   refusal `*json` is NULL. Every cell of a record gives the same document. */
int  pqdb_record_json(const pqdb *db, const pqdb_result *r, char **json, pqdb_error *err);

/* What a layer holds per plugin (a plugin: a format and a uri), by format in format order, as
   each(format, plugins, offered, not_offered, ctx). `layer` is "user", "base" or NULL (both, merged as section 4). A
   plugin is offered when any of its records has a tier_offered row; two records of one plugin count once. The strings
   are valid until each returns; a non-zero return of each stops the walk and is returned. 0, or a refusal status. */
int  pqdb_counts(const pqdb *db, const char *layer,
                 int (*each)(const char *format, long plugins, long offered, long not_offered, void *), void *ctx);

/* The verdict of a result's record under one host profile: rating word, measured, qualified, deciding (NULL: none).
   0; 1 when the record has no verdict of that host; a refusal status otherwise. The strings are valid until the next
   pqdb_verdict_of or pqdb_close of the handle. */
typedef struct { const char *rating, *deciding; int measured, qualified; } pqdb_verdict;
int  pqdb_verdict_of(const pqdb *db, const pqdb_result *r, const char *host, pqdb_verdict *out);
/* Every verdict of a result's record, in the record's order, as each(host, verdict, ctx); the strings are valid until each
   returns. A non-zero return of each stops the walk and is returned. 0, or a refusal status. */
int  pqdb_verdicts(const pqdb *db, const pqdb_result *r, int (*each)(const char *host, const pqdb_verdict *, void *), void *ctx);

/* The words of a result's record's pin under one host profile (this repository's qualification store spec, section 3.7,
   the pin a match gives plugin-hostd): `verdict` one of QUALIFICATION_PIN_VERDICTS (`in-process`, `isolated`, `refused`)
   or NULL for none, `pool` `cores` or `off` or NULL for none. The rule, from the stored rows: the host's verdict (not
   measured, `unknown` or none: no word; `unsuitable`: `refused`; `suitable`: `in-process`; `conditional`: `in-process`
   when it has a reason of rating `conditional` and every such reason's code is a groupable one, else `isolated`; the
   groupable codes are the words of the qualification domain's QUALIFICATION_GROUPABLE_CONDITIONAL_CODES, read at open);
   then the record's `isolated` step (`isolated` or `refused` is the word, `not-run` leaves none); then the history
   adjustment as the store records it (the latest block of `history_class`, any class for NULL, that holds a verdict of
   the host: its adjusted word, none for an adjusted null); then the `pool` step (`cores` or `off`, none for a `refused`
   word). 0; 1 when the record gives no whole pin (unpinnable, or no layout), with both words NULL; a refusal status
   otherwise. The words are string constants. */
typedef struct { const char *verdict, *pool; } pqdb_pin;
int  pqdb_pin_of(const pqdb *db, const pqdb_result *r, const char *host, const char *history_class, pqdb_pin *out);

/* A quick check that ran and ended with no figures (section 6.0; plugin-hostd's pins-from-the-store spec, section 9
   point 7, decided by the coordinator, the owner to confirm): 1 when a layer holds one of the plugin (format, the CLAP id
   or the LV2 URI) for the host whose file list is exactly these `n` files and SHA-256s, in their order, with `*reason`
   its word of QUALIFICATION_NO_FIGURES_REASONS (valid until the next call on the handle); its pin is verdict=refused.
   The user layer first, then the base. 0 when none, a refusal status otherwise. */
int  pqdb_no_figures_of(const pqdb *db, const char *format, const char *uri, const char *host, int n,
                        const char *const *path, const char *const *sha256, const char **reason);

/* 1 when a layer the handle opened is no longer the file it opened (device, inode, size or modification time of the file
   or of its -wal), or a layer absent at the open now exists; 0 otherwise. It opens nothing and reads no row: a program
   that keeps a handle asks it, cheaply, whether to open the store again. */
int  pqdb_changed(const pqdb *db);

/* ---- the writer (section 6.1): NEVER IN A REAL-TIME PATH ----
   The C twin of plugin-qualification-db-write (the qualification recut, wave W1): a layer either one writes holds the
   same rows. Each call is ONE transaction on the scope's layer (a missing layer is made from the DDL beside its place and
   renamed in whole; an older one is migrated first, as the reader does); a refusal writes nothing, not even the file. */

/* TEST AND COMMAND ONLY: the layer's file and the contract directory, in place of the scope's and the installed one;
   NULL (or a NULL field) is the production place. Production callers pass NULL. */
typedef struct { const char *layer, *contract_dir; } pqdb_place;

/** A quick check that ran and ended with no figures (section 6.0): the plugin (format, the CLAP id or the LV2 URI), the
   host profile, the reason (a word of QUALIFICATION_NO_FIGURES_REASONS), the time it ended (`at`, ISO 8601 UTC) and the
   `n` files it was about, `path[i]` and `sha256[i]` (file/1) in byte order of the path. It replaces the plugin's earlier
   one of that host.
   PRE: scope a pqdb_scope (or place->layer given); path and sha256 given when n >= 1 (checked). A word outside the
   installed domains, n < 1 or paths out of byte order are refusals, below, not a broken PRE.
   POST: 0 and the record in the layer; or a refusal, nothing written: qualification-db.no-figures-reason (no reason, or
   no word of the reasons), qualification-db.word-unknown (format, host), qualification-db.files-empty,
   qualification-db.files-unordered, qualification-db.field-type, qualification-db.schema-refused (the DDL refused a
   value), qualification-db.not-a-store, qualification-db.not-a-user-layer, qualification-db.schema-other, or the
   contract loader's own code (err->code). Added at 0.1.15; the soname is kept. */
int  pqdb_put_no_figures(pqdb_scope scope, const pqdb_place *place, const char *format, const char *uri, const char *host,
                         const char *reason, const char *at, int n, const char *const *path, const char *const *sha256,
                         pqdb_error *err);

/** One record with figures (section 6.1; the Python writer's put): `record` holds `len` bytes of a qualification record
   (plugin-qualify.qualification-record/1, JSON), `offer` and `host_class` the key's other words. The layer's record of
   the same shadow key (sha256, format, uri, offer, host class) is replaced whole, the plugin's records with no figures
   go (section 6.0), and one claim is made per measured cell. The record is named by its probe file's name without
   `.<offer>.probe.json`.
   PRE: scope a pqdb_scope (or place->layer given); record given when len > 0 (checked). A word outside the installed
   domains, or a record that is not a JSON object as section 3.5 describes it, is a refusal, below, not a broken PRE.
   POST: 0 and the record in the layer, the same rows plugin-qualification-db-write puts for the same input
   (test/test_writer_parity.sh); or a refusal, nothing written, by the Python's names: qualification-db.file-unreadable
   (not JSON), .field-type, .field-unmapped, .field-absent, .empty-object, .array-empty, .word-unknown,
   .file-scheme-unknown, .path-absolute, .files-empty, .files-duplicate, .files-unordered, .binary-not-in-files,
   .key-not-the-binary, .file-name, .schema-refused, .not-a-store, .not-a-user-layer, .schema-other, or the contract
   loader's own code. Added at 0.1.15; the soname is kept. */
int  pqdb_put(pqdb_scope scope, const pqdb_place *place, const char *offer, const char *host_class, const char *record,
              size_t len, pqdb_error *err);

/** The layer's record of a shadow key (sha256, format, uri, offer, host class), and its plugin row when no record of it
   is left. A key the layer does not hold, and a layer that is not there, are no error and change nothing; the base is
   never touched.
   PRE: scope a pqdb_scope (or place->layer given) (checked). A sha256 that is not 64 lower-case hex digits, or a
   missing key field, is a refusal, below, not a broken PRE.
   POST: 0; or a refusal (qualification-db.field-type, and the open's), nothing changed. Added at 0.1.15; the soname is
   kept. */
int  pqdb_delete(pqdb_scope scope, const pqdb_place *place, const char *sha256, const char *format, const char *uri,
                 const char *offer, const char *host_class, pqdb_error *err);

/** BUILD ONLY (tools/records-db.py): the `n` records of one set into a base being built, in ONE transaction, in their
   order. records[i] is a qualification record (JSON) whose file in the set is <names[i]>.<offers[i]>.qualification.json;
   it is held under the set (set_class, set_name) the base already holds, as the base holds it. No record is replaced,
   no claim is written and no word of the store: the builder settles the claims between sets and writes the words.
   PRE: base, set_class and set_name given; n >= 0, and records, names and offers given (n strings each) when n >= 1
   (checked). A base that is no base, a set it does not hold, a word outside the installed domains or a record that is
   not a record are refusals, below, not a broken PRE.
   POST: 0 and the n records in the base in their order; or a refusal and the base as it was, *refused_at (may be NULL)
   the index of the record refused (-1 when none was), and err->message naming it as <set_class>/<set_name>/<file name>:
   the refusals of pqdb_put, and qualification-db.not-a-base (store_info does not say a base, or a user_version neither 0
   nor PQDB_SCHEMA_VERSION), qualification-db.set-absent (the base holds no such set). Added at 0.1.15; the soname is
   kept. */
int  pqdb_put_base(const char *base, const char *set_class, const char *set_name, const char *contract_dir, int n,
                   const char *const *records, const char *const *names, const char *const *offers, int *refused_at,
                   pqdb_error *err);

#ifdef __cplusplus
}
#endif

#endif
