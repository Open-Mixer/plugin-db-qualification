#!/usr/bin/python3
# SPDX-License-Identifier: GPL-3.0-or-later
# Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com>
"""gen-record-map.py [OUT]: the description of a record (tools/qualification_db.py's RECORD, this repository's
qualification store spec, section 3.5) rendered as the C table the C writer walks, src/pqdb_record_map.h.

RECORD is the one place a field is mapped: the C writer does not hold a second mapping, it holds this rendering of the
first. `make check` renders it again and compares it with the committed header (test/test_record_map.sh), so a field
changed on one side only is red before any layer is written. With no OUT the header goes to standard output.

Pre: tools/qualification_db.py importable beside this file. Post: OUT holds the header, byte for byte the same for the
same RECORD (no time, no path)."""
import os
import sys

sys.dont_write_bytecode = True
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import qualification_db as q  # noqa: E402

KINDS = {"text": "PQ_K_TEXT", "int": "PQ_K_INT", "real": "PQ_K_REAL", "bool": "PQ_K_BOOL"}


def c_str(s):
    """A C string literal of s.

    PRE: s a str, or None.
    POST: "NULL" for None, else s between double quotes with its backslashes and quotes escaped."""
    assert s is None or isinstance(s, str), s
    lit = "NULL" if s is None else '"' + s.replace("\\", "\\\\").replace('"', '\\"') + '"'
    assert lit == "NULL" or (lit.startswith('"') and lit.endswith('"')), lit
    return lit


class Table:
    """The nodes, in the order the C table holds them: an object's fields (a map's named values) are contiguous, so a
    node names them by its first index and their count."""

    def __init__(self):
        """An empty table.

        PRE: none.
        POST: no row."""
        self.rows = []
        assert self.rows == []

    def add(self, node, key):
        """A node (and its subtree) appended.

        PRE: node a node of qualification_db's RECORD; key its name, or None.
        POST: the node's index; its row filled, the rows of its subtree after it."""
        assert node is not None and (key is None or isinstance(key, str)), key
        i = len(self.rows)
        self.rows.append(None)
        self.fill(i, node, key)
        assert self.rows[i] is not None and self.rows[i]["key"] == key
        return i

    def reserve(self, n):
        """n rows reserved, to be filled in place.

        PRE: n >= 0.
        POST: the index of the first of them; the table n rows longer."""
        assert isinstance(n, int) and n >= 0, n
        i = len(self.rows)
        self.rows.extend([None] * n)
        assert len(self.rows) == i + n
        return i

    def fill(self, i, node, key):
        """Row i filled from a node, its subtree's rows appended.

        PRE: i a reserved row (None) of the table; key the node's name, or None.
        POST: row i holds the node's type and fields; or SystemExit for a node the C writer does not walk."""
        assert 0 <= i < len(self.rows) and self.rows[i] is None, i
        r = {"key": key, "type": None, "table": None, "col": None, "kind": "PQ_K_TEXT", "req": 0, "nullable": 0,
             "schemes": None, "first": 0, "count": 0, "item": -1, "by": (), "always": 0, "ord": 0, "single": 0,
             "flag": (None, None), "const": (None, None, 0, 0), "param": 0, "cols": (None, None)}
        self.rows[i] = r
        r["req"] = int(bool(getattr(node, "req", False)))
        if isinstance(node, q.Leaf):
            r.update(type="PQ_N_LEAF", table=node.table, col=node.col, kind=KINDS[node.kind], nullable=int(node.nullable),
                     schemes=" ".join(node.schemes) if node.schemes else None)
        elif isinstance(node, q.Present):
            r.update(type="PQ_N_PRESENT", table=node.table, col=node.col)
        elif isinstance(node, q.Sentence):
            r.update(type="PQ_N_SENTENCE")
        elif isinstance(node, q.Obj):
            r["type"] = "PQ_N_OBJ"
            first = self.reserve(len(node.fields))
            r.update(first=first, count=len(node.fields))
            for k, (name, child) in enumerate(node.fields.items()):
                self.fill(first + k, child, name)
        elif isinstance(node, q.Arr):
            r.update(type="PQ_N_ARR", table=node.table, by=node.by, always=int(node.always), ord=int(node.ord),
                     single=int(node.single), flag=node.flag or (None, None), const=self.const(node.const))
            r["item"] = self.add(node.item, None)
        elif isinstance(node, q.Map):
            r.update(type="PQ_N_MAP", table=node.table, by=node.by, always=int(node.always),
                     flag=node.flag or (None, None), const=self.const(node.const), param=int(node.kind == "param"),
                     cols=node.cols)
            first = self.reserve(len(node.named))
            r.update(first=first, count=len(node.named))
            for k, (name, child) in enumerate(node.named.items()):
                self.fill(first + k, child, name)
        else:
            raise SystemExit(f"gen-record-map: {type(node).__name__} is no node the C writer walks")
        assert self.rows[i]["type"] is not None, i

    @staticmethod
    def const(c):
        """A node's constant column, as the C table holds it.

        PRE: c None or a dict of at most one column, its value text or an integer (else SystemExit).
        POST: (column, value, is_int, int value); (None, None, 0, 0) for no constant."""
        if c is not None and not isinstance(c, dict):
            raise SystemExit("gen-record-map: a constant is a dict of one column")
        if not c:
            return (None, None, 0, 0)
        if len(c) != 1:
            raise SystemExit("gen-record-map: a node with more than one constant column")
        (col, v), = c.items()
        if isinstance(v, bool) or not isinstance(v, (int, str)):
            raise SystemExit(f"gen-record-map: the constant {col} is neither text nor an integer")
        out = (col, v, 1, v) if isinstance(v, int) else (col, v, 0, 0)
        assert out[2] in (0, 1) and out[0] == col
        return out


