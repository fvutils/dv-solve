"""Space analysis of one constraint problem, written as analysis-results JSON.

``analyze(text)`` takes a problem in the dv-solve text form
(docs/text_form.md) and returns a dict in the format of
docs/analysis/results_schema.md (schema:
``schemas/analysis-results-v1.schema.json``): each random variable's
reachable range (and, on request, its gaps), the independent groups and their
solution counts, and which constraints can hold or fail. ``main`` is the
``dvs-analyze`` command.

The analyses are the C ones of ``dvs_analysis.h``; this module only reads the
text form for what the image does not say directly (variable kinds,
constraint locations, which constraints sit in foreach bodies) and assembles
the result.
"""
from __future__ import annotations

import argparse
import bisect
import ctypes
import hashlib
import json
import re
import sys
from typing import Any, Dict, List, Optional

from .__version__ import _pkg_version
from .lib import _load_lib, _library_not_found_error

FORMAT = "dv-solve-analysis"
VERSION = 1

_MODES = {"hull": 0, "shave": 1, "exact": 2}
_PREC = {0: "exact", 1: "over", 2: "unknown"}
_ENGINE_CDCL = 1
_SEG_UNKNOWN = 2
_REACH_YES, _REACH_NO = 1, 2

_ANALYSIS_OK = 0
_ANALYSIS_UNSAT = -4
_COMPILE_UNSAT = -2


class AnalysisError(RuntimeError):
    """The problem could not be read or analysed at all."""


# ------------------------------------------------------------------ #
# ctypes                                                               #
# ------------------------------------------------------------------ #

class _Opts(ctypes.Structure):
    _fields_ = [("max_restarts", ctypes.c_uint32),
                ("time_limit_ms", ctypes.c_uint32),
                ("pool", ctypes.c_void_p)]


class _Bounds(ctypes.Structure):
    _fields_ = [("lo", ctypes.c_int64), ("hi", ctypes.c_int64),
                ("kb_mask", ctypes.c_uint64), ("kb_value", ctypes.c_uint64),
                ("width", ctypes.c_uint16), ("is_signed", ctypes.c_uint8),
                ("precision", ctypes.c_uint8), ("n_solves", ctypes.c_uint32)]


class _Derived(ctypes.Structure):
    _fields_ = [("lo", ctypes.c_int64), ("hi", ctypes.c_int64),
                ("implied_lo", ctypes.c_int64), ("implied_hi", ctypes.c_int64),
                ("width", ctypes.c_uint16), ("precision", ctypes.c_uint8),
                ("coupled", ctypes.c_uint8), ("n_solves", ctypes.c_uint32)]


class _Segment(ctypes.Structure):
    _fields_ = [("lo", ctypes.c_int64), ("hi", ctypes.c_int64),
                ("status", ctypes.c_uint8)]


class _Cell(ctypes.Structure):
    _fields_ = [("status", ctypes.c_uint8), ("x", ctypes.c_int64),
                ("y", ctypes.c_int64), ("n_solves", ctypes.c_uint32)]


class _Count(ctypes.Structure):
    _fields_ = [("value", ctypes.c_uint64), ("log2", ctypes.c_double),
                ("has_value", ctypes.c_uint8), ("precision", ctypes.c_uint8),
                ("n_solves", ctypes.c_uint32)]


class _Reach(ctypes.Structure):
    _fields_ = [("can_hold", ctypes.c_uint8), ("can_fail", ctypes.c_uint8),
                ("constraint_id", ctypes.c_uint32), ("n_solves", ctypes.c_uint32)]


class _Meta(ctypes.Structure):
    # The leading members of dvs_text_meta_t (dvs_writer.h); only read.
    _fields_ = [("var_names", ctypes.POINTER(ctypes.c_char_p)),
                ("n_var_names", ctypes.c_uint32)]


_WIRED = False


def _lib() -> ctypes.CDLL:
    global _WIRED
    lib = _load_lib()
    if lib is None:
        raise _library_not_found_error()
    if _WIRED:
        return lib
    c = ctypes
    P = c.POINTER
    lib.dvs_problem_parse_text.restype = c.c_void_p
    lib.dvs_problem_parse_text.argtypes = [c.c_void_p, c.c_char_p, c.c_size_t,
                                           P(c.c_size_t), P(c.c_void_p),
                                           c.c_char_p, c.c_size_t]
    lib.dvs_problem_write_text.restype = c.c_int
    lib.dvs_problem_write_text.argtypes = [c.c_void_p, c.c_size_t, c.c_void_p,
                                           c.c_char_p, c.c_size_t, P(c.c_size_t),
                                           c.c_char_p, c.c_size_t]
    lib.dvs_text_meta_free.restype = None
    lib.dvs_text_meta_free.argtypes = [c.c_void_p]
    lib.dvs_analysis_bounds.restype = c.c_int
    lib.dvs_analysis_bounds.argtypes = [c.c_void_p, c.c_uint32, c.c_int,
                                        P(_Opts), P(_Bounds)]
    lib.dvs_analysis_derived.restype = c.c_int
    lib.dvs_analysis_derived.argtypes = [c.c_void_p, c.c_uint32, c.c_uint32, c.c_int,
                                         P(_Bounds), P(_Bounds), P(_Opts), P(_Derived)]
    lib.dvs_analysis_segments.restype = c.c_int
    lib.dvs_analysis_segments.argtypes = [c.c_void_p, c.c_uint32, P(c.c_int64),
                                          c.c_uint32, c.c_uint32, P(_Opts),
                                          P(_Bounds), P(_Segment), c.c_uint32,
                                          P(c.c_uint32)]
    lib.dvs_analysis_staircase.restype = c.c_int
    lib.dvs_analysis_staircase.argtypes = [c.c_void_p, c.c_uint32, c.c_uint32,
                                           P(_Bounds), P(_Segment), c.c_uint32,
                                           P(_Opts), P(_Bounds)]
    lib.dvs_analysis_cell.restype = c.c_int
    lib.dvs_analysis_cell.argtypes = [c.c_void_p, c.c_uint32, c.c_int64, c.c_int64,
                                      c.c_uint32, c.c_int64, c.c_int64, P(_Opts),
                                      P(_Cell)]
    lib.dvs_analysis_intervals.restype = c.c_int
    lib.dvs_analysis_intervals.argtypes = [P(_Segment), c.c_uint32, c.c_int,
                                           P(_Segment), P(c.c_uint32)]
    lib.dvs_analysis_groups.restype = c.c_int
    lib.dvs_analysis_groups.argtypes = [c.c_void_p, P(c.c_uint32), c.c_uint32,
                                        P(c.c_uint32)]
    lib.dvs_analysis_count.restype = c.c_int
    lib.dvs_analysis_count.argtypes = [c.c_void_p, P(c.c_uint32), c.c_uint32,
                                       c.c_uint32, c.c_uint32, P(_Opts), P(_Count)]
    lib.dvs_analysis_count_product.restype = None
    lib.dvs_analysis_count_product.argtypes = [P(_Count), c.c_uint32, P(_Count)]
    lib.dvs_analysis_constraint.restype = c.c_int
    lib.dvs_analysis_constraint.argtypes = [c.c_void_p, c.c_int, c.c_uint32,
                                            P(_Opts), P(_Reach)]
    lib.dvs_analysis_enumerate.restype = c.c_int
    lib.dvs_analysis_enumerate.argtypes = [c.c_void_p, P(c.c_uint32), c.c_uint32,
                                           c.c_uint32, P(_Opts), P(c.c_int64),
                                           P(c.c_uint32)]
    lib.dvs_analysis_sample.restype = c.c_int
    lib.dvs_analysis_sample.argtypes = [c.c_void_p, c.c_uint32, c.c_uint64, P(_Opts),
                                        P(c.c_uint32), c.c_uint32, P(c.c_int64),
                                        P(c.c_uint32)]
    _WIRED = True
    return lib


