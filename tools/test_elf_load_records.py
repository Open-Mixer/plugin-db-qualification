#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""tools/elf-load-records.py (this repository's qualification store spec, section 3.9) on records copied from records/
into a temporary directory, over ELF files built here.

    PDQ_PIN_DIGEST=<build>/pin_digest python3 -m unittest tools/test_elf_load_records.py

PDQ_PIN_DIGEST is test/pin_digest.c built against plugin-db's <plugin-db/pin.h> (`make check` builds it and passes it):
the digest every assertion compares with is pin.h's, never one this test computes. With none the test fails; it never
skips.
"""
import hashlib
import importlib.util
import json
import os
import shutil
import subprocess
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
CLAP = os.path.join(ROOT, "records/x86-64/fedora44-192000-128/co.midilab.JC303@unversioned-8e3a7b84c86d.default.qualification.json")
LV2 = os.path.join(ROOT, "records/x86-64/fedora44-48000-128/"
                   "http___moddevices.com_plugins_caps_AmpVTS@9.26-0fe1291ffe40.default.qualification.json")
TOOL = os.path.join(HERE, "elf-load-records.py")


def pin_digest():
    p = os.environ.get("PDQ_PIN_DIGEST")
    if not p or not os.access(p, os.X_OK):
        raise AssertionError("PDQ_PIN_DIGEST names no pin_digest built against plugin-db's pin.h (make check sets it)")
    return p


def pin_of(path):
    """(scheme, digest): pin.h's, through test/pin_digest"""
    out = subprocess.run([pin_digest(), path], check=True, capture_output=True, text=True).stdout.split()
    return out[0], out[1]


def whole(path):
    with open(path, "rb") as f:
        return hashlib.sha256(f.read()).hexdigest()


def build_so(path, src_dir, answer=42):
    os.makedirs(src_dir, exist_ok=True)
    with open(os.path.join(src_dir, "fx.c"), "w") as f:
        f.write(f"int fx_answer(void) {{ return {answer}; }}\n")
    subprocess.run(["cc", "-shared", "-fPIC", "-O2", "-g", "-o", path, "fx.c"], cwd=src_dir, check=True)


def tool(*args):
    return subprocess.run(["python3", TOOL, *args], capture_output=True, text=True)


def load(path):
    with open(path, encoding="utf-8") as f:
        return json.load(f)


def without_pin_digest(rec):
    rec = json.loads(json.dumps(rec))
    for e in rec["binary"]["files"]:
        e.pop("pinDigest", None)
    return rec