def render(t):
    """The header's text.

    PRE: t a Table whose every row is filled.
    POST: the C header of PQ_RECORD, one row per node in the table's order, newline-terminated."""
    assert isinstance(t, Table) and t.rows and all(r is not None for r in t.rows)
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later */",
           "/* Copyright (C) 2026 Pau Aliagas <linuxnow@gmail.com> */",
           "/* GENERATED by tools/gen-record-map.py from tools/qualification_db.py's RECORD: do not edit. The description",
           " * of a record (spec section 3.5) the C writer walks; test/test_record_map.sh holds it equal to RECORD. */",
           "#ifndef PQDB_RECORD_MAP_H", "#define PQDB_RECORD_MAP_H", "",
           "enum { PQ_N_OBJ, PQ_N_ARR, PQ_N_MAP, PQ_N_LEAF, PQ_N_PRESENT, PQ_N_SENTENCE };",
           "enum { PQ_K_TEXT, PQ_K_INT, PQ_K_REAL, PQ_K_BOOL };",
           "#define PQ_BY_MAX 3",
           "typedef struct { const char *child, *source; } pq_link;",
           "typedef struct {",
           "    int type; const char *key;            /* the field's name in its object (a named value's in its map) */",
           "    const char *table, *col; int kind;   /* a leaf's column; an array's or a map's table */",
           "    int req, nullable; const char *schemes;",
           "    int first, count;                     /* an object's fields, a map's named values: [first, first + count) */",
           "    int item;                             /* an array's item node */",
           "    pq_link by[PQ_BY_MAX]; int nby;       /* a row's links to the row it belongs to */",
           "    int always, ord, single;",
           "    const char *flag_table, *flag_col;    /* where the presence of the list is stored, as 1 */",
           "    const char *const_col, *const_text; int const_is_int; long const_int;",
           "    int param; const char *col_a, *col_b; /* a map: (name, number | word) rows, or (col_a, col_b) text rows */",
           "} pq_node;", "",
           "static const pq_node PQ_RECORD[] = {"]
    for i, r in enumerate(t.rows):
        by = list(r["by"])
        if len(by) > 3:
            raise SystemExit("gen-record-map: more than three links")
        links = ", ".join(f"{{ {c_str(a)}, {c_str(b)} }}" for a, b in by + [(None, None)] * (3 - len(by)))
        cc, ct, ci, cv = r["const"]
        out.append(f"    /* {i} */ {{ {r['type']}, {c_str(r['key'])}, {c_str(r['table'])}, {c_str(r['col'])}, {r['kind']}, "
                   f"{r['req']}, {r['nullable']}, {c_str(r['schemes'])}, {r['first']}, {r['count']}, {r['item']}, "
                   f"{{ {links} }}, {len(by)}, {r['always']}, {r['ord']}, {r['single']}, {c_str(r['flag'][0])}, "
                   f"{c_str(r['flag'][1])}, {c_str(cc)}, {c_str(None if ci else ct)}, {ci}, {cv}L, {r['param']}, "
                   f"{c_str(r['cols'][0])}, {c_str(r['cols'][1])} }},")
    out += ["};", "", "#endif", ""]
    text = "\n".join(out)
    nodes = sum(1 for line in out if line.startswith("    /* ") and line[7].isdigit())
    assert text.endswith("#endif\n") and nodes == len(t.rows), nodes
    return text


def main(argv):
    """The command.

    PRE: argv the arguments after the program's name: [] or [OUT].
    POST: 0, the header written to OUT (or standard output)."""
    if len(argv) > 1:
        raise SystemExit("usage: gen-record-map.py [OUT]")
    t = Table()
    t.add(q.RECORD, None)
    text = render(t)
    if argv:
        with open(argv[0], "w", encoding="utf-8") as f:
            f.write(text)
    else:
        sys.stdout.write(text)
    assert text.startswith("/* SPDX-License-Identifier")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
