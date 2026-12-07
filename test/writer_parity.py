#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""writer_parity.py: the C writer and the Python writer, fed the same records, make the same layers (the qualification
recut, wave W1: "the C writer and the Python writer, fed the Pi 5 and x86-64 record sets, produce byte-identical layers").

  writer_parity.py --lib LIB --contract-dir DIR --out DIR [--cmd CMD] [--limit N] SET...

Each SET is a directory of records, records/<host class>/<set>/: every <name>.<offer>.qualification.json in it is put,
in name order, by tools/qualification_db.py's put into one layer and by the C writer into another (pqdb_put through LIB
in this process, or the command CMD's put verb per record when --cmd is given); then a quarter of the keys are deleted
and one record with no figures is put per ten records, on both sides. Every record must be accepted by both or refused
by both under the same name; then the two layers must hold the same rows (sqldiff prints nothing) and be the same bytes.
Then the refusal arm: each record of a short list of broken records must be refused by both, under the same name.

Prints one line per set and a total; exits 0 when every set is equal, 1 when one is not (naming it and the first
difference), 2 on a usage error.

Pre: LIB built from this tree; the contract directory holds the domains the word columns name; sqldiff on PATH.
Post: nothing outside --out is written."""
import argparse
import copy
import ctypes
import functools
import json
import os
import subprocess
import sys

sys.dont_write_bytecode = True
HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, os.path.join(os.path.dirname(HERE), "tools"))
import qualification_db as q  # noqa: E402

LAYER = "qualification.sqlite"


class Err(ctypes.Structure):
    _fields_ = [("code", ctypes.c_char_p), ("message", ctypes.c_char * 256)]


class Place(ctypes.Structure):
    _fields_ = [("layer", ctypes.c_char_p), ("contract_dir", ctypes.c_char_p)]


class CWriter:
    """The C writer: pqdb_put, pqdb_delete and pqdb_put_no_figures through the library, or the command's verbs."""

    def __init__(self, lib, cmd, contract_dir):
        self.cmd, self.cdir = cmd, contract_dir
        self.lib = ctypes.CDLL(lib)
        self.lib.pqdb_put.argtypes = [ctypes.c_int, ctypes.POINTER(Place), ctypes.c_char_p, ctypes.c_char_p,
                                      ctypes.c_char_p, ctypes.c_size_t, ctypes.POINTER(Err)]
        self.lib.pqdb_delete.argtypes = [ctypes.c_int, ctypes.POINTER(Place)] + [ctypes.c_char_p] * 5 + [ctypes.POINTER(Err)]
        self.lib.pqdb_put_no_figures.argtypes = ([ctypes.c_int, ctypes.POINTER(Place)] + [ctypes.c_char_p] * 5 +
                                                 [ctypes.c_int, ctypes.POINTER(ctypes.c_char_p),
                                                  ctypes.POINTER(ctypes.c_char_p), ctypes.POINTER(Err)])

    def _place(self, root):
        return Place(os.path.join(root, LAYER).encode(), self.cdir.encode())

    def _run(self, args, stdin=None):
        p = subprocess.run([self.cmd] + args + ["--root", self.root, "--contract-dir", self.cdir], input=stdin,
                           capture_output=True)
        if p.returncode == 0:
            return None
        line = p.stderr.decode(errors="replace").strip()
        prefix = "plugin-qualification-db: refused: "
        if p.returncode != 1 or not line.startswith(prefix):
            raise SystemExit(f"writer_parity: the command answered {p.returncode}: {line}")
        return line[len(prefix):].split(":", 1)[0]

    def put(self, root, text, offer, cls):
        if self.cmd:
            self.root = root
            return self._run(["put", "--scope", "user", "--offer", offer, "--host-class", cls], text)
        e = Err()
        rc = self.lib.pqdb_put(0, ctypes.byref(self._place(root)), offer.encode(), cls.encode(), text, len(text),
                               ctypes.byref(e))
        return None if rc == 0 else e.code.decode()

    def delete(self, root, sha, fmt, uri, offer, cls):
        if self.cmd:
            self.root = root
            return self._run(["delete", "--scope", "user", "--sha256", sha, "--format", fmt, "--uri", uri, "--offer",
                              offer, "--host-class", cls])
        e = Err()
        rc = self.lib.pqdb_delete(0, ctypes.byref(self._place(root)), sha.encode(), fmt.encode(), uri.encode(),
                                  offer.encode(), cls.encode(), ctypes.byref(e))
        return None if rc == 0 else e.code.decode()

    def no_figures(self, root, fmt, uri, host, reason, at, files):
        if self.cmd:
            self.root = root
            args = ["no-figures", "--scope", "user", "--format", fmt, "--uri", uri, "--host", host, "--reason", reason,
                    "--at", at]
            for p, s in files:
                args += ["--file", f"{p}={s}"]
            return self._run(args)
        e = Err()
        n = len(files)
        paths = (ctypes.c_char_p * n)(*[p.encode() for p, _ in files])
        shas = (ctypes.c_char_p * n)(*[s.encode() for _, s in files])
        rc = self.lib.pqdb_put_no_figures(0, ctypes.byref(self._place(root)), fmt.encode(), uri.encode(), host.encode(),
                                          reason.encode(), at.encode(), n, paths, shas, ctypes.byref(e))
        return None if rc == 0 else e.code.decode()


