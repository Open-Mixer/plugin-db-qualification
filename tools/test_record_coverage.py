#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""tools/record-coverage.py: no plugin loses its record at a cell without a replacement (owner 2026-11-30, "keep the
qualifications until we have new ones"). A records tree is committed in a temporary git repository, changed one way at a
time, and compared with the commit.

    python3 -m unittest tools/test_record_coverage.py
"""
import importlib.util
import json
import os
import shutil
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("record_coverage", os.path.join(HERE, "record-coverage.py"))
cov = importlib.util.module_from_spec(spec)
spec.loader.exec_module(cov)


def record(fmt, pid, cells):
    return {"schema": "plugin-qualify.qualification-record/1", "plugin": {"format": fmt, "id": pid},
            "measurements": {"grid": [{"rate": r, "quantum": q} for r, q in cells]}}


class Coverage(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.root = self.tmp.name
        self.git("init", "-q")
        self.git("config", "user.email", "t@example.org")
        self.git("config", "user.name", "t")
        # the rpi5 shape of 2026-11-06: one set whose records hold several cells
        self.put("rpi5/old/a.default", record("lv2", "urn:a", [(48000, 128), (48000, 256), (96000, 256)]))
        self.put("rpi5/old/b.default", record("lv2", "urn:b", [(48000, 256), (96000, 256)]))
        self.put("x86-64/f-48000-512/c.custom", record("clap", "c", [(48000, 512)]))
        self.git("add", "-A")
        self.git("-c", "commit.gpgsign=false", "-c", "core.hooksPath=/dev/null", "commit", "-qm", "base")

    def tearDown(self):
        self.tmp.cleanup()

    def git(self, *args):
        subprocess.run(["git", "-C", self.root, *args], check=True)

    def put(self, stem, rec):
        path = os.path.join(self.root, "records", stem + ".qualification.json")
        os.makedirs(os.path.dirname(path), exist_ok=True)
        with open(path, "w", encoding="utf-8") as f:
            json.dump(rec, f)

    def drop(self, rel):
        target = os.path.join(self.root, "records", rel)
        (shutil.rmtree if os.path.isdir(target) else os.remove)(target)

    def lost(self):
        return cov.lost(cov.at_ref(self.root, "HEAD"), cov.in_tree(self.root))

    def test_the_base_itself_loses_nothing(self):
        self.assertEqual(self.lost(), [])

    def test_a_record_removed_without_a_replacement_is_named(self):
        self.drop("x86-64/f-48000-512/c.custom.qualification.json")
        self.assertEqual(self.lost(), ["x86-64 clap c custom 48000/512"])

    def test_a_set_removed_names_every_plugin_and_cell_it_held(self):
        self.drop("rpi5/old")
        self.assertEqual(self.lost(), ["rpi5 lv2 urn:a default 48000/128", "rpi5 lv2 urn:a default 48000/256",
                                       "rpi5 lv2 urn:a default 96000/256", "rpi5 lv2 urn:b default 48000/256",
                                       "rpi5 lv2 urn:b default 96000/256"])

    def test_one_set_per_cell_converted_whole_loses_nothing(self):
        for r, q in ((48000, 128), (48000, 256), (96000, 256)):
            self.put(f"rpi5/old-{r}-{q}/a.default", record("lv2", "urn:a", [(r, q)]))
        for r, q in ((48000, 256), (96000, 256)):
            self.put(f"rpi5/old-{r}-{q}/b.default", record("lv2", "urn:b", [(r, q)]))
        self.drop("rpi5/old")
        self.assertEqual(self.lost(), [])

    def test_a_cell_left_out_of_the_conversion_is_named(self):
        for r, q in ((48000, 256), (96000, 256)):
            self.put(f"rpi5/old-{r}-{q}/a.default", record("lv2", "urn:a", [(r, q)]))
            self.put(f"rpi5/old-{r}-{q}/b.default", record("lv2", "urn:b", [(r, q)]))
        self.drop("rpi5/old")
        self.assertEqual(self.lost(), ["rpi5 lv2 urn:a default 48000/128"])

    def test_a_record_retired_where_a_re_measured_one_holds_the_plugin_and_cell(self):
        # b measured again at 48000/256 in another set: its old 48000/256 record may go, its 96000/256 one stays
        self.put("rpi5/new-48000-256/b.default", record("lv2", "urn:b", [(48000, 256)]))
        self.put("rpi5/old-96000-256/b.default", record("lv2", "urn:b", [(96000, 256)]))
        self.put("rpi5/old-48000-128/a.default", record("lv2", "urn:a", [(48000, 128)]))
        self.put("rpi5/old-48000-256/a.default", record("lv2", "urn:a", [(48000, 256)]))
        self.put("rpi5/old-96000-256/a.default", record("lv2", "urn:a", [(96000, 256)]))
        self.drop("rpi5/old")
        self.assertEqual(self.lost(), [])

    def test_another_plugin_at_the_cell_is_no_replacement(self):
        self.put("x86-64/g-48000-512/d.custom", record("clap", "d", [(48000, 512)]))
        self.drop("x86-64/f-48000-512")
        self.assertEqual(self.lost(), ["x86-64 clap c custom 48000/512"])

    def test_another_offer_is_no_replacement(self):
        self.put("x86-64/f-48000-512/c.default", record("clap", "c", [(48000, 512)]))
        self.drop("x86-64/f-48000-512/c.custom.qualification.json")
        self.assertEqual(self.lost(), ["x86-64 clap c custom 48000/512"])

    def test_another_class_is_no_replacement(self):
        self.put("rpi5/f-48000-512/c.custom", record("clap", "c", [(48000, 512)]))
        self.drop("x86-64/f-48000-512")
        self.assertEqual(self.lost(), ["x86-64 clap c custom 48000/512"])

    def test_the_command_exits_1_naming_the_loss_and_0_without_one(self):
        tool = os.path.join(HERE, "record-coverage.py")
        ok = subprocess.run(["python3", tool, "check", "HEAD"], cwd=self.root, capture_output=True, text=True)
        self.assertEqual(ok.returncode, 0, ok.stdout + ok.stderr)
        self.drop("rpi5/old/b.default.qualification.json")
        bad = subprocess.run(["python3", tool, "check", "HEAD"], cwd=self.root, capture_output=True, text=True)
        self.assertEqual(bad.returncode, 1)
        self.assertIn("rpi5 lv2 urn:b default 48000/256", bad.stdout)
        self.assertIn("rpi5 lv2 urn:b default 96000/256", bad.stdout)


if __name__ == "__main__":
    unittest.main()