# ------------------------------------------------------------------ #
# Reading the text form                                                #
# ------------------------------------------------------------------ #

class _Name(str):
    """A name token (plain or between bars), as opposed to a string."""


class _Str(str):
    """A string token ("...")."""


def _unescape(s: str) -> str:
    out, i = [], 0
    while i < len(s):
        ch = s[i]
        if ch == "\\" and i + 1 < len(s):
            nx = s[i + 1]
            if nx == "x" and i + 3 < len(s):
                out.append(chr(int(s[i + 2:i + 4], 16)))
                i += 4
                continue
            out.append({"n": "\n", "t": "\t", "r": "\r"}.get(nx, nx))
            i += 2
            continue
        out.append(ch)
        i += 1
    return "".join(out)


def _read_quoted(text: str, i: int, q: str):
    j = i + 1
    while j < len(text) and text[j] != q:
        j += 2 if text[j] == "\\" else 1
    return _unescape(text[i + 1:j]), j + 1


def _sexpr(text: str) -> list:
    """The text as nested lists of tokens; ``;`` starts a comment."""
    stack: List[list] = [[]]
    i, n = 0, len(text)
    head = False
    while i < n:
        ch = text[i]
        if ch.isspace():
            i += 1
            continue
        if ch == ";":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "(":
            stack.append([])
            i += 1
            head = True
            continue
        if ch == ")":
            done = stack.pop()
            stack[-1].append(done)
            i += 1
            head = False
            continue
        if ch == '"':
            tok, i = _read_quoted(text, i, '"')
            stack[-1].append(_Str(tok))
        elif ch == "|" and not head:
            tok, i = _read_quoted(text, i, "|")
            stack[-1].append(_Name(tok))
        elif ch in "[]" and not head:
            stack[-1].append(ch)
            i += 1
        else:
            j = i
            stop = " \t\r\n()" if head else " \t\r\n()[]"
            while j < n and text[j] not in stop:
                j += 1
            tok = text[i:j]
            stack[-1].append(_Name(tok) if not head else tok)
            i = j
        head = False
    if len(stack) != 1 or len(stack[0]) != 1:
        raise AnalysisError("text form: unbalanced parentheses")
    return stack[0][0]


def _top_items(text: str) -> List[tuple]:
    """``(start, end)`` spans of the top-level items of ``(dvs ...)``."""
    spans, i, n, depth, start = [], 0, len(text), 0, 0
    while i < n:
        ch = text[i]
        if ch in "\"|":
            i = _read_quoted(text, i, ch)[1]
            continue
        if ch == ";":
            while i < n and text[i] != "\n":
                i += 1
            continue
        if ch == "(":
            depth += 1
            if depth == 2:
                start = i
            i += 1
            while i < n and text[i] not in " \t\r\n()":
                i += 1  # the head, which may be | or ||
            continue
        if ch == ")":
            if depth == 2:
                spans.append((start, i + 1))
            depth -= 1
        i += 1
    return spans


def _head(text: str, start: int) -> str:
    """The head of the item that opens at ``start``."""
    j = start + 1
    while j < len(text) and text[j] not in " \t\r\n()":
        j += 1
    return text[start + 1:j]


def _cut(text: str, drop) -> str:
    """``text`` without the top-level items whose span ``drop`` selects."""
    out, last = [], 0
    for sp in _top_items(text):
        if drop(sp):
            out.append(text[last:sp[0]])
            last = sp[1]
    out.append(text[last:])
    return "".join(out)


def _drop_softs(text: str) -> str:
    """``text`` without its top-level ``(soft ...)`` items.

    A compiled context keeps soft constraints in its search, so an
    unsatisfiable soft would make the range and count analyses report UNSAT;
    the space is that of the hard constraints alone.
    """
    return _cut(text, lambda sp: _head(text, sp[0]) == "soft")


_MAX_NARROW = 64
_DECL_TYPE = re.compile(r"^(\(\s*(?:var|array)\s+(?:\|(?:\\.|[^|\\])*\||[^\s()|]+)\s+)"
                        r"[us]\d+")
_DECL_BOUNDS = re.compile(r"\(bounds\s+[^()]*\)")


def _n_cons(items) -> int:
    """Hard and soft constraints in ``items``, foreach bodies included (the
    order and nesting _read_problem walks)."""
    n = 0
    for it in items:
        if isinstance(it, list) and it:
            if it[0] in ("hard", "soft"):
                n += 1
            elif it[0] == "foreach":
                n += _n_cons(it[3:])
    return n


