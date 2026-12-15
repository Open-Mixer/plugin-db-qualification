# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
#
# The reader and writer of the qualification store: libplugin-qualification-db.so.0, its command plugin-qualification-db
# and plugin-qualification-db.pc (this repository's qualification store spec, sections 6, 6.1 and 7). `make check` builds
# them, runs the reader's tests against fixture stores built from schema/qualification.sql, and the writer's tests: its
# pre and post conditions, and the parity of the C writer with tools/qualification_db.py over a record set of each class.
#
# SQLITE_* and DOMAIN_* are the compile and link flags of sqlite3 (3.37.0 or later) and libomx-domain; they default
# to what pkg-config says.

CC       ?= cc
CFLAGS   ?= -O2 -g
# messages are bounded by pqdb_error.message: a long path truncates, by design
WARN     := -Wall -Wextra -Werror -Wno-format-truncation -std=c11
PREFIX   ?= /usr
LIBDIR   ?= $(PREFIX)/lib
BINDIR   ?= $(PREFIX)/bin
INCLUDEDIR ?= $(PREFIX)/include
DATADIR  ?= $(PREFIX)/share
MANDIR   ?= $(DATADIR)/man
DESTDIR  ?=
SQLITE_CFLAGS ?= $(shell pkg-config --cflags sqlite3)
SQLITE_LIBS   ?= $(shell pkg-config --libs sqlite3)
DOMAIN_CFLAGS ?= $(shell pkg-config --cflags libomx-domain)
DOMAIN_LIBS   ?= $(shell pkg-config --libs libomx-domain)
# <omxcontract/omx_check.h>: OMXC_PRE and OMXC_POST, the checked conditions of every touched function (omx-contract's
# -devel, the channel's; docs/contract-ratchet.md there)
OMXC_CFLAGS   ?= $(shell pkg-config --cflags omx-contract)
# <plugin-db/pin.h>: the digest of a file, which the migration from 3 to 4 rehashes installed files with (spec 3.8)
PIN_CFLAGS    ?= $(shell pkg-config --cflags plugin-db)
PIN_LIBS      ?= $(shell pkg-config --libs libcrypto)
# the contract directory libomx-domain was built for: omx_domain_open() reads it, and the scope tests redirect it
CONTRACTDIR   ?= $(shell pkg-config --variable=contractdir libomx-domain)
VERSION  ?= $(shell sed -n '1s/^[^(]*(\([^)]*\)).*/\1/p' debian/changelog)

SONAME  := libplugin-qualification-db.so.0
BUILD   := build
INC     := -Iinclude

lib: $(BUILD)/$(SONAME)
cmd: $(BUILD)/plugin-qualification-db
all: lib cmd

$(BUILD):
	mkdir -p $(BUILD)

# the DDL and the migration of a user layer, as C strings: the reader migrates a user layer with the same files the writer
# runs (spec section 3.6), and links no file of the schema package
MIGRATION := schema/migrations/1-to-5.sql schema/migrations/2-to-5.sql schema/migrations/3-to-5.sql schema/migrations/4-to-5.sql
$(BUILD)/pqdb_sql.h: schema/qualification.sql $(MIGRATION) | $(BUILD)
	{ printf 'static const char PQDB_DDL[] =\n'; sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' schema/qualification.sql; \
	  printf ';\nstatic const char PQDB_MIGRATION_1_TO_5[] =\n'; sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' schema/migrations/1-to-5.sql; \
	  printf ';\nstatic const char PQDB_MIGRATION_2_TO_5[] =\n'; sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' schema/migrations/2-to-5.sql; \
	  printf ';\nstatic const char PQDB_MIGRATION_3_TO_5[] =\n'; sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' schema/migrations/3-to-5.sql; \
	  printf ';\nstatic const char PQDB_MIGRATION_4_TO_5[] =\n'; sed -e 's/\\/\\\\/g' -e 's/"/\\"/g' -e 's/^/"/' -e 's/$$/\\n"/' schema/migrations/4-to-5.sql; \
	  printf ';\n'; } > $@.tmp && mv $@.tmp $@

# the word columns (schema/word-columns.tsv, section 3.4) as a C table: the one declaration the Python writer reads too
$(BUILD)/pqdb_words.h: schema/word-columns.tsv | $(BUILD)
	{ printf 'static const struct { const char *tbl, *col, *items; } PQDB_WORD_COLUMNS[] = {\n'; \
	  awk -F '\t' '/^#/ || NF == 0 { next } NF != 3 { print "word-columns.tsv:" NR ": not 3 fields" > "/dev/stderr"; exit 1 } \
	    { printf "    { \"%s\", \"%s\", \"%s\" },\n", $$1, $$2, $$3 }' schema/word-columns.tsv; \
	  printf '};\n'; } > $@.tmp && mv $@.tmp $@