class ElfLoadRecords(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp()
        self.addCleanup(shutil.rmtree, self.tmp)
        self.rec = os.path.join(self.tmp, "records", "x86-64", "set-48000-128")
        self.cand = os.path.join(self.tmp, "candidates")
        os.makedirs(self.rec)
        os.makedirs(self.cand)
        self.so = os.path.join(self.cand, "Fx.clap")
        build_so(self.so, os.path.join(self.tmp, "src", "one"))
        self.index = os.path.join(self.tmp, "index.tsv")

    def put(self, src, name, mutate):
        """a copy of a record of records/, as its text form keeps it (indent and all), with `mutate` applied to binary"""
        with open(src, encoding="utf-8") as f:
            text = f.read()
        rec = json.loads(text)
        mutate(rec["binary"])
        indent = 2 if text.startswith('{\n  "') else 1
        path = os.path.join(self.rec, name)
        with open(path, "w", encoding="utf-8") as f:
            f.write(json.dumps(rec, indent=indent, ensure_ascii=False) + "\n")
        return path

    def clap(self, name="Fx@unversioned-x.default.qualification.json", digest=None):
        digest = digest or whole(self.so)

        def m(b):
            b["path"] = "Fx.clap"
            b["sha256"] = digest
            b["files"] = [{"path": "Fx.clap", "sha256": digest}]
        return self.put(CLAP, name, m)

    def run_index_apply(self):
        r = tool("index", "--pin-digest", pin_digest(), "--records", os.path.join(self.tmp, "records"),
                 "--out", self.index, self.cand)
        self.assertEqual(r.returncode, 0, r.stderr)
        r = tool("apply", "--index", self.index, os.path.join(self.tmp, "records"))
        self.assertEqual(r.returncode, 0, r.stderr)
        return r

    def test_the_injection_is_an_elf_file_whose_two_digests_differ(self):
        scheme, digest = pin_of(self.so)
        self.assertEqual(scheme, "elf-load/1")
        self.assertNotEqual(digest, whole(self.so))

    def test_a_found_binary_gains_pin_h_digest_and_nothing_else_moves(self):
        path = self.clap()
        before = load(path)
        self.run_index_apply()
        after = load(path)
        scheme, digest = pin_of(self.so)
        self.assertEqual(after["binary"]["files"][0]["pinDigest"], {"scheme": scheme, "sha256": digest})
        self.assertEqual(after["binary"]["files"][0]["sha256"], whole(self.so), "the file/1 digest is kept")
        self.assertEqual(after["binary"]["sha256"], before["binary"]["sha256"], "the key is unchanged")
        self.assertEqual(without_pin_digest(after), before, "only pinDigest is added: no figure moves")

    def test_a_debug_only_rebuild_found_under_the_index_gives_the_same_pin_digest(self):
        two = os.path.join(self.cand, "Two.clap")
        build_so(two, os.path.join(self.tmp, "src", "two", "deeper"))
        self.assertNotEqual(whole(two), whole(self.so))
        a = self.clap("A@unversioned-a.default.qualification.json")
        b = self.clap("B@unversioned-b.default.qualification.json", digest=whole(two))
        self.run_index_apply()
        self.assertEqual(load(a)["binary"]["files"][0]["pinDigest"], load(b)["binary"]["files"][0]["pinDigest"])

    def test_a_binary_not_found_keeps_file_1_only_and_its_bytes(self):
        path = self.clap(digest="0" * 64)
        with open(path, "rb") as f:
            before = f.read()
        self.run_index_apply()
        with open(path, "rb") as f:
            self.assertEqual(f.read(), before)

    def lv2(self, with_ttl):
        ttl = os.path.join(self.cand, "Fx.ttl")
        with open(ttl, "w") as f:
            f.write("@prefix lv2: <http://lv2plug.in/ns/lv2core#> .\n")

        def m(b):
            b["path"] = "Fx.so"
            b["sha256"] = whole(self.so)
            b["files"] = [{"path": "Fx.so", "sha256": whole(self.so)},
                          {"path": "Fx.ttl", "sha256": whole(ttl) if with_ttl else "1" * 64}]
        return self.put(LV2, "lv2@1-x.default.qualification.json", m)

    def test_an_lv2_record_all_of_whose_files_are_found_gains_it_on_its_elf_file_only(self):
        path = self.lv2(with_ttl=True)
        self.run_index_apply()
        files = load(path)["binary"]["files"]
        self.assertEqual(files[0]["pinDigest"]["sha256"], pin_of(self.so)[1])
        self.assertNotIn("pinDigest", files[1], "a text file's pin digest is its file/1 one")

    def test_an_lv2_record_one_of_whose_files_is_not_found_is_left_whole(self):
        path = self.lv2(with_ttl=False)
        with open(path, "rb") as f:
            before = f.read()
        self.run_index_apply()
        with open(path, "rb") as f:
            self.assertEqual(f.read(), before, "a record holds pinDigest for all its ELF files or none")

    def test_the_text_form_is_kept_two_space_and_one_space(self):
        path = self.lv2(with_ttl=True)          # the LV2 source record is in the 2-space form
        self.run_index_apply()
        with open(path, encoding="utf-8") as f:
            text = f.read()
        self.assertTrue(text.startswith('{\n  "schema"'))
        self.assertEqual(text, json.dumps(json.loads(text), indent=2, ensure_ascii=False) + "\n")

    def test_a_second_apply_changes_nothing(self):
        path = self.clap()
        self.run_index_apply()
        with open(path, "rb") as f:
            once = f.read()
        r = tool("apply", "--index", self.index, os.path.join(self.tmp, "records"))
        self.assertEqual(r.returncode, 0, r.stderr)
        with open(path, "rb") as f:
            self.assertEqual(f.read(), once)

    def test_apply_counts_per_set(self):
        self.clap()
        self.clap("N@unversioned-n.default.qualification.json", digest="0" * 64)
        r = self.run_index_apply()
        self.assertIn("x86-64/set-48000-128: 1 gained elf-load/1, 1 kept file/1 only", r.stdout)

    def test_verify_passes_on_pin_digests_alone_and_refuses_a_moved_figure(self):
        path = self.clap()
        base = os.path.join(self.tmp, "base")
        shutil.copytree(os.path.join(self.tmp, "records"), base)
        self.run_index_apply()
        r = tool("verify", "--base-dir", base, os.path.join(self.tmp, "records"))
        self.assertEqual(r.returncode, 0, r.stdout + r.stderr)
        rec = load(path)
        rec["verdicts"][0]["rating"] = "suitable" if rec["verdicts"][0]["rating"] != "suitable" else "unsuitable"
        with open(path, "w", encoding="utf-8") as f:
            f.write(json.dumps(rec, indent=1, ensure_ascii=False) + "\n")
        r = tool("verify", "--base-dir", base, os.path.join(self.tmp, "records"))
        self.assertEqual(r.returncode, 1)
        self.assertIn("record-moved", r.stdout + r.stderr)

    def test_verify_refuses_a_pin_digest_that_is_not_pin_h_digest_of_the_indexed_file(self):
        path = self.clap()
        self.run_index_apply()
        rec = load(path)
        rec["binary"]["files"][0]["pinDigest"]["sha256"] = whole(self.so)
        with open(path, "w", encoding="utf-8") as f:
            f.write(json.dumps(rec, indent=1, ensure_ascii=False) + "\n")
        r = tool("verify", "--index", self.index, os.path.join(self.tmp, "records"))
        self.assertEqual(r.returncode, 1)
        self.assertIn("pindigest-not-the-index", r.stdout + r.stderr)


if __name__ == "__main__":
    unittest.main()