def _split_wide(text: str) -> Optional[Dict[str, Any]]:
    """The part of the problem the CDCL analyses can take, when a variable
    or array is wider than 64 bits (None when none is).

    Items (constraints, dists, foreach, ...) are linked by the variables and
    shared ``%N`` labels they name. Every item linked, directly or through
    others, to a wide declaration is dropped, and the variables it names are
    *tainted*; each wide declaration becomes a 1-bit placeholder (ids are
    kept). What is left reads no tainted variable, so its solutions are
    exactly those of the untainted variables -- provided the dropped part has
    a solution at all (``_wide_check``). The two parts share no variable, so
    the whole problem has a solution exactly when both do.

    Returns ``text`` (the narrowed problem), ``wide_text`` (the declarations
    and the dropped items), ``tainted`` (names), ``con_dropped`` (per
    constraint, in _read_problem order) and ``heads`` (the dropped items'
    heads, foreach bodies included).
    """
    spans = _top_items(text)
    forms = [_sexpr(text[a:b]) for a, b in spans]
    decls, wide = set(), set()
    for f in forms:
        if len(f) > 2 and f[0] in ("var", "array"):
            decls.add(str(f[1]))
            t = f[2]
            if isinstance(t, str) and t[:1] in "us" and t[1:].isdigit() \
                    and int(t[1:]) > _MAX_NARROW:
                wide.add(str(f[1]))
    if not wide:
        return None

    parent: Dict[str, str] = {}

    def find(k: str) -> str:
        while parent.setdefault(k, k) != k:
            parent[k] = parent[parent[k]]
            k = parent[k]
        return k

    keys_of = []
    for f in forms:
        keys = set()
        if f and f[0] not in ("var", "array", "flags", "file"):
            for a in _atoms(f):
                if a in decls:
                    keys.add(a)
                elif a.startswith("%"):
                    keys.add(a.rstrip("="))
        keys_of.append(keys)
        ks = sorted(keys)
        for k in ks[1:]:
            parent[find(k)] = find(ks[0])
    roots = {find(w) for w in wide}
    drop = [bool(k) and find(min(k)) in roots for k in keys_of]
    tainted = {d for d in decls if find(d) in roots}

    con_dropped: List[bool] = []
    heads = set()

    def walk_heads(items):
        for it in items:
            if isinstance(it, list) and it:
                heads.add(str(it[0]))
                if it[0] == "foreach":
                    walk_heads(it[3:])

    out, last = [], 0
    wide_out, wlast = [], 0
    for (a, b), f, d in zip(spans, forms, drop):
        con_dropped.extend([d] * _n_cons([f]))
        if d:
            walk_heads([f])
        elif not f or f[0] not in ("var", "array", "flags", "file"):
            wide_out.append(text[wlast:a])
            wlast = b
        if d:
            out.append(text[last:a])
            last = b
        elif len(f) > 2 and f[0] in ("var", "array") and str(f[1]) in wide:
            item = _DECL_BOUNDS.sub("", _DECL_TYPE.sub(r"\g<1>u1", text[a:b], 1))
            out.append(text[last:a] + item)
            last = b
    out.append(text[last:])
    wide_out.append(text[wlast:])
    return {"text": "".join(out), "wide_text": "".join(wide_out), "tainted": tainted,
            "con_dropped": con_dropped, "heads": heads}


def _wide_check(lib, split: Dict[str, Any]) -> str:
    """``sat``, ``unsat`` or ``unknown``: whether the dropped part of a
    split (soft constraints aside) has a solution, by the bit-blast engine,
    which takes wide variables. It does not model ``unique`` or ``source``
    items, so a part with them is ``unknown``."""
    if split["heads"] & {"unique", "source"}:
        return "unknown"
    from .bvsat import BVSatCtx, BVSAT_SAT, BVSAT_UNSAT
    b, p, size, meta = _parse_c(lib, split["wide_text"].encode())
    try:
        with BVSatCtx(ctypes.c_void_p(p)) as bb:
            rc = bb.check()
    except Exception:
        return "unknown"
    finally:
        lib.dvs_text_meta_free(meta)
        lib.dvs_builder_free_problem(b, p, size)
        lib.dvs_builder_destroy(b)
    return {BVSAT_SAT: "sat", BVSAT_UNSAT: "unsat"}.get(rc, "unknown")


def _unproven(out_vars, out_groups, out_cons, out_crosses) -> None:
    """Results of the narrowed problem when the dropped part was not shown
    satisfiable: the real solutions are those, or none. Exact sets become
    upper bounds (over); claims that something is reachable are dropped."""
    def over(d, key):
        if d.get(key) == "exact":
            d[key] = "over"
    for v in out_vars:
        over(v, "precision")
        over(v, "intervalsPrecision")
    for g in out_groups:
        over(g.get("count", {}), "precision")
    for c in out_cons:
        for key in ("canHold", "canFail"):
            if c.get(key) is True:
                del c[key]
                c["precision"] = "unknown"
    for x in out_crosses:
        for d in x.get("derived", []):
            over(d, "precision")
        for cell in x.get("cells", []):
            over(cell, "countPrecision")
            if cell.get("status") == "reachable":
                cell["status"] = "unknown"
                cell.pop("witness", None)


def _atoms(form) -> set:
    out = set()
    if isinstance(form, list):
        for x in form[1:]:
            out |= _atoms(x)
    elif isinstance(form, _Name):
        out.add(str(form))
    return out


_CMP = {"<", "<=", ">", ">=", "==", "!="}
_FLIP = {"<": ">", "<=": ">=", ">": "<", ">=": "<=", "==": "==", "!=": "!="}


def _lit(tok) -> Optional[int]:
    if isinstance(tok, _Name):
        try:
            return int(tok)
        except ValueError:
            return None
    return None


def _cuts(form, out: Dict[str, set]) -> None:
    """Bin starts from each `var op const` comparison in form: the first
    value on the other side of the comparison's border."""
    if not isinstance(form, list) or not form:
        return
    op = form[0]
    if op in _CMP and len(form) == 3:
        a, b = form[1], form[2]
        if _lit(a) is not None and isinstance(b, _Name) and _lit(b) is None:
            a, b, op = b, a, _FLIP[op]
        k = _lit(b)
        if isinstance(a, _Name) and _lit(a) is None and k is not None:
            cs = out.setdefault(str(a), set())
            if op in ("<", ">="):
                cs.add(k)
            elif op in ("<=", ">"):
                cs.add(k + 1)
            else:
                cs.update((k, k + 1))
    for x in form[1:]:
        _cuts(x, out)