# only pqdb_* is exported: src/pqdb.map names it and hides the rest
$(BUILD)/$(SONAME): src/pqdb.c src/pqdb_record.c src/pqdb_record.h src/pqdb_json.c src/pqdb_json.h src/pqdb_record_map.h src/pqdb.map \
  include/plugin-qualification-db/pqdb.h $(BUILD)/pqdb_sql.h $(BUILD)/pqdb_words.h | $(BUILD)
	$(CC) $(WARN) $(CFLAGS) $(CPPFLAGS) -fPIC $(INC) -I$(BUILD) $(PIN_CFLAGS) $(SQLITE_CFLAGS) $(DOMAIN_CFLAGS) $(OMXC_CFLAGS) -shared \
	  -Wl,-soname,$(SONAME) -Wl,--version-script=src/pqdb.map $(LDFLAGS) src/pqdb.c src/pqdb_record.c src/pqdb_json.c -o $@ $(SQLITE_LIBS) $(DOMAIN_LIBS) $(PIN_LIBS)
	ln -sf $(SONAME) $(BUILD)/libplugin-qualification-db.so

$(BUILD)/plugin-qualification-db: src/plugin-qualification-db.c $(BUILD)/$(SONAME)
	$(CC) $(WARN) $(CFLAGS) $(CPPFLAGS) $(INC) $(OMXC_CFLAGS) $(LDFLAGS) src/plugin-qualification-db.c -o $@ \
	  -L$(BUILD) -lplugin-qualification-db -Wl,-rpath,'$$ORIGIN'

# the .pc is made from the template at install time, with that install's own PREFIX, LIBDIR and DATADIR: no copy
# built earlier (a staged test install) can carry another prefix
# the DDL (plugin-qualification-db-schema) and the writer's module and command (-write) share one directory: the module
# finds the DDL beside itself
# the data of plugin-qualification-db-schema, which needs no build: the DDL, its migrations, and the bench plugin
# inventory with its schema (one inventory every bench reads its rows from)
install-data:
	install -d $(DESTDIR)$(DATADIR)/plugin-qualification-db/migrations
	install -m 0644 schema/qualification.sql schema/word-columns.tsv $(DESTDIR)$(DATADIR)/plugin-qualification-db/
	install -m 0644 $(MIGRATION) $(DESTDIR)$(DATADIR)/plugin-qualification-db/migrations/
	install -m 0644 inventory/bench-plugins.json schema/bench-plugins.schema.json $(DESTDIR)$(DATADIR)/plugin-qualification-db/

install: all install-data
	install -d $(DESTDIR)$(MANDIR)/man1 $(DESTDIR)$(LIBDIR)/pkgconfig $(DESTDIR)$(BINDIR) $(DESTDIR)$(INCLUDEDIR)/plugin-qualification-db
	install -m 0755 $(BUILD)/$(SONAME) $(DESTDIR)$(LIBDIR)/
	ln -sf $(SONAME) $(DESTDIR)$(LIBDIR)/libplugin-qualification-db.so
	install -m 0755 $(BUILD)/plugin-qualification-db $(DESTDIR)$(BINDIR)/
	install -m 0644 man/plugin-qualification-db.1 $(DESTDIR)$(MANDIR)/man1/
	install -m 0644 include/plugin-qualification-db/pqdb.h $(DESTDIR)$(INCLUDEDIR)/plugin-qualification-db/
	install -m 0644 tools/qualification_db.py $(DESTDIR)$(DATADIR)/plugin-qualification-db/
	sed -e 's|@MODULEDIR@|$(DATADIR)/plugin-qualification-db|' tools/plugin-qualification-db-write \
	  > $(DESTDIR)$(BINDIR)/plugin-qualification-db-write
	chmod 0755 $(DESTDIR)$(BINDIR)/plugin-qualification-db-write
	install -m 0644 man/plugin-qualification-db-write.1 $(DESTDIR)$(MANDIR)/man1/
	sed -e 's|@PREFIX@|$(PREFIX)|' -e 's|@LIBDIR@|$(LIBDIR)|' -e 's|@INCLUDEDIR@|$(INCLUDEDIR)|' \
	  -e 's|@DATADIR@|$(DATADIR)|' -e 's|@VERSION@|$(VERSION)|' plugin-qualification-db.pc.in \
	  > $(DESTDIR)$(LIBDIR)/pkgconfig/plugin-qualification-db.pc
	chmod 0644 $(DESTDIR)$(LIBDIR)/pkgconfig/plugin-qualification-db.pc