def py_outcome(fn):
    try:
        fn()
        return None
    except q.Refusal as e:
        return e.name if e.name.startswith("contract.") else "qualification-db." + e.name


def same(a, b):
    """Both accepted (None), or both refused under the same name."""
    return a == b


def broken(rec):
    """The refusal arm: broken copies of one good record, each one fault, with the name both writers must refuse it by."""
    out = []

    def mk(name, fn):
        r = copy.deepcopy(rec)
        fn(r)
        out.append((name, r))
    mk("field-unmapped", lambda r: r.__setitem__("noSuchField", 1))
    mk("field-absent", lambda r: r.pop("measuredAt"))
    mk("field-type", lambda r: r.__setitem__("measuredAt", 7))
    mk("field-type", lambda r: r["probe"].__setitem__("complete", "yes"))
    mk("empty-object", lambda r: r.__setitem__("tool", {}))
    mk("word-unknown", lambda r: r["verdicts"][0].__setitem__("rating", "no-such-rating") if r["verdicts"] else
       r["plugin"].__setitem__("format", "no-such-format"))
    mk("path-absolute", lambda r: (r["binary"].__setitem__("path", "/" + r["binary"]["path"]),
                                   [f.__setitem__("path", "/" + f["path"]) for f in r["binary"]["files"]]))
    mk("key-not-the-binary", lambda r: ([f.pop("pinDigest", None) for f in r["binary"]["files"]],
                                        r["binary"].__setitem__("sha256", "0" * 64)))
    mk("file-scheme-unknown", lambda r: ([f.pop("pinDigest", None) for f in r["binary"]["files"]],
                                         r["binary"]["files"][0].__setitem__("scheme", "md5/1")))
    mk("files-duplicate", lambda r: r["binary"].__setitem__("files", r["binary"]["files"] + r["binary"]["files"][-1:]))
    mk("field-unmapped", lambda r: r.__setitem__("schema", "plugin-qualify.qualification-record/0"))
    mk("file-name", lambda r: r["probe"].__setitem__("file", "a/" + r["probe"]["file"]))
    return out