def _read_problem(top: list) -> Dict[str, Any]:
    """Variable declarations and constraints of a parsed ``(dvs 1 ...)``."""
    if not top or top[0] != "dvs":
        raise AnalysisError("text form: expected (dvs ...)")
    vars_: Dict[str, dict] = {}
    files: List[str] = []
    cons: List[dict] = []
    cuts: Dict[str, set] = {}   # var -> starts of bins from its compares

    def walk(items, nested):
        for it in items:
            if not isinstance(it, list) or not it:
                continue
            head = it[0]
            if head == "file":
                files.extend(str(x) for x in it[1:] if isinstance(x, _Str))
            elif head == "var":
                name, typ = str(it[1]), str(it[2])
                kind = "rand"
                for a in it[3:]:
                    if a in ("aux", "randc", "state"):
                        kind = str(a)
                vars_[name] = {"name": name, "width": int(typ[1:]),
                               "signed": typ[0] == "s", "kind": kind}
            elif head in ("hard", "soft"):
                c = {"soft": head == "soft", "nested": nested, "cid": 0,
                     "refs": _atoms(it[1]) if len(it) > 1 else set()}
                if head == "hard" and len(it) > 1:
                    _cuts(it[1], cuts)
                for a in it[2:]:
                    if isinstance(a, list) and a and a[0] == "id":
                        c["cid"] = int(a[1])
                    elif isinstance(a, _Str):
                        c["source"] = str(a)
                    elif isinstance(a, _Name) and a.startswith("@"):
                        loc = a[1:]
                        f, _, ln = loc.rpartition(":")
                        c["fileIdx"] = int(f) if f else 0
                        c["line"] = int(ln)
                cons.append(c)
            elif head == "foreach":
                walk(it[3:], True)

    walk(top[2:], False)
    for c in cons:
        if "fileIdx" in c:
            fi = c.pop("fileIdx")
            if fi < len(files):
                c["file"] = files[fi]
    return {"vars": vars_, "cons": cons, "cuts": cuts}


# ------------------------------------------------------------------ #
# Results                                                              #
# ------------------------------------------------------------------ #

def _value(v: int) -> Any:
    """A value as the format writes it: a decimal string from 2^53 up."""
    return v if abs(v) < (1 << 53) else str(v)


def _as_var_value(raw: int, signed: bool) -> int:
    return raw if signed else raw & 0xFFFFFFFFFFFFFFFF


def _count_dict(c: _Count) -> dict:
    prec = _PREC.get(c.precision, "unknown")
    out: Dict[str, Any] = {}
    if prec != "unknown":
        if c.has_value:
            out["value"] = _value(int(c.value))
        else:
            out["log2"] = float(c.log2)
    out["precision"] = prec
    return out


def _weakest(precs) -> str:
    order = ["exact", "over", "unknown"]
    return max(precs, key=order.index, default="exact")


def _parse_c(lib, text: bytes):
    b = lib.dvs_builder_create(0, None)
    size = ctypes.c_size_t(0)
    meta = ctypes.c_void_p()
    why = ctypes.create_string_buffer(256)
    p = lib.dvs_problem_parse_text(b, text, len(text), ctypes.byref(size),
                                   ctypes.byref(meta), why, len(why))
    if not p:
        lib.dvs_builder_destroy(b)
        raise AnalysisError("text form: " + why.value.decode(errors="replace"))
    return b, p, size.value, meta


def problem_hash(text: str) -> str:
    """``sha256:<hex>`` of the canonical text form of ``text``."""
    lib = _lib()
    b, p, size, meta = _parse_c(lib, text.encode())
    try:
        return _canonical_hash(lib, p, size, meta)
    finally:
        lib.dvs_text_meta_free(meta)
        lib.dvs_builder_free_problem(b, p, size)
        lib.dvs_builder_destroy(b)


def _canonical_hash(lib, p, size, meta) -> str:
    n = ctypes.c_size_t(0)
    why = ctypes.create_string_buffer(256)
    if lib.dvs_problem_write_text(p, size, meta, None, 0, ctypes.byref(n), why,
                                  len(why)) != 0:
        raise AnalysisError("write text: " + why.value.decode(errors="replace"))
    buf = ctypes.create_string_buffer(n.value + 1)
    lib.dvs_problem_write_text(p, size, meta, buf, len(buf), None, None, 0)
    return "sha256:" + hashlib.sha256(buf.raw[:n.value]).hexdigest()


