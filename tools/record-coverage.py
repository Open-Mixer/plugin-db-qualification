#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""No plugin loses its record at a cell without a replacement (owner 2026-11-30: "keep the qualifications until we have
new ones").

    tools/record-coverage.py check <base ref>

reads every *.qualification.json under records/ at <base ref> and in the working tree, each as the cells it holds: one
line per class, plugin (format and id), offer (the file name's last word) and cell (measurements.grid). A line the base
holds and the tree does not is a record lost without a replacement: each is printed and the command exits 1. A record may
move to another set, be split into one set per cell, or be retired where another record (a re-measure) holds the same
class, plugin, offer and cell; the line stays covered. The check workflow runs it on a pull request against its base.
"""
import json
import os
import subprocess
import sys

RECORD = ".qualification.json"
RECORDS = "records"


def lines_of(path, rec):
    """{(class, format, id, offer, rate, quantum)} the record at records/<class>/<set>/<name>.<offer>.qualification.json
    holds."""
    parts = path.split("/")
    cls, fname = parts[1], parts[-1]
    offer = fname[: -len(RECORD)].rpartition(".")[2]
    plugin = rec.get("plugin") or {}
    grid = (rec.get("measurements") or {}).get("grid") or []
    return {(cls, plugin.get("format"), plugin.get("id"), offer, g.get("rate"), g.get("quantum"))
            for g in grid if isinstance(g, dict)}


def _is_record(path):
    parts = path.split("/")
    return len(parts) == 4 and parts[0] == RECORDS and path.endswith(RECORD)


def in_tree(root):
    out = set()
    base = os.path.join(root, RECORDS)
    for d, _, files in os.walk(base):
        for f in files:
            rel = os.path.relpath(os.path.join(d, f), root).replace(os.sep, "/")
            if _is_record(rel):
                with open(os.path.join(root, rel), encoding="utf-8") as fh:
                    out |= lines_of(rel, json.load(fh))
    return out


def at_ref(root, ref):
    names = subprocess.run(["git", "-C", root, "ls-tree", "-r", "--name-only", ref, "--", RECORDS],
                           check=True, capture_output=True, text=True).stdout.split("\n")
    paths = [p for p in names if _is_record(p)]
    if not paths:
        return set()
    batch = subprocess.run(["git", "-C", root, "cat-file", "--batch"], check=True, capture_output=True,
                           input="".join(f"{ref}:{p}\n" for p in paths).encode())
    data, out, at = batch.stdout, set(), 0
    for p in paths:
        nl = data.index(b"\n", at)
        size = int(data[at:nl].split()[2])
        out |= lines_of(p, json.loads(data[nl + 1: nl + 1 + size]))
        at = nl + 1 + size + 1
    return out


def show(line):
    cls, fmt, pid, offer, rate, quantum = line
    return f"{cls} {fmt} {pid} {offer} {rate}/{quantum}"


def lost(base, head):
    return sorted(show(x) for x in base - head)


def main(argv, root=None):
    if len(argv) != 2 or argv[0] != "check":
        print(__doc__)
        return 2
    root = root or subprocess.run(["git", "rev-parse", "--show-toplevel"], check=True, capture_output=True,
                                  text=True).stdout.strip()
    base, head = at_ref(root, argv[1]), in_tree(root)
    gone = lost(base, head)
    for g in gone:
        print(f"lost without a replacement: {g}")
    if gone:
        print(f"record-coverage: {len(gone)} plugin cells of {argv[1]} have no record in the tree "
              "(keep the qualifications until we have new ones, owner 2026-11-30)")
        return 1
    print(f"record-coverage: every one of the {len(base)} plugin cells of {argv[1]} keeps a record "
          f"({len(head)} in the tree)")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
