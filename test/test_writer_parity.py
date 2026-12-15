#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""The C writer and the Python writer give the same layer (this repository's qualification store spec, section 6.1).

    test_writer_parity.py <plugin-qualification-db> <contract-dir> [<class>/<set> ...]

Both writers are fed the same record sets, record by record into a user layer each: the command's put, delete and
no-figures, and tools/qualification_db.py's put, delete and put_no_figures. After the puts, and again after deletes and
records with no figures, the two layers must hold the same rows: sqldiff prints nothing (when it is installed) and the
dumps (every statement of iterdump, in order, and user_version) are equal. A refusal fed to both is refused by both by
the same name, and leaves both layers as they were. With no set named, one set of each class is fed whole: the Pi 5
(rpi5) set and the x86-64 (fedora44) set below. Exit 0 when every set gives the same layer, 1 naming the first
difference.
"""
import json
import os
import shutil
import sqlite3
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
REPO = os.path.dirname(HERE)
sys.path.insert(0, os.path.join(REPO, "tools"))
sys.dont_write_bytecode = True
import qualification_db as q  # noqa: E402

SETS = ("rpi5/zynthian-vangelis-grid-48000-256", "x86-64/fedora44-48000-256")
SUFFIX = ".qualification.json"
AT = "2026-01-01T00:00:00Z"


def dump(path):
    with sqlite3.connect(path) as db:
        return [f"PRAGMA user_version = {db.execute('PRAGMA user_version').fetchone()[0]}"] + list(db.iterdump())


def same(a, b, what):
    """None when the layers hold the same rows, else the first difference"""
    if shutil.which("sqldiff"):
        r = subprocess.run(["sqldiff", a, b], capture_output=True, text=True)
        if r.returncode != 0 or r.stdout:
            return f"{what}: sqldiff: {(r.stdout or r.stderr).splitlines()[:3]}"
    da, db = dump(a), dump(b)
    for i, (x, y) in enumerate(zip(da, db)):
        if x != y:
            return f"{what}: statement {i} differs:\n  python: {x[:300]}\n  c:      {y[:300]}"
    if len(da) != len(db):
        return f"{what}: python {len(da)} statements, c {len(db)}"
    return None


def c_run(cmd, args, stdin=None):
    r = subprocess.run([cmd] + args, input=stdin, capture_output=True)
    return r.returncode, r.stderr.decode(errors="replace")


def py_refusal(fn):
    try:
        fn()
    except q.Refusal as e:
        return e.name
    return None


def c_refusal(rc, err):
    if rc == 0:
        return None
    pre = "plugin-qualification-db: refused: "
    line = err.strip().splitlines()[-1] if err.strip() else ""
    if not line.startswith(pre):
        return f"(exit {rc}: {line})"
    # the command names a refusal by the library's code, qualification-db.<name>; the module by <name>
    name = line[len(pre):].split(":", 1)[0]
    return name[len("qualification-db."):] if name.startswith("qualification-db.") else name


def feed(cmd, cdir, cls, setdir, work):
    files = sorted((f for f in os.listdir(setdir) if f.endswith(SUFFIX)), key=os.fsencode)
    pyroot, croot = os.path.join(work, "py"), os.path.join(work, "c")
    os.makedirs(pyroot)
    os.makedirs(croot)
    pylayer, clayer = os.path.join(pyroot, q.LAYER_FILE), os.path.join(croot, q.LAYER_FILE)
    keys = []
    for f in files:
        offer = f[: -len(SUFFIX)].rpartition(".")[2]
        with open(os.path.join(setdir, f), "rb") as fh:
            data = fh.read()
        rec = json.loads(data)
        pr = py_refusal(lambda: q.put(rec, scope="user", offer=offer, host_class=cls, contract_dir=cdir, root=pyroot))
        cr = c_refusal(*c_run(cmd, ["put", "--scope", "user", "--offer", offer, "--host-class", cls, "--root", croot,
                                    "--contract-dir", cdir], data))
        if pr != cr:
            return f"{cls}/{f}: python refused {pr}, c {cr}"
        if pr is None:
            b = q.as_pinned(rec)["binary"]
            keys.append((b["sha256"], rec["plugin"]["format"], rec["plugin"]["id"], offer))
    if not keys:
        return f"{setdir}: no record was put"
    feed.puts, feed.refused = len(keys), len(files) - len(keys)
    d = same(pylayer, clayer, f"{cls}: {len(keys)} puts")
    if d:
        return d
    # a record put twice is one record
    f = files[0]
    with open(os.path.join(setdir, f), "rb") as fh:
        data = fh.read()
    offer = f[: -len(SUFFIX)].rpartition(".")[2]
    q.put(json.loads(data), scope="user", offer=offer, host_class=cls, contract_dir=cdir, root=pyroot)
    rc, err = c_run(cmd, ["put", "--scope", "user", "--offer", offer, "--host-class", cls, "--root", croot, "--contract-dir", cdir], data)
    if rc != 0:
        return f"{cls}/{f}: the second put was refused: {err}"
    d = same(pylayer, clayer, f"{cls}: a record put again")
    if d:
        return d
    # deletes, a key the layer does not hold among them, and records with no figures
    for sha, fmt, uri, offer in keys[::7] + [("0" * 64, "lv2", "urn:absent", "default")]:
        q.delete(scope="user", sha256=sha, format=fmt, uri=uri, offer=offer, host_class=cls, root=pyroot, contract_dir=cdir)
        rc, err = c_run(cmd, ["delete", "--scope", "user", "--sha256", sha, "--format", fmt, "--uri", uri, "--offer", offer,
                              "--host-class", cls, "--root", croot, "--contract-dir", cdir])
        if rc != 0:
            return f"{cls}: delete {uri}: {err}"
    for i, (sha, fmt, uri, offer) in enumerate(keys[1:4]):
        reason = ("probe.crashed", "probe.timeout", "probe.memory-limit")[i]
        files_ = [("lib/a.so", sha), ("lib/b.so", "f" * 64)]
        q.put_no_figures(scope="user", format=fmt, uri=uri, host="omx-clap-host", reason=reason, files=files_, at=AT,
                         contract_dir=cdir, root=pyroot)
        rc, err = c_run(cmd, ["no-figures", "--scope", "user", "--format", fmt, "--uri", uri, "--host", "omx-clap-host",
                              "--reason", reason, "--at", AT, "--root", croot, "--contract-dir", cdir]
                        + [a for p, s in files_ for a in ("--file", f"{p}={s}")])
        if rc != 0:
            return f"{cls}: no-figures {uri}: {err}"
    d = same(pylayer, clayer, f"{cls}: after deletes and records with no figures")
    if d:
        return d
    # a refusal is refused by both by one name and writes nothing
    rec = json.loads(data)
    rec["verdicts"][0]["rating"] = "excellent"
    pr = py_refusal(lambda: q.put(rec, scope="user", offer=offer, host_class=cls, contract_dir=cdir, root=pyroot))
    cr = c_refusal(*c_run(cmd, ["put", "--scope", "user", "--offer", offer, "--host-class", cls, "--root", croot,
                                "--contract-dir", cdir], json.dumps(rec).encode()))
    if pr != "word-unknown" or cr != "word-unknown":
        return f"{cls}: a word outside its domain: python refused {pr}, c {cr}"
    return same(pylayer, clayer, f"{cls}: after a refusal")


def main(argv):
    if len(argv) < 2:
        print(__doc__, file=sys.stderr)
        return 2
    cmd, cdir, sets = os.path.abspath(argv[0]), argv[1], argv[2:] or list(SETS)
    bad = 0
    for s in sets:
        cls = s.split("/")[0]
        work = tempfile.mkdtemp(prefix="pqdb-parity-")
        try:
            d = feed(cmd, cdir, cls, os.path.join(REPO, "records", s), work)
        finally:
            shutil.rmtree(work, ignore_errors=True)
        if d:
            print(f"not ok parity {s}: {d}")
            bad = 1
        else:
            print(f"ok     parity {s}: {feed.puts} records put ({feed.refused} refused by both), the C and the Python "
                  "writer give the same layer")
    return bad


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