def analyze(text: str, mode: str = "exact", segments: int = 0,
            max_restarts: int = 1000, time_limit_ms: int = 0,
            enum_limit: int = 4096, constraints: bool = True,
            crosses: Any = None, samples: int = 256) -> Dict[str, Any]:
    """Analyse the problem in ``text`` (the dv-solve text form).

    :param mode: ``hull``, ``shave`` or ``exact``: how each range is found.
    :param segments: if > 0, split each range into this many equal segments
        and report the reachable ``intervals``.
    :param max_restarts, time_limit_ms: budget per solver call (0: none).
        Both are deterministic: ``time_limit_ms`` counts work, in ms of the
        reference machine, not the clock.
    :param enum_limit: the largest group counted by enumeration.
    :param constraints: also decide which constraints can hold and fail.
    :param crosses: ``"auto"`` for every pair of variables in one group that
        share a hard constraint, or a list of name pairs; each gets a
        ``crosses`` entry with the exact ranges of ``x+y`` and ``y-x``.
    :param samples: draws of the default sampler (seeded, so repeatable)
        counted into each cross cell as ``hits`` of ``nSamples``: how often
        the sampler lands there, not how many solutions the cell holds.
    :return: a dict in the analysis-results v1 format.
    """
    if mode not in _MODES:
        raise ValueError("mode must be one of %s" % ", ".join(_MODES))
    lib = _lib()
    info = _read_problem(_sexpr(text))
    opts = _Opts(max_restarts, time_limit_ms)
    budget: Dict[str, Any] = {"enumLimit": enum_limit}
    if max_restarts:
        budget["maxRestarts"] = max_restarts
    if time_limit_ms:
        budget["timeLimitMs"] = time_limit_ms
    if segments:
        budget["segments"] = segments

    # A variable over 64 bits: analyse the part not linked to one (see
    # _split_wide); `pn` is that part, `p` the whole problem.
    split = _split_wide(text)
    tainted = split["tainted"] if split else set()
    work = split["text"] if split else text

    b, p, size, meta = _parse_c(lib, text.encode())
    nb = npn = nsize = None
    ctx = None
    try:
        phash = _canonical_hash(lib, p, size, meta)
        m = ctypes.cast(meta, ctypes.POINTER(_Meta)).contents
        id_of = {}
        for vid in range(m.n_var_names):
            nm = m.var_names[vid]
            if nm:
                id_of[nm.decode()] = vid
        n_decl = m.n_var_names

        pn = p
        wide = None
        if split:
            nb, npn, nsize, nmeta = _parse_c(lib, work.encode())
            lib.dvs_text_meta_free(nmeta)
            pn = npn
            wide = _wide_check(lib, split)
        hb, hp, hsize, hmeta = _parse_c(lib, _drop_softs(work).encode())
        lib.dvs_text_meta_free(hmeta)
        ctx = lib.dvs_solver_new(None)
        lib.dvs_solver_set_engine(ctx, _ENGINE_CDCL)
        crc = lib.dvs_solver_compile(ctx, hp)
        lib.dvs_builder_free_problem(hb, hp, hsize)
        lib.dvs_builder_destroy(hb)
        unsat = crc == _COMPILE_UNSAT or wide == "unsat"
        usable = crc == 0 and not unsat

        # Groups (C numbering), then the ones holding a random variable.
        group_of = (ctypes.c_uint32 * max(n_decl, 1))()
        n_groups = ctypes.c_uint32(0)
        if usable and lib.dvs_analysis_groups(ctx, group_of, max(n_decl, 1),
                                              ctypes.byref(n_groups)) != _ANALYSIS_OK:
            usable = False

        rand_vars = [v for v in info["vars"].values()
                     if v["kind"] in ("rand", "randc") and v["name"] in id_of]
        rand_vars.sort(key=lambda v: id_of[v["name"]])
        gmap: Dict[int, int] = {}     # C group -> index in "groups"
        if usable:
            for v in rand_vars:
                if v["name"] in tainted:
                    continue
                g = group_of[id_of[v["name"]]]
                gmap.setdefault(g, len(gmap))

        out_vars = []
        raw: Dict[int, _Bounds] = {}   # var id -> its range, for crosses
        for v in rand_vars:
            vid = id_of[v["name"]]
            ent: Dict[str, Any] = {"name": v["name"], "id": vid,
                                   "width": v["width"], "signed": v["signed"]}
            if usable and v["name"] in tainted:
                ent["precision"] = "unknown"
                ent["reason"] = "wide"
            elif usable:
                raw[vid] = _Bounds()
                ent.update(_var_bounds(lib, ctx, vid, v["signed"], mode,
                                       segments, opts, raw[vid]))
                ent["group"] = gmap[group_of[vid]]
            else:
                ent["precision"] = "unknown"
            out_vars.append(ent)

        # Constraints: ids, and reachability for the top-level ones.
        out_cons, cons_ids = [], []
        k_hard = k_soft = 0
        con_dropped = split["con_dropped"] if split else [False] * len(info["cons"])
        for k, c in enumerate(info["cons"]):
            cid = "c%d" % c["cid"] if c["cid"] else "#%d" % k
            cons_ids.append(cid)
            ent = {"id": cid, "soft": c["soft"]}
            for key in ("file", "line", "source"):
                if key in c:
                    ent[key] = c[key]
            if c["nested"]:
                ent["precision"] = "unknown"
            elif con_dropped[k]:
                ent["precision"] = "unknown"
                ent["reason"] = "wide"
            elif wide == "unsat":
                # The other hard constraints include the dropped part, which
                # has no solution: c can neither hold nor fail with them.
                ent.update({"canHold": False, "canFail": False, "precision": "exact"})
            else:
                kk = k_soft if c["soft"] else k_hard
                if c["soft"]:
                    k_soft += 1
                else:
                    k_hard += 1
                ent.update(_reach(lib, pn, c["soft"], kk, opts) if constraints
                           else {"precision": "unknown"})
            out_cons.append(ent)

        # Groups: members, constraints, counts.
        out_groups = [{"vars": [], "constraints": []} for _ in gmap]
        for v in out_vars:
            if "group" in v:
                out_groups[v["group"]]["vars"].append(v["name"])
        for cid, c in zip(cons_ids, info["cons"]):
            for ref in sorted(c["refs"]):
                if ref in id_of and group_of[id_of[ref]] in gmap:
                    grp = out_groups[gmap[group_of[id_of[ref]]]]
                    if cid not in grp["constraints"]:
                        grp["constraints"].append(cid)
                    break
        out_crosses = []
        if crosses and usable and not unsat:
            pairs = (_linked_pairs(info, id_of, group_of,
                                   [v for v in rand_vars if v["name"] not in tainted])
                     if crosses == "auto" else [tuple(c) for c in crosses])
            for xn, yn in pairs:
                if xn not in id_of or yn not in id_of:
                    raise ValueError("crosses: unknown variable in %s,%s" % (xn, yn))
                for vn in (xn, yn):
                    if vn in tainted:
                        raise ValueError("crosses: %s is over 64 bits or linked to "
                                         "a variable that is" % vn)
                out_crosses.append(_cross(lib, ctx, info, id_of, raw, xn, yn, opts))
            _cell_counts(lib, ctx, info, id_of, group_of, n_decl, out_crosses,
                         enum_limit, opts)
            if out_crosses and samples > 0:
                budget["samples"] = samples
                _cell_hits(lib, pn, info, id_of, out_crosses, samples, opts)
        counts = (_Count * max(len(gmap), 1))()
        for cg, gi in gmap.items():
            if lib.dvs_analysis_count(ctx, group_of, max(n_decl, 1), cg,
                                      enum_limit, ctypes.byref(opts),
                                      ctypes.byref(counts[gi])) != _ANALYSIS_OK:
                counts[gi].precision = 2
            out_groups[gi]["count"] = _count_dict(counts[gi])
        if unsat:
            total = {"value": 0, "precision": "exact"}
        elif usable and any(v["name"] in tainted for v in rand_vars):
            total = {"precision": "unknown"}
        elif usable:
            prod = _Count()
            lib.dvs_analysis_count_product(counts, len(gmap), ctypes.byref(prod))
            total = _count_dict(prod)
        else:
            total = {"precision": "unknown"}
        if wide == "unknown":
            # Also when the narrow part is UNSAT: its canHold/canFail answers
            # still assume the dropped part has a solution.
            _unproven(out_vars, out_groups, out_cons, out_crosses)
            if usable and total.get("precision") == "exact":
                total["precision"] = "over"
    finally:
        if ctx:
            lib.dvs_solver_free(ctx)
        if npn:
            lib.dvs_builder_free_problem(nb, npn, nsize)
            lib.dvs_builder_destroy(nb)
        lib.dvs_text_meta_free(meta)
        lib.dvs_builder_free_problem(b, p, size)
        lib.dvs_builder_destroy(b)

    return {"format": FORMAT, "version": VERSION, "problemHash": phash,
            "tool": {"name": "dv-solve", "version": _pkg_version},
            "budget": budget, "vars": out_vars, "groups": out_groups,
            "constraints": out_cons, "count": total,
            **({"crosses": out_crosses} if out_crosses else {})}


