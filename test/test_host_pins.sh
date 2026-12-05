#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
# plugin-hostd's own pins in the store (spec section 3.10; plugin-hostd#429), written by plugin-qualification-db-write
# and read back through the reader (the command's `pins`, pqdb_host_pins and pqdb_pins_accepted):
#   - the old files (the pin store, its .accepted, the *.pins of pins.d) imported answer the same pins, line for line;
#   - an imported state file is renamed <file>.imported, and a second import changes nothing;
#   - a package's pins are replaced by its next install and removed by its uninstall;
#   - the learned pins and the choices are replaced whole by the daemon's hand-over;
#   - a verdict no item holds is refused by name and nothing is written.
# usage: test_host_pins.sh <plugin-qualification-db> <contract dir>
set -eu
CMD=$1
CDIR=$2
HERE=$(cd "$(dirname "$0")" && pwd)
WRITE="python3 $HERE/../tools/plugin-qualification-db-write"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT
fails=0
fail() { echo "FAIL: $*"; fails=$((fails + 1)); }
pins() { "$CMD" pins --base "$T/none.sqlite" --user "$T/layer/qualification.sqlite" --packages "$T/layer/qualification.sqlite" \
             --contract-dir "$CDIR"; }

A=0000000000000000000000000000000000000000000000000000000000000000
B=1111111111111111111111111111111111111111111111111111111111111111
C=2222222222222222222222222222222222222222222222222222222222222222
L=3333333333333333333333333333333333333333333333333333333333333333

mkdir -p "$T/state/plugin-hostd" "$T/pins.d" "$T/layer"
# the pin store as plugin-hostd 0.23 wrote it: the verb in front, a quoted uri with a blank, a learned layout, a verdict
cat > "$T/state/plugin-hostd/pins" <<EOF
pin_set lv2:http://example.org/a manifest.ttl=$A,a.so=$B - verdict=in-process
pin_set "clap:/c/Surge XT.clap#org.surge" Surge%20XT.clap=$C omx-layout/1:$L verdict=isolated pool=cores
EOF
cat > "$T/state/plugin-hostd/pins.accepted" <<EOF
# plugins the user chose to load although their qualification refused them (pin_accept)
lv2:http://example.org/refused
EOF
# two packages' files; the later pin of one uri in a file wins, a refusal is never replaced
cat > "$T/pins.d/10-vendor.pins" <<EOF
lv2:http://example.org/refused manifest.ttl=$A,r.so=$C - verdict=refused
lv2:http://example.org/refused manifest.ttl=$A,r.so=$C - verdict=in-process
EOF
cat > "$T/pins.d/20-other.pins" <<EOF
# a comment, and a blank line

lv2:http://example.org/b manifest.ttl=$B - verdict=isolated
EOF

$WRITE import-pins --scope user --root "$T/layer" --state-dir "$T/state" --pins-dir "$T/pins.d" --contract-dir "$CDIR" \
    --at 2026-12-05T00:00:00Z || fail "the import of the old files"
pins > "$T/got" || fail "the pins read back"
cat > "$T/want" <<EOF
learned "clap:/c/Surge XT.clap#org.surge" Surge%20XT.clap=$C omx-layout/1:$L verdict=isolated pool=cores
learned lv2:http://example.org/a manifest.ttl=$A,a.so=$B - verdict=in-process
package 10-vendor lv2:http://example.org/refused manifest.ttl=$A,r.so=$C - verdict=refused
package 20-other lv2:http://example.org/b manifest.ttl=$B - verdict=isolated
accepted lv2:http://example.org/refused
EOF
diff -u "$T/want" "$T/got" || fail "the store does not answer the old files' pins"
[ -f "$T/state/plugin-hostd/pins.imported" ] && [ ! -f "$T/state/plugin-hostd/pins" ] || fail "the pin store is not renamed .imported"
[ -f "$T/state/plugin-hostd/pins.accepted.imported" ] || fail "the .accepted is not renamed .imported"
[ -f "$T/pins.d/10-vendor.pins" ] || fail "a package's file was renamed"

# a second import: nothing of the state is read again, the packages' rows are the same
$WRITE import-pins --scope user --root "$T/layer" --state-dir "$T/state" --pins-dir "$T/pins.d" --contract-dir "$CDIR" \
    --at 2026-12-06T00:00:00Z || fail "a second import"
pins > "$T/got2"
diff -u "$T/want" "$T/got2" || fail "a second import changed the pins"

