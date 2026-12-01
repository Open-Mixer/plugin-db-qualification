#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""The one-shot that gives the published records the elf-load/1 digest of the very binaries they were measured on,
beside the file/1 digest each entry keeps (this repository's qualification store spec, section 3.9).

    tools/elf-load-records.py index --pin-digest BIN --records DIR --out TSV CANDIDATE_DIR...
    tools/elf-load-records.py apply --index TSV [--index TSV...] DIR
    tools/elf-load-records.py verify [--base REV | --base-dir DIR] [--index TSV...] DIR

index: every regular file under the candidate directories (the packages a set was measured on, unpacked; the files
copied from a device) whose whole-file SHA-256 is the file/1 digest of an entry of a record under --records, read by
BIN, test/pin_digest.c built against plugin-db's <plugin-db/pin.h>: one line `<file/1> <scheme> <digest> <path>` (tab
separated). The pin digest is pin.h's and only pin.h's; this tool takes no digest of an ELF file itself.

apply: for every *.qualification.json under DIR whose entries are all file/1 and hold no pinDigest, when the index
holds EVERY entry's file/1 digest, each entry whose file is an ELF file (pin.h's scheme elf-load/1) gains
"pinDigest": {"scheme": "elf-load/1", "sha256": <its digest>} after its sha256. Nothing else changes: the text is
edited by inserting those lines, so each file keeps its own form (its indent, its numbers), and the edited text must
parse to the old record with exactly those fields added, or nothing is written (record-not-as-expected). A record not
wholly found keeps file/1 only, byte for byte. A second run changes nothing. Prints per set how many records hold
elf-load/1 and how many keep file/1 only.

verify: every record under DIR is the record of the base (a git revision of this repository, or a directory of the
same layout) with pinDigest fields added and nothing else (record-moved, record-added, record-gone); a pinDigest is
well formed and on a file/1 entry (pindigest-shape); with --index, every pinDigest is the index's digest of that
entry's file/1 digest (pindigest-not-the-index). Exit 1 on any refusal, each named.
"""
import argparse
import collections
import copy
import hashlib
import json
import os
import re
import subprocess
import sys
import tempfile

sys.dont_write_bytecode = True

SCHEME_ELF_LOAD = "elf-load/1"
SCHEME_FILE = "file/1"
HEX64 = re.compile(r"^[0-9a-f]{64}$")
SUFFIX = ".qualification.json"


def records(root):
    """(set label <class>/<set>, path) of every qualification record under root, in byte order"""
    for d, dirs, files in os.walk(root):
        dirs.sort()
        for n in sorted(files):
            if n.endswith(SUFFIX):
                p = os.path.join(d, n)
                yield os.path.relpath(d, root), p


def load_text(path):
    with open(path, encoding="utf-8") as f:
        return f.read()


def entry_scheme(e):
    return e.get("scheme", SCHEME_FILE)


# ---- index ------------------------------------------------------------------------------------------------------------

def wanted(root):
    out = set()
    for _, p in records(root):
        for e in json.loads(load_text(p))["binary"]["files"]:
            if entry_scheme(e) == SCHEME_FILE:
                out.add(e["sha256"])
    return out


def whole(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def pin_of(pin_digest, path):
    """(scheme, digest) from pin.h through test/pin_digest, or None for a file that has no digest"""
    r = subprocess.run([pin_digest, path], capture_output=True, text=True)
    out = r.stdout.split()
    if r.returncode != 0 or len(out) != 2 or not HEX64.match(out[1]):
        return None
    return out[0], out[1]


def cmd_index(a):
    want = wanted(a.records)
    seen = {}
    for top in a.candidates:
        for d, dirs, files in os.walk(top):
            dirs.sort()
            for n in sorted(files):
                p = os.path.join(d, n)
                if os.path.islink(p) or not os.path.isfile(p):
                    continue
                w = whole(p)
                if w not in want or w in seen:
                    continue
                got = pin_of(a.pin_digest, p)
                if got is None:
                    print(f"index: {p}: pin.h gives no digest; its records keep file/1", file=sys.stderr)
                    continue
                seen[w] = (got[0], got[1], p)
    with open(a.out, "w", encoding="utf-8") as f:
        for w in sorted(seen):
            s, dg, p = seen[w]
            f.write(f"{w}\t{s}\t{dg}\t{p}\n")
    print(f"index: {len(seen)} of {len(want)} file/1 digests of the records found ({a.out})")
    return 0


def read_index(paths):
    idx = {}
    for path in paths or ():
        with open(path, encoding="utf-8") as f:
            for line in f:
                w, s, dg, _ = line.rstrip("\n").split("\t", 3)
                if w in idx and idx[w][:2] != (s, dg):
                    raise SystemExit(f"index: {w} has two pin digests ({idx[w][0]} {idx[w][1]}, {s} {dg})")
                idx[w] = (s, dg)
    return idx


# ---- apply ------------------------------------------------------------------------------------------------------------

class NotAsExpected(Exception):
    pass


def insert(text, digests):
    """the record's text with pinDigest inserted after the sha256 of each binary.files[] entry i of `digests`
    ({i: digest}); the text's own indent kept"""
    lines = text.split("\n")
    unit = len(lines[1]) - len(lines[1].lstrip(" "))
    try:
        b = next(i for i, ln in enumerate(lines) if ln == " " * unit + '"binary": {')
        f = next(i for i in range(b + 1, len(lines)) if lines[i] == " " * (2 * unit) + '"files": [')
        end = next(i for i in range(f + 1, len(lines)) if lines[i].rstrip(",") == " " * (2 * unit) + "]")
    except StopIteration:
        raise NotAsExpected("no binary.files list in the record's text form")
    ind = " " * (4 * unit)
    shas = [i for i in range(f + 1, end) if lines[i].startswith(ind + '"sha256": "')]
    out = lines[:f + 1]
    k = 0
    for i in range(f + 1, end):
        ln = lines[i]
        if k < len(shas) and i == shas[k]:
            if k in digests:
                more = ln.endswith(",")
                out.append(ln if more else ln + ",")
                out += [ind + '"pinDigest": {', ind + " " * unit + f'"scheme": "{SCHEME_ELF_LOAD}",',
                        ind + " " * unit + f'"sha256": "{digests[k]}"', ind + ("}," if more else "}")]
            else:
                out.append(ln)
            k += 1
        else:
            out.append(ln)
    out += lines[end:]
    return "\n".join(out)