def _linked_pairs(info, id_of, group_of, rand_vars) -> List[tuple]:
    """Pairs of random variables in one group that share a hard constraint,
    in id order."""
    names = {v["name"] for v in rand_vars}
    found = set()
    for c in info["cons"]:
        if c["soft"]:
            continue
        refs = sorted((r for r in c["refs"] if r in names), key=lambda r: id_of[r])
        for i, a in enumerate(refs):
            for b in refs[i + 1:]:
                if group_of[id_of[a]] == group_of[id_of[b]]:
                    found.add((a, b))
    return sorted(found, key=lambda ab: (id_of[ab[0]], id_of[ab[1]]))


_CROSS_EDGES = 17   # at most 16 bins per variable


def _as_raw(v: int) -> int:
    """A variable's value as the C API's int64."""
    return v - (1 << 64) if v >= (1 << 63) else v


def _cap_edges(es: List[int], keep: set, cap: int) -> List[int]:
    """Drop interior edges, those not in keep first, each time the one
    closest to its left neighbour, until at most cap are left."""
    es = sorted(set(es))
    while len(es) > cap:
        best = None
        for k in range(1, len(es) - 1):
            key = (es[k] in keep, es[k] - es[k - 1], k)
            if best is None or key < best:
                best = key
        del es[best[2]]
    return es


def _staircase(lib, ctx, x, y, by, edges, opts) -> List[tuple]:
    """(lo, hi, status, ylo, yhi) for x in each [edges[k], edges[k+1]),
    y's values as the variable's (None where not EXACT); status as
    dvs_seg_status_t."""
    n = len(edges) - 1
    segs = (_Segment * n)()
    ys = (_Bounds * n)()
    for k in range(n):
        segs[k].lo, segs[k].hi = _as_raw(edges[k]), _as_raw(edges[k + 1] - 1)
    rc = lib.dvs_analysis_staircase(ctx, x, y, ctypes.byref(by), segs, n,
                                    ctypes.byref(opts), ys)
    out = []
    for k in range(n):
        st = segs[k].status if rc == _ANALYSIS_OK else 2
        ex = st == 0 and ys[k].precision == 0
        out.append((edges[k], edges[k + 1] - 1, st,
                    _as_var_value(ys[k].lo, by.is_signed) if ex else None,
                    _as_var_value(ys[k].hi, by.is_signed) if ex else None))
    return out


def _cells(ex, ey, rows, swap) -> Dict[tuple, str]:
    """Cell statuses the staircase rows settle: a column of an UNSAT
    segment, or y outside the EXACT y range of every segment the x bin
    meets, is unreachable; the cells of a segment's y ends are reachable
    when the segment is one whole x bin. Keys are (x bin, y bin)."""
    out: Dict[tuple, str] = {}
    nx, ny = len(ex) - 1, len(ey) - 1
    for i in range(nx):
        a, b = ex[i], ex[i + 1] - 1
        meet = [r for r in rows if r[0] <= b and r[1] >= a]
        if not meet or any(r[2] == 2 or (r[2] == 0 and r[3] is None) for r in meet):
            continue
        for j in range(ny):
            c, d = ey[j], ey[j + 1] - 1
            if all(r[2] == 1 or r[4] < c or r[3] > d for r in meet):
                out[(i, j)] = "unreachable"
        for r in meet:
            if r[2] == 0 and r[0] == a and r[1] == b:
                for v in (r[3], r[4]):
                    for j in range(ny):
                        if ey[j] <= v < ey[j + 1]:
                            out[(i, j)] = "reachable"
    return {((k[1], k[0]) if swap else k): v for k, v in out.items()}


def _forbidden(status: Dict[tuple, str], nx: int, ny: int, vs) -> List[dict]:
    """The unreachable cells as maximal boxes, greedily: from each cell not
    yet covered, grow along x, then along y (boxes may overlap)."""
    bad = {k for k, v in status.items() if v == "unreachable"}
    covered: set = set()
    out = []
    for j in range(ny):
        for i in range(nx):
            if (i, j) not in bad or (i, j) in covered:
                continue
            i1 = i
            while (i1 + 1, j) in bad:
                i1 += 1
            i0 = i
            while (i0 - 1, j) in bad:
                i0 -= 1
            j0 = j1 = j
            while all((a, j1 + 1) in bad for a in range(i0, i1 + 1)):
                j1 += 1
            while all((a, j0 - 1) in bad for a in range(i0, i1 + 1)):
                j0 -= 1
            covered.update((a, b) for a in range(i0, i1 + 1) for b in range(j0, j1 + 1))
            bins = {}
            if (i0, i1) != (0, nx - 1):
                bins[vs[0]] = [i0, i1]
            if (j0, j1) != (0, ny - 1):
                bins[vs[1]] = [j0, j1]
            out.append({"bins": bins})
    return out