# a package's next install replaces its pins; its uninstall removes them
printf 'lv2:http://example.org/c manifest.ttl=%s - verdict=refused\n' "$A" > "$T/new.pins"
$WRITE package-pins --scope system --package 20-other --root "$T/layer" --contract-dir "$CDIR" "$T/new.pins" || fail "a package's install"
pins | grep -q "^package 20-other lv2:http://example.org/c .* verdict=refused$" || fail "the package's new pin"
pins | grep -q "example.org/b" && fail "the package's old pin stayed"
$WRITE package-pins --scope system --package 20-other --root "$T/layer" --contract-dir "$CDIR" || fail "a package's uninstall"
pins | grep -q "^package 20-other" && fail "the uninstalled package's pins stayed"

# the daemon hands over its whole table: learned pins and choices are replaced whole
printf 'pin_set lv2:http://example.org/d manifest.ttl=%s -\n' "$B" | \
    $WRITE learned-pins --scope user --root "$T/layer" --contract-dir "$CDIR" || fail "the learned pins' hand-over"
printf 'lv2:http://example.org/x\n' | $WRITE accepted --scope user --root "$T/layer" --contract-dir "$CDIR" || fail "the choices' hand-over"
pins > "$T/got3"
[ "$(grep -c '^learned ' "$T/got3")" = 1 ] && grep -q "^learned lv2:http://example.org/d manifest.ttl=$B -$" "$T/got3" \
    || fail "the learned pins are not exactly the hand-over: $(cat "$T/got3")"
[ "$(grep '^accepted ' "$T/got3")" = "accepted lv2:http://example.org/x" ] || fail "the choices are not exactly the hand-over"
grep -q "^package 10-vendor" "$T/got3" || fail "the hand-over touched a package's pins"

# a verdict no item holds: refused by name, nothing written
printf 'lv2:http://example.org/e manifest.ttl=%s - verdict=bogus\n' "$B" | \
    $WRITE learned-pins --scope user --root "$T/layer" --contract-dir "$CDIR" 2> "$T/err" && fail "a bogus verdict was written"
grep -q "refused: word-unknown" "$T/err" || fail "the bogus verdict is not refused by name: $(cat "$T/err")"
pins > "$T/got4"
diff -u "$T/got3" "$T/got4" || fail "a refused hand-over changed the layer"

# a line that is no pin refuses the whole import, and nothing is renamed
mkdir -p "$T/state2/plugin-hostd"
printf 'lv2:http://example.org/f notafile -\n' > "$T/state2/plugin-hostd/pins"
$WRITE import-pins --scope user --root "$T/layer" --state-dir "$T/state2" --contract-dir "$CDIR" 2> "$T/err" \
    && fail "an old line that is no pin was imported"
grep -q "refused: pin-line" "$T/err" || fail "the bad line is not refused by name"
[ -f "$T/state2/plugin-hostd/pins" ] || fail "a refused import renamed the old file"

# a layer at 4 (the tables of 5 absent), with its domains listed or none, is migrated to 5 on open and keeps its rows; a
# layer that lists no domain checks no word after it either (the host_pin rows of word_check need the qualification
# domain listed: a foreign key)
for domains in listed none; do
    mkdir -p "$T/v4-$domains"
    printf 'lv2:http://example.org/keep\n' | $WRITE accepted --scope user --root "$T/v4-$domains" --contract-dir "$CDIR" \
        || fail "the layer to take back to 4 ($domains)"
    python3 - "$T/v4-$domains/qualification.sqlite" "$domains" <<'PY' || fail "the layer at 4 ($domains)"
import sqlite3, sys
db = sqlite3.connect(sys.argv[1])
db.execute("PRAGMA foreign_keys = OFF")
db.execute("DELETE FROM word_check WHERE tbl = 'host_pin'")
if sys.argv[2] == "none":
    db.execute("DELETE FROM word_check")
    db.execute("DELETE FROM store_domain")
db.execute("CREATE TABLE keep AS SELECT * FROM pin_accepted")   # what 4 held, by another name: 5's tables go
for t in ("host_pin_file", "host_pin", "pin_accepted"):
    db.execute("DROP TABLE %s" % t)
db.execute("DROP TABLE keep")
db.execute("PRAGMA user_version = 4")
db.commit()
PY
    "$CMD" pins --base "$T/none.sqlite" --user "$T/v4-$domains/qualification.sqlite" --contract-dir "$CDIR" > "$T/v4.out" 2>&1 \
        || fail "a layer at 4 ($domains) is not migrated: $(cat "$T/v4.out")"
    v=$(python3 -c 'import sqlite3, sys; print(sqlite3.connect(sys.argv[1]).execute("PRAGMA user_version").fetchone()[0])' \
        "$T/v4-$domains/qualification.sqlite")
    [ "$v" = 5 ] || fail "the layer at 4 ($domains) is at $v after the open"
done

if [ "$fails" -ne 0 ]; then
    echo "test_host_pins: $fails failed"
    exit 1
fi
echo "test_host_pins: ok"