def plan(rec, idx):
    """{entry index: elf-load digest} when every entry is found, else None; {} when nothing is to be added"""
    files = rec["binary"]["files"]
    if any(entry_scheme(e) != SCHEME_FILE or "pinDigest" in e for e in files):
        return {}
    if any(e["sha256"] not in idx for e in files):
        return None
    return {i: idx[e["sha256"]][1] for i, e in enumerate(files) if idx[e["sha256"]][0] == SCHEME_ELF_LOAD}


def holds(rec):
    return any("pinDigest" in e for e in rec["binary"]["files"])


def cmd_apply(a):
    idx = read_index(a.index)
    count = collections.OrderedDict()
    refused = 0
    for label, p in records(a.dir):
        text = load_text(p)
        rec = json.loads(text)
        c = count.setdefault(label, [0, 0])
        todo = plan(rec, idx)
        if todo:
            new = insert(text, todo)
            want = copy.deepcopy(rec)
            for i, dg in todo.items():
                want["binary"]["files"][i]["pinDigest"] = {"scheme": SCHEME_ELF_LOAD, "sha256": dg}
            try:
                got = json.loads(new)
            except ValueError as e:
                got = e
            if got != want or list(_keys(got)) != list(_keys(want)):
                print(f"apply: refused: record-not-as-expected: {p}", file=sys.stderr)
                refused += 1
                c[1] += 1
                continue
            with open(p + ".tmp", "w", encoding="utf-8") as f:
                f.write(new)
            os.replace(p + ".tmp", p)
            rec = got
        c[0 if holds(rec) else 1] += 1
    total = [0, 0]
    for label, (w, wo) in count.items():
        print(f"{label}: {w} gained elf-load/1, {wo} kept file/1 only")
        total[0] += w
        total[1] += wo
    print(f"all: {total[0]} gained elf-load/1, {total[1]} kept file/1 only")
    return 1 if refused else 0