def _cross(lib, ctx, info, id_of, raw, xn, yn, opts) -> dict:
    """A cross of x and y: bin edges from the constants each is compared
    with, its EXACT ends and the other's staircase (plan C4), and the
    ranges of x+y and y-x."""
    vs = (xn, yn)
    bds = []
    for n in vs:
        vid = id_of[n]
        if vid not in raw:   # not a random variable: its EXACT range
            raw[vid] = _Bounds()
            lib.dvs_analysis_bounds(ctx, vid, _MODES["exact"], ctypes.byref(opts),
                                    ctypes.byref(raw[vid]))
        bds.append(raw[vid])
    ent: Dict[str, Any] = {"vars": list(vs), "edges": {}, "cells": []}
    known = all(bd.precision != 2 for bd in bds)
    status: Dict[tuple, str] = {}
    if known:
        base = []
        for n, bd in zip(vs, bds):
            sg = info["vars"][n]["signed"]
            lo, hi = _as_var_value(bd.lo, sg), _as_var_value(bd.hi, sg)
            own = {c for c in info["cuts"].get(n, ()) if lo < c <= hi}
            base.append(_cap_edges([lo, hi + 1] + sorted(own), set(), _CROSS_EDGES))
        # y's range over each x bin of x's own edges, and the reverse.
        rows_y = _staircase(lib, ctx, id_of[xn], id_of[yn], bds[1], base[0], opts)
        rows_x = _staircase(lib, ctx, id_of[yn], id_of[xn], bds[0], base[1], opts)
        final = []
        for k, rows in ((0, rows_x), (1, rows_y)):
            steps = set()
            for r in rows:
                if r[3] is not None:
                    steps.update((r[3], r[4] + 1))
            final.append(_cap_edges(base[k] + sorted(steps), set(base[k]), _CROSS_EDGES))
        for n, es in zip(vs, final):
            ent["edges"][n] = [_value(e) for e in es]
        status.update(_cells(final[0], final[1], rows_y, False))
        for k, v in _cells(final[1], final[0], rows_x, True).items():
            if status.get(k) != "unreachable":
                status[k] = v
        nbins = (len(final[0]) - 1, len(final[1]) - 1)
    else:
        for n in vs:
            ent["edges"][n] = [0, 1]
        nbins = (1, 1)
    derived, coupled = [], False
    for kind, expr in ((0, "%s+%s" % vs), (1, "%s-%s" % (yn, xn))):
        d = _Derived()
        rc = (lib.dvs_analysis_derived(ctx, id_of[xn], id_of[yn], kind,
                                       ctypes.byref(bds[0]), ctypes.byref(bds[1]),
                                       ctypes.byref(opts), ctypes.byref(d))
              if known else -1)
        if rc != _ANALYSIS_OK or d.precision == 2:
            derived.append({"expr": expr, "precision": "unknown"})
            continue
        de: Dict[str, Any] = {"expr": expr, "lo": _value(d.lo), "hi": _value(d.hi),
                              "precision": _PREC[d.precision],
                              "impliedLo": _value(d.implied_lo),
                              "impliedHi": _value(d.implied_hi)}
        if d.precision == 0:
            de["on"] = [_value(d.lo), _value(d.hi)]
            off = ([d.lo - 1] if d.lo > d.implied_lo else []) + \
                  ([d.hi + 1] if d.hi < d.implied_hi else [])
            if off:
                de["off"] = [_value(o) for o in off]
        coupled = coupled or bool(d.coupled)
        derived.append(de)
    # The staircases settle some cells; one budgeted check each for the rest.
    sg = [info["vars"][n]["signed"] for n in vs]
    for i in range(nbins[0]):
        for j in range(nbins[1]):
            cell: Dict[str, Any] = {"bins": [i, j], "status": status.get((i, j), "unknown")}
            if known and cell["status"] == "unknown":
                ex, ey = ent["edges"][xn], ent["edges"][yn]
                c = _Cell()
                rc = lib.dvs_analysis_cell(ctx, id_of[xn], _as_raw(int(ex[i])),
                                           _as_raw(int(ex[i + 1]) - 1), id_of[yn],
                                           _as_raw(int(ey[j])), _as_raw(int(ey[j + 1]) - 1),
                                           ctypes.byref(opts), ctypes.byref(c))
                if rc == _ANALYSIS_OK and c.status == 0:
                    cell["status"] = "reachable"
                    cell["witness"] = {xn: _value(_as_var_value(c.x, sg[0])),
                                       yn: _value(_as_var_value(c.y, sg[1]))}
                elif rc == _ANALYSIS_OK and c.status == 1:
                    cell["status"] = "unreachable"
                status[(i, j)] = cell["status"]
            ent["cells"].append(cell)
    forbidden = _forbidden(status, nbins[0], nbins[1], vs) if known else []
    if forbidden:
        ent["forbidden"] = forbidden
    ent["coupled"] = coupled
    ent["derived"] = derived
    return ent


def _cell_counts(lib, ctx, info, id_of, group_of, n_decl, out_crosses, limit,
                 opts) -> None:
    """Exact solution counts per cell (hard constraints), when every group
    holding a cross variable has at most 16 members and ``limit`` solutions:
    the product over those groups of the solutions whose cross variables
    fall in the cell's bins. Other groups are independent and left out."""
    rows_of: Dict[int, Any] = {}   # group -> (members, rows) or None
    for ent in out_crosses:
        vs = ent["vars"]
        if any(id_of[v] >= n_decl for v in vs):
            continue
        gs = sorted({group_of[id_of[v]] for v in vs})
        for g in gs:
            if g in rows_of:
                continue
            mem = [i for i in range(n_decl) if group_of[i] == g]
            rows_of[g] = None
            if len(mem) > 16 or not limit:
                continue
            vids = (ctypes.c_uint32 * len(mem))(*mem)
            buf = (ctypes.c_int64 * (limit * len(mem)))()
            got = ctypes.c_uint32(0)
            if lib.dvs_analysis_enumerate(ctx, vids, len(mem), limit, ctypes.byref(opts),
                                          buf, ctypes.byref(got)) == _ANALYSIS_OK:
                rows_of[g] = (mem, [buf[r * len(mem):(r + 1) * len(mem)]
                                    for r in range(got.value)])
        if any(rows_of[g] is None for g in gs):
            continue
        edges = [[int(e) for e in ent["edges"][v]] for v in vs]
        per_group = []
        for g in gs:
            mem, rows = rows_of[g]
            cols = [(k, mem.index(id_of[v]), info["vars"][v]["signed"])
                    for k, v in enumerate(vs) if group_of[id_of[v]] == g]
            tally: Dict[tuple, int] = {}
            for row in rows:
                key = tuple((k, bisect.bisect_right(edges[k], _as_var_value(row[m], sg)) - 1)
                            for k, m, sg in cols)
                tally[key] = tally.get(key, 0) + 1
            per_group.append(([k for k, _, _ in cols], tally))
        for cell in ent["cells"]:
            n = 1
            for ks, tally in per_group:
                n *= tally.get(tuple((k, cell["bins"][k]) for k in ks), 0)
            cell["count"] = _value(n)
            cell["countPrecision"] = "exact"