# ---- tests ----
$(BUILD)/test_reader: test/test_reader.c $(BUILD)/$(SONAME)
	$(CC) $(WARN) $(CFLAGS) $(INC) $(SQLITE_CFLAGS) $(LDFLAGS) test/test_reader.c -o $@ \
	  -L$(BUILD) -lplugin-qualification-db -Wl,-rpath,'$$ORIGIN' $(SQLITE_LIBS)

$(BUILD)/pin_digest: test/pin_digest.c | $(BUILD)
	$(CC) $(WARN) $(CFLAGS) $(PIN_CFLAGS) $(LDFLAGS) test/pin_digest.c -o $@ $(PIN_LIBS)

$(BUILD)/shim.so: test/shim.c | $(BUILD)
	$(CC) -Wall -Wextra -O1 -fPIC -shared test/shim.c -o $@ -ldl

check: $(BUILD)/test_reader $(BUILD)/plugin-qualification-db $(BUILD)/shim.so $(BUILD)/pin_digest
	rm -rf $(BUILD)/fixtures
	python3 test/make-fixtures.py $(BUILD)/fixtures
	$(BUILD)/test_reader $(BUILD)/fixtures test/fixtures
	LD_PRELOAD=$(abspath $(BUILD)/shim.so) PQDB_TEST_CONTRACTDIR=$(CONTRACTDIR) \
	  $(BUILD)/test_reader $(BUILD)/fixtures $(abspath test/fixtures) scopes
	sh tools/hosting-skip-ends.sh --self-test
	sh test/test_no_copy.sh src
	sh test/test_pool_round_trip.sh $(BUILD)/test_reader $(CONTRACTDIR)
	sh test/test_no_figures.sh $(BUILD)/test_reader $(CONTRACTDIR)
	sh test/test_scheme_round_trip.sh $(BUILD)/plugin-qualification-db $(CONTRACTDIR)
	python3 test/test_writer.py $(BUILD)/plugin-qualification-db $(CONTRACTDIR)
	python3 test/test_writer_parity.py $(BUILD)/plugin-qualification-db $(CONTRACTDIR)
	sh test/test_rehash.sh $(BUILD)/test_reader $(CONTRACTDIR) $(BUILD)/pin_digest
	sh test/test_record_map.sh
	sh test/test_writer_parity.sh $(abspath $(BUILD)/$(SONAME)) $(abspath $(BUILD)/plugin-qualification-db) $(CONTRACTDIR)
	PDQ_PIN_DIGEST=$(abspath $(BUILD)/pin_digest) python3 tools/test-elf-load-records.py
	sh test/test_nm.sh $(BUILD)/$(SONAME)
	sh test/test_cxx.sh $(BUILD)
	PQDB_TEST_CONTRACTDIR=$(CONTRACTDIR) sh test/test_command.sh $(BUILD)/plugin-qualification-db $(BUILD)/fixtures test/fixtures $(abspath $(BUILD)/shim.so)
	rm -rf $(BUILD)/stage
	$(MAKE) install DESTDIR=$(abspath $(BUILD)/stage) PREFIX=/usr
	sh test/test_install.sh $(abspath $(BUILD)/stage) $(LIBDIR)
	rm -rf $(BUILD)/stage2
	$(MAKE) install DESTDIR=$(abspath $(BUILD)/stage2) PREFIX=/usr/local LIBDIR=/usr/local/lib DATADIR=/usr/local/share
	sh test/test_prefix.sh $(abspath $(BUILD)/stage2)

clean:
	rm -rf $(BUILD)

.PHONY: lib cmd all install install-data check clean

# The contract ratchet (omx-contract's omx-contract-ratchet, docs/contract-ratchet.md there; never a copy here, #164): every
# exported function a change touches states PRE: and POST: (or doxygen's @pre and @post) in its doc comment and checks its PRE;
# judged against the merge base with devel (CONTRACT_BASE=<ref> names another), so only touched code is held to it and
# nothing is rewritten in bulk. OMX_CONTRACT_RATCHET=<command> runs another build of the tool.
OMX_CONTRACT_RATCHET ?= omx-contract-ratchet
.PHONY: contract-ratchet
contract-ratchet:
	$(OMX_CONTRACT_RATCHET) --self-test c py
	$(OMX_CONTRACT_RATCHET) c . --src include --src src
	$(OMX_CONTRACT_RATCHET) py . --src tools
