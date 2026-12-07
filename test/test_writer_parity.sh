#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
# The C writer and the Python writer make the same layer (the qualification recut, wave W1; test/writer_parity.py):
#   1. the command's put, delete and no-figures verbs against the Python writer, over the first records of one Pi 5 set
#      and one x86-64 set: every layer the same rows (sqldiff empty) and the same bytes, and the broken records refused
#      by both under the same names;
#   2. the sabotage: the C writer built from a copy of this tree with one column mapping swapped (probe.bytes and
#      probe.loadavg's cores trade columns) must make a layer that is NOT the Python's, and the run must say so.
# The full sets (every record of records/rpi5 and records/x86-64) are `writer_parity.py ... records/*/*`, through the
# library: the proof W1 is accepted by, run once per change of the writer, too long for `make check`.
# Usage: test_writer_parity.sh <libplugin-qualification-db.so.0> <plugin-qualification-db> <contract dir>
set -u
lib=$1; cmd=$2; cdir=$3
here=$(cd "$(dirname "$0")/.." && pwd)
work=$(mktemp -d); trap 'rm -rf "$work"' EXIT
fail=0
ok() { echo "ok     $1"; }
bad() { echo "not ok $1"; fail=1; }
sets="$here/records/rpi5/zynthian-vangelis-grid-48000-256 $here/records/x86-64/fedora44-48000-128"
for s in $sets; do [ -d "$s" ] || { echo "not ok no record set $s"; exit 1; }; done
# shellcheck disable=SC2086
if python3 -I "$here/test/writer_parity.py" --lib "$lib" --cmd "$cmd" --contract-dir "$cdir" --out "$work/cmd" --limit 30 $sets \
     > "$work/out" 2>&1; then
  sed 's/^/  /' "$work/out"; ok "the command's verbs and the Python writer make the same layers"
else
  sed 's/^/  /' "$work/out"; bad "the command's verbs and the Python writer differ"
fi
# the sabotage: one column mapping swapped in a copy of the tree, the library built from it
mkdir -p "$work/tree"
(cd "$here" && tar -cf - --exclude=./records --exclude=./build --exclude=./.git .) | tar -xf - -C "$work/tree"
sed -e 's/"probe_bytes"/"@SWAP@"/' -e 's/"probe_cores"/"probe_bytes"/' -e 's/"@SWAP@"/"probe_cores"/' \
  "$here/src/pqdb_record_map.h" > "$work/tree/src/pqdb_record_map.h"
if cmp -s "$here/src/pqdb_record_map.h" "$work/tree/src/pqdb_record_map.h"; then
  bad "sabotage: the swap changed nothing in the map"
elif ! make -s -C "$work/tree" lib > "$work/make" 2>&1; then
  bad "sabotage: the sabotaged library did not build: $(tail -3 "$work/make")"
else
  python3 -I "$here/test/writer_parity.py" --lib "$work/tree/build/libplugin-qualification-db.so.0" --contract-dir "$cdir" \
    --out "$work/sab" --limit 5 "$here/records/x86-64/fedora44-48000-128" > "$work/sabout" 2>&1
  rc=$?
  if [ $rc -eq 1 ] && grep -q '^not ok .*sqldiff' "$work/sabout"; then
    ok "sabotage: one column mapping swapped in the C writer is red ($(grep '^not ok' "$work/sabout" | cut -c1-120))"
  else
    bad "sabotage: one column mapping swapped in the C writer was not caught (exit $rc): $(tail -2 "$work/sabout")"
  fi
fi
exit $fail