def _keys(rec):
    """the key order of each binary.files entry: an insert keeps the rest of the order as it was"""
    for e in rec["binary"]["files"]:
        yield tuple(e)


# ---- verify -----------------------------------------------------------------------------------------------------------

def strip(rec):
    rec = copy.deepcopy(rec)
    for e in rec["binary"]["files"]:
        e.pop("pinDigest", None)
    return rec


def cmd_verify(a):
    bad = []
    tmp = None
    base = a.base_dir
    if a.base:
        tmp = tempfile.TemporaryDirectory()
        rel = os.path.relpath(os.path.abspath(a.dir), _toplevel(a.dir))
        arc = subprocess.run(["git", "-C", _toplevel(a.dir), "archive", a.base, rel], capture_output=True, check=True)
        subprocess.run(["tar", "-x", "-C", tmp.name], input=arc.stdout, check=True)
        base = os.path.join(tmp.name, rel)
    idx = read_index(a.index)
    old = {os.path.relpath(p, base): p for _, p in records(base)} if base else None
    count = collections.OrderedDict()
    seen = set()
    for label, p in records(a.dir):
        r = os.path.relpath(p, a.dir)
        seen.add(r)
        rec = json.loads(load_text(p))
        c = count.setdefault(label, [0, 0])
        c[0 if holds(rec) else 1] += 1
        if old is not None and r not in old:
            bad.append(f"record-added: {r}")
            continue
        if old is not None and strip(rec) != json.loads(load_text(old[r])):
            bad.append(f"record-moved: {r}: it differs from the base by more than pinDigest")
        for i, e in enumerate(rec["binary"]["files"]):
            pd = e.get("pinDigest")
            if pd is None:
                continue
            if (entry_scheme(e) != SCHEME_FILE or not isinstance(pd, dict) or set(pd) != {"scheme", "sha256"}
                    or pd["scheme"] != SCHEME_ELF_LOAD or not HEX64.match(str(pd["sha256"]))):
                bad.append(f"pindigest-shape: {r}: binary.files[{i}]")
            elif a.index and idx.get(e["sha256"]) != (SCHEME_ELF_LOAD, pd["sha256"]):
                bad.append(f"pindigest-not-the-index: {r}: binary.files[{i}] {e['path']}")
    for r in sorted(set(old or ()) - seen):
        bad.append(f"record-gone: {r}")
    for label, (w, wo) in count.items():
        print(f"{label}: {w} hold elf-load/1, {wo} file/1 only")
    for b in bad:
        print(f"verify: refused: {b}")
    print(f"verify: {len(seen)} records, {len(bad)} refusals")
    if tmp:
        tmp.cleanup()
    return 1 if bad else 0


def _toplevel(d):
    return subprocess.run(["git", "-C", d, "rev-parse", "--show-toplevel"], capture_output=True, text=True,
                          check=True).stdout.strip()


def main(argv):
    ap = argparse.ArgumentParser(prog="elf-load-records.py", description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="cmd", required=True)
    i = sub.add_parser("index")
    i.add_argument("--pin-digest", required=True, help="test/pin_digest built against plugin-db's pin.h")
    i.add_argument("--records", required=True, help="the records whose file/1 digests are looked for")
    i.add_argument("--out", required=True)
    i.add_argument("candidates", nargs="+")
    p = sub.add_parser("apply")
    p.add_argument("--index", action="append", required=True)
    p.add_argument("dir")
    v = sub.add_parser("verify")
    g = v.add_mutually_exclusive_group()
    g.add_argument("--base", help="a git revision of this repository")
    g.add_argument("--base-dir", help="a directory of the same layout as DIR")
    v.add_argument("--index", action="append")
    v.add_argument("dir")
    a = ap.parse_args(argv)
    return {"index": cmd_index, "apply": cmd_apply, "verify": cmd_verify}[a.cmd](a)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