def run_set(cw, setdir, out, limit, cdir):
    cls = os.path.basename(os.path.dirname(os.path.abspath(setdir)))
    tag = f"{cls}-{os.path.basename(os.path.abspath(setdir))}"
    proot, croot = os.path.join(out, tag, "py"), os.path.join(out, tag, "c")
    names = sorted(n for n in os.listdir(setdir) if n.endswith(".qualification.json"))
    if limit:
        names = names[:limit]
    put = rej = 0
    keys = []
    for n in names:
        stem = n[: -len(".qualification.json")]
        offer = stem.rpartition(".")[2]
        with open(os.path.join(setdir, n), "rb") as f:
            text = f.read()
        rec = json.loads(text)
        po = py_outcome(lambda: q.put(rec, scope="user", offer=offer, host_class=cls, contract_dir=cdir, root=proot))
        co = cw.put(croot, text, offer, cls)
        if not same(po, co):
            return tag, f"{n}: the Python writer says {po or 'put'}, the C writer {co or 'put'}"
        if po:
            rej += 1
            continue
        put += 1
        pinned = q.as_pinned(rec)
        keys.append((pinned["binary"]["sha256"], rec["plugin"]["format"], rec["plugin"]["id"], offer, cls,
                     [(f["path"], f["sha256"]) for f in pinned["binary"]["files"]]))
    dele = nf = 0
    for i, (sha, fmt, uri, offer, c, files) in enumerate(keys):
        if i % 4 == 1:
            po = py_outcome(lambda: q.delete(scope="user", sha256=sha, format=fmt, uri=uri, offer=offer, host_class=c,
                                             root=proot, contract_dir=cdir))
            co = cw.delete(croot, sha, fmt, uri, offer, c)
            if not same(po, co):
                return tag, f"delete {fmt} {uri}: the Python writer says {po or 'deleted'}, the C writer {co or 'deleted'}"
            dele += 1
        if i % 10 == 3:
            args = dict(format=fmt, uri=uri, host="omx-clap-host", reason="probe.crashed",
                        at="2026-12-07T00:00:00Z")
            po = py_outcome(lambda: q.put_no_figures(scope="user", files=files, contract_dir=cdir, root=proot, **args))
            co = cw.no_figures(croot, fmt, uri, args["host"], args["reason"], args["at"], files)
            if not same(po, co):
                return tag, f"no-figures {fmt} {uri}: the Python writer says {po or 'put'}, the C writer {co or 'put'}"
            nf += 1
    pl, cl = os.path.join(proot, LAYER), os.path.join(croot, LAYER)
    if put == 0:
        return tag, "no record of the set was put: nothing compared"
    d = subprocess.run(["sqldiff", pl, cl], capture_output=True, text=True)
    if d.returncode != 0 or d.stdout:
        return tag, "sqldiff: " + (d.stdout or d.stderr).splitlines()[0]
    with open(pl, "rb") as a, open(cl, "rb") as b:
        if a.read() != b.read():
            return tag, "the rows are the same (sqldiff empty) but the files are not the same bytes"
    print(f"ok     {tag}: {put} put, {rej} refused by both, {dele} deleted, {nf} with no figures: sqldiff empty, same bytes")
    return None, (put, rej, dele, nf)


def run_refusals(cw, setdir, out, cdir):
    cls = os.path.basename(os.path.dirname(os.path.abspath(setdir)))
    root = os.path.join(out, "refusals")
    for n in sorted(os.listdir(setdir)):
        if not n.endswith(".qualification.json"):
            continue
        offer = n[: -len(".qualification.json")].rpartition(".")[2]
        with open(os.path.join(setdir, n), "rb") as f:
            rec = json.load(f)
        if py_outcome(lambda: q.parse_record(q.Checker(q.Domains(cdir)), "record", rec)) is None:
            break
    else:
        return "no good record to break"
    for want, r in broken(rec):
        text = json.dumps(r).encode()
        po = py_outcome(lambda: q.put(r, scope="user", offer=offer, host_class=cls, contract_dir=cdir, root=root))
        co = cw.put(root, text, offer, cls)
        if po != "qualification-db." + want or not same(po, co):
            return f"a record broken for {want}: the Python writer says {po or 'put'}, the C writer {co or 'put'}"
    if os.path.exists(os.path.join(root, LAYER)):
        return "a refused record left a layer behind"
    print(f"ok     refusals: {len(broken(rec))} broken records refused by both, under the same names")
    return None


def main(argv):
    ap = argparse.ArgumentParser(prog="writer_parity.py")
    ap.add_argument("--lib", required=True)
    ap.add_argument("--cmd")
    ap.add_argument("--contract-dir", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--limit", type=int, default=0)
    ap.add_argument("sets", nargs="+")
    a = ap.parse_args(argv)
    # the domains are read once: they do not change during the run, and the Python reads them per put
    q.Domains = functools.lru_cache(maxsize=None)(q.Domains)
    cw = CWriter(a.lib, a.cmd, a.contract_dir)
    total = [0, 0, 0, 0]
    for s in a.sets:
        tag, res = run_set(cw, s, a.out, a.limit, a.contract_dir)
        if tag:
            print(f"not ok {tag}: {res}")
            return 1
        total = [x + y for x, y in zip(total, res)]
    why = run_refusals(cw, a.sets[0], a.out, a.contract_dir)
    if why:
        print(f"not ok refusals: {why}")
        return 1
    print(f"ok     writer parity: {len(a.sets)} sets, {total[0]} records put, {total[1]} refused by both, "
          f"{total[2]} deleted, {total[3]} with no figures, via {'the command' if a.cmd else 'the library'}")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
