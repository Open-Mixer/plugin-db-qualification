#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""inventory/bench-plugins.json, the one bench plugin inventory: it validates against its schema, names each bench's
row once, carries no instrument or MIDI-only flag (those come from the TTL type), and every pattern compiles; the
install puts it, and its schema, beside the DDL.

    python3 -m unittest tools/test_bench_inventory.py
"""
import json
import os
import re
import subprocess
import tempfile
import unittest

import jsonschema

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
INVENTORY = os.path.join(ROOT, "inventory", "bench-plugins.json")
SCHEMA = os.path.join(ROOT, "schema", "bench-plugins.schema.json")
# the name each bench gives its row
ROW_NAME = {"desk": "key", "clap-core": "row", "zynthian": "slug"}


def problems(doc, schema):
    """what is wrong with an inventory document, [] when nothing. Pre: doc and schema are parsed JSON. Post: one
    string per problem"""
    out = [f"schema: {'/'.join(map(str, e.absolute_path))}: {e.message}"
           for e in jsonschema.Draft202012Validator(schema).iter_errors(doc)]
    seen = {}
    for pid, p in doc.get("plugins", {}).items():
        for bench, row in p.get("benches", {}).items():
            name = row.get(ROW_NAME.get(bench, ""))
            if (bench, name) in seen:
                out.append(f"{bench} row {name!r}: in {seen[bench, name]} and {pid}")
            seen[bench, name] = pid
        for pat in p.get("match", []) + ([p["exclude"]] if "exclude" in p else []):
            try:
                re.compile(pat)
            except re.error as e:
                out.append(f"{pid}: pattern {pat!r}: {e}")
    return out


class Inventory(unittest.TestCase):
    def setUp(self):
        with open(SCHEMA) as f:
            self.schema = json.load(f)
        with open(INVENTORY) as f:
            self.doc = json.load(f)

    def test_valid(self):
        self.assertEqual(problems(self.doc, self.schema), [])

    def test_every_bench_has_rows(self):
        for bench in ROW_NAME:
            self.assertTrue(any(bench in p["benches"] for p in self.doc["plugins"].values()), bench)

    def test_refuses_an_instrument_flag(self):
        p = next(iter(self.doc["plugins"].values()))
        p["instrument"] = True
        self.assertTrue(any("instrument" in m for m in problems(self.doc, self.schema)))

    def test_refuses_a_row_named_twice(self):
        a, b = list(self.doc["plugins"].values())[:2]
        a["benches"] = {"desk": {"key": "same"}}
        b["benches"] = {"desk": {"key": "same"}}
        self.assertTrue(any("row 'same'" in m for m in problems(self.doc, self.schema)))

    def test_refuses_a_bad_pattern(self):
        p = next(iter(self.doc["plugins"].values()))
        p["match"] = ["("]
        self.assertTrue(any("pattern" in m for m in problems(self.doc, self.schema)))

    def test_installed_beside_the_ddl(self):
        with tempfile.TemporaryDirectory() as stage:
            subprocess.run(["make", "-s", "-C", ROOT, "install-data", f"DESTDIR={stage}", "PREFIX=/usr"], check=True)
            share = os.path.join(stage, "usr", "share", "plugin-qualification-db")
            for src, name in ((INVENTORY, "bench-plugins.json"), (SCHEMA, "bench-plugins.schema.json")):
                with open(src, "rb") as a, open(os.path.join(share, name), "rb") as b:
                    self.assertEqual(a.read(), b.read(), name)


if __name__ == "__main__":
    unittest.main()