def _cell_hits(lib, p, info, id_of, out_crosses, n, opts) -> None:
    """One sampling pass of the problem as the default solver draws it
    (soft constraints on); each cross gets ``nSamples`` and each cell the
    ``hits`` that land in it. A separate pass: the analysis' own probes are
    not draws of the sampler."""
    names = sorted({v for e in out_crosses for v in e["vars"]}, key=lambda v: id_of[v])
    col = {v: k for k, v in enumerate(names)}
    vids = (ctypes.c_uint32 * len(names))(*[id_of[v] for v in names])
    vals = (ctypes.c_int64 * (n * len(names)))()
    got = ctypes.c_uint32(0)
    if lib.dvs_analysis_sample(p, n, 1, ctypes.byref(opts), vids, len(names), vals,
                               ctypes.byref(got)) != _ANALYSIS_OK:
        return
    rows = [[_as_var_value(vals[r * len(names) + k], info["vars"][v]["signed"])
             for k, v in enumerate(names)] for r in range(got.value)]
    for ent in out_crosses:
        edges = [[int(e) for e in ent["edges"][v]] for v in ent["vars"]]
        hits: Dict[tuple, int] = {}
        for row in rows:
            key = []
            for v, es in zip(ent["vars"], edges):
                k = bisect.bisect_right(es, row[col[v]]) - 1
                if k < 0 or k >= len(es) - 1:
                    break
                key.append(k)
            else:
                hits[tuple(key)] = hits.get(tuple(key), 0) + 1
        ent["nSamples"] = got.value
        for cell in ent["cells"]:
            cell["hits"] = hits.get(tuple(cell["bins"]), 0)


def _var_bounds(lib, ctx, vid, signed, mode, segments, opts, bd=None) -> dict:
    bd = bd if bd is not None else _Bounds()
    rc = lib.dvs_analysis_bounds(ctx, vid, _MODES[mode], ctypes.byref(opts),
                                 ctypes.byref(bd))
    if rc != _ANALYSIS_OK or bd.precision == 2:
        return {"precision": "unknown", "mode": mode}
    ent: Dict[str, Any] = {
        "lo": _value(_as_var_value(bd.lo, signed)),
        "hi": _value(_as_var_value(bd.hi, signed)),
        "precision": _PREC[bd.precision], "mode": mode,
        "knownBits": {"mask": _value(bd.kb_mask), "value": _value(bd.kb_value)}}
    if segments > 0:
        cap = segments + 1
        segs = (_Segment * cap)()
        n = ctypes.c_uint32(0)
        if lib.dvs_analysis_segments(ctx, vid, None, 0, segments,
                                     ctypes.byref(opts), None, segs, cap,
                                     ctypes.byref(n)) == _ANALYSIS_OK:
            ivs = (_Segment * max(n.value, 1))()
            ni = ctypes.c_uint32(0)
            lib.dvs_analysis_intervals(segs, n.value, int(signed), ivs,
                                       ctypes.byref(ni))
            ent["intervals"] = [[_value(_as_var_value(ivs[i].lo, signed)),
                                 _value(_as_var_value(ivs[i].hi, signed))]
                                for i in range(ni.value)]
            unk = any(segs[i].status == _SEG_UNKNOWN for i in range(n.value))
            ent["intervalsPrecision"] = "over" if unk else "exact"
    return ent


def _reach(lib, p, soft, k, opts) -> dict:
    r = _Reach()
    rc = lib.dvs_analysis_constraint(p, int(soft), k, ctypes.byref(opts),
                                     ctypes.byref(r))
    if rc != _ANALYSIS_OK:
        return {"precision": "unknown"}
    out: Dict[str, Any] = {}
    if r.can_hold != 0:
        out["canHold"] = r.can_hold == _REACH_YES
    if r.can_fail != 0:
        out["canFail"] = r.can_fail == _REACH_YES
    out["precision"] = "exact" if len(out) == 2 else "unknown"
    return out


# ------------------------------------------------------------------ #
# dvs-analyze                                                          #
# ------------------------------------------------------------------ #

def main(argv: Optional[List[str]] = None) -> int:
    ap = argparse.ArgumentParser(
        prog="dvs-analyze",
        description="Analyse a dv-solve problem (text form) and write the "
                    "analysis-results JSON (format dv-solve-analysis v1).")
    ap.add_argument("problem", help="problem file in the text form ('-': stdin)")
    ap.add_argument("-o", "--output", help="output file (default: stdout)")
    ap.add_argument("--mode", choices=list(_MODES), default="exact",
                    help="how ranges are found (default: exact)")
    ap.add_argument("--segments", type=int, default=0,
                    help="report reachable intervals at this many equal "
                         "segments per range (default: 0, none)")
    ap.add_argument("--max-restarts", type=int, default=1000,
                    help="restart budget per solver call (0: none; default 1000)")
    ap.add_argument("--time-limit-ms", type=int, default=0,
                    help="time budget per solver call in ms (0: none)")
    ap.add_argument("--enum-limit", type=int, default=4096,
                    help="largest group counted by enumeration (default 4096)")
    ap.add_argument("--no-constraints", action="store_true",
                    help="skip constraint reachability")
    ap.add_argument("--cross", action="append", metavar="X,Y",
                    help="report the joint domain of two variables "
                         "(repeatable; 'auto': every linked pair)")
    ap.add_argument("--samples", type=int, default=256,
                    help="sampler draws binned into cross cells (default 256)")
    a = ap.parse_args(argv)
    crosses: Any = None
    if a.cross and "auto" in a.cross:
        crosses = "auto"
    elif a.cross:
        crosses = []
        for c in a.cross:
            xy = c.split(",")
            if len(xy) != 2 or not all(xy):
                ap.error("--cross: expected X,Y, got %r" % c)
            crosses.append((xy[0].strip(), xy[1].strip()))
    if a.problem == "-":
        text = sys.stdin.read()
    else:
        with open(a.problem) as f:
            text = f.read()
    try:
        res = analyze(text, mode=a.mode, segments=a.segments,
                      max_restarts=a.max_restarts, time_limit_ms=a.time_limit_ms,
                      enum_limit=a.enum_limit, constraints=not a.no_constraints,
                      crosses=crosses, samples=a.samples)
    except (AnalysisError, ValueError) as e:
        print("dvs-analyze: %s" % e, file=sys.stderr)
        return 1
    s = json.dumps(res, indent=2) + "\n"
    if a.output:
        with open(a.output, "w") as f:
            f.write(s)
    else:
        sys.stdout.write(s)
    return 0


if __name__ == "__main__":
    sys.exit(main())
