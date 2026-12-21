"""Verilator 5.046's randomize() protocol, driving any SMT-LIB2 solver over a pipe.

A re-implementation of `VlRandomizer::next()` in
`share/verilator/include/verilated_random.cpp` of the pinned Verilator
(packages/verilator, tools.lock.json), for problems without randc,
`unique` arrays or solve-before. One solver process lives for the whole run,
as in Verilator (`getSolver()` opens it once). Per randomize():

    (set-option :produce-models true) (set-logic QF_ABV)
    (define-fun __Vbv ...) (define-fun __Vbool ...)
    (declare-fun <var> () (_ BitVec <w>))      every rand variable, by name
    (assert (= #b1 <constraint>))              every constraint
    (check-sat)  -> sat: (get-value (<vars>))
    up to 4 times, while sat:
        (assert (= #b<r> <1-bit XOR of about half of all rand bits>))
        (check-sat)  -> sat: (get-value ...)  unsat: stop
    (reset)

The result is the last satisfying model. VlRNG is replaced by a seeded
`random.Random`, so the hash constraints have the same shape and the same
distribution, not the same bits. The fidelity test
(tests/unit/test_vlt_protocol.py) compares this stream with one captured
from the real Verilator.

`Session5055` is the protocol of Verilator 5.054 and later, whose default
sampler is UniGen2 (`VlRandomizer::unigen2`): the first randomize() of a
constraint set solves once and then pins random target values bit by bit; the
later ones take solutions from a batch, refilled by enumerating the part of the
solution space that random XORs cut out. Many calls then send nothing. With
`VlRNG`, Verilator's own generator, it sends exactly the bytes the real one
does. The perf records still use `Session`: PROTOCOL says which.
"""
from __future__ import annotations

import math
import os
import random
import re
import resource
import subprocess
import sys
import threading
import time

PROTOCOL = "verilator-5.046"
PROTOCOL_5055 = "verilator-5.055"
CALL_BUDGET_S = 10.0  # one randomize(); past it the solver is killed
HASH_LEN = 1          # _VL_SOLVER_HASH_LEN
HASH_LEN_TOTAL = 4    # _VL_SOLVER_HASH_LEN_TOTAL

# v0.1.0 keeps a 10 MB frontend struct on the stack; every arm gets the same
# limit (tests/perf/run_sat.py).
STACK_BYTES = 64 << 20


def _limits():
    try:
        resource.setrlimit(resource.RLIMIT_STACK, (STACK_BYTES, STACK_BYTES))
    except ValueError:
        # macOS only lets a running process lower its stack limit (measured
        # on the GitHub runner: 8 MiB soft, any raise refused), so the
        # solver keeps the default stack there.
        if sys.platform != "darwin":
            raise


_PRELUDE = ("(set-option :produce-models true)\n"
            "(set-logic QF_ABV)\n"
            "(define-fun __Vbv ((b Bool)) (_ BitVec 1) (ite b #b1 #b0))\n"
            "(define-fun __Vbool ((v (_ BitVec 1))) Bool (= #b1 v))\n")
_VAL = re.compile(r"\(\s*([A-Za-z_][\w.$]*)\s+(#b[01]+|#x[0-9a-fA-F]+|\(_\s+bv(\d+)\s+\d+\))\s*\)")


class ProtocolError(RuntimeError):
    """The solver answered something Verilator would warn about."""


def _value(lit: str, dec: str) -> int:
    if dec:
        return int(dec)
    return int(lit[2:], 2) if lit.startswith("#b") else int(lit[2:], 16)


def hash_constraint(widths: dict, rng: random.Random, bits: int = HASH_LEN) -> str:
    """`VlRandomizer::randomConstraint`: `(= #b<r> <XOR of ~half the bits>)`."""
    names = sorted(widths)            # m_vars is a std::map: ordered by name
    var_bits = sum(widths[n] for n in names)
    h = rng.getrandbits(32) & ((1 << bits) - 1)
    out = "(= #b" + "".join("1" if h >> i & 1 else "0" for i in range(bits - 1, -1, -1))
    if bits > 1:
        out += " (concat"
    for _ in range(bits):
        left, want = var_bits, (var_bits + 1) // 2
        if var_bits > 2:
            out += " (bvxor"
        for n in names:
            for j in range(widths[n]):
                emit = rng.getrandbits(32) % left < want
                left -= 1
                if emit:
                    out += f" ((_ extract {j} {j}) {n})"
                    want -= 1
                    if want == 0:
                        break
            if want == 0:
                break
        if var_bits > 2:
            out += ")"
    if bits > 1:
        out += ")"
    return out + ")"


def randomize_script(widths: dict, cons: list) -> str:
    """The fixed part of one randomize(): prelude, declarations, constraints."""
    s = _PRELUDE
    s += "".join(f"(declare-fun {n} () (_ BitVec {widths[n]}))\n" for n in sorted(widths))
    s += "".join(f"(assert (= #b1 {c}))\n" for c in cons)
    return s


class Session:
    """One solver process, randomized against repeatedly.

    `cons` are Verilator-form constraints: 1-bit bit-vector expressions, as
    Verilator emits them (`(__Vbv (bvult a b))`). `log`, when given, receives
    every command sent, for the fidelity test.
    """

    PROBE = "(set-logic QF_ABV)\n(check-sat)\n(reset)\n"

    def __init__(self, argv: list, widths: dict, cons: list, env: dict | None = None,
                 log: list | None = None):
        self.widths = dict(widths)
        self.names = sorted(widths)
        self.fixed = randomize_script(widths, cons)
        # emitGetValue writes " <name>" per variable: "(get-value ( a b))".
        self.getv = "(get-value (" + "".join(" " + n for n in self.names) + "))\n"
        self.log = log
        self.p = subprocess.Popen(argv, stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                                  stderr=subprocess.DEVNULL, text=True, bufsize=1,
                                  preexec_fn=_limits,
                                  env={**os.environ, **(env or {})})
        # getSolver()'s liveness probe, sent once per process.
        self._send(self.PROBE)
        if self._line() != "sat":
            raise ProtocolError("solver failed the liveness probe")

    def _send(self, s: str) -> None:
        if self.log is not None:
            self.log.append(s)
        self.p.stdin.write(s)
        self.p.stdin.flush()

    def _line(self) -> str:
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise ProtocolError("solver exited")
            if line.strip():
                return line.strip()

    def _sexpr(self) -> str:
        """One parenthesised reply, which may span lines."""
        buf, depth = "", 0
        while True:
            line = self.p.stdout.readline()
            if not line:
                raise ProtocolError("solver exited during a reply")
            buf += line
            depth += line.count("(") - line.count(")")
            if depth <= 0 and "(" in buf:
                return buf

    def _model(self) -> dict:
        self._send(self.getv)
        buf = self._sexpr()
        m = {n: _value(lit, dec) for n, lit, dec in _VAL.findall(buf)}
        if set(m) != set(self.names):
            raise ProtocolError("unparsable get-value response")
        return m

    def randomize(self, rng: random.Random) -> tuple:
        """One randomize(): (model, number of check-sats). A call that runs
        past CALL_BUDGET_S kills the solver and raises ProtocolError."""
        watchdog = threading.Timer(CALL_BUDGET_S, self.p.kill)
        watchdog.start()
        try:
            return self._randomize(rng)
        except ProtocolError:
            if not watchdog.is_alive():
                raise ProtocolError(f"randomize() took over {CALL_BUDGET_S:g} s")
            raise
        finally:
            watchdog.cancel()

    def _randomize(self, rng: random.Random) -> tuple:
        self._send(self.fixed + "(check-sat)\n")
        v = self._line()
        if v != "sat":
            raise ProtocolError(f"base problem: {v}")
        model, checks = self._model(), 1
        for _ in range(HASH_LEN_TOTAL):
            self._send("(assert " + hash_constraint(self.widths, rng) + ")\n\n(check-sat)\n")
            checks += 1
            v = self._line()
            if v == "unsat":
                break
            if v != "sat":
                raise ProtocolError(f"hash check: {v}")
            model = self._model()
        self._send("(reset)\n")
        return model, checks

    def close(self) -> float:
        """End the process; its CPU time in seconds (user + system)."""
        try:
            self.p.stdin.write("(exit)\n")
            self.p.stdin.close()
        except (BrokenPipeError, OSError):
            pass
        _, status, ru = os.wait4(self.p.pid, 0)
        self.p.returncode = 0
        self.p.stdout.close()
        return ru.ru_utime + ru.ru_stime


class VlRNG:
    """Verilator's generator (`VlRNG`, xoroshiro128**), seeded as by srandom().
    getrandbits(32) is VL_RANDOM_RNG_I: the low half of one 64-bit draw."""

    _M = (1 << 64) - 1

    def __init__(self, seed: int):
        self.s = []
        x = seed & self._M
        for _ in range(2):               # splitmix64
            x = (x + 0x9E3779B97F4A7C15) & self._M
            z = ((x ^ (x >> 30)) * 0xBF58476D1CE4E5B9) & self._M
            z = ((z ^ (z >> 27)) * 0x94D049BB133111EB) & self._M
            self.s.append(z ^ (z >> 31))

    def _rotl(self, x: int, k: int) -> int:
        return ((x << k) | (x >> (64 - k))) & self._M

    def getrandbits(self, k: int) -> int:
        s0, s1 = self.s
        out = (self._rotl((s0 * 5) & self._M, 7) * 9) & self._M
        s1 ^= s0
        self.s = [self._rotl(s0, 24) ^ s1 ^ ((s1 << 16) & self._M), self._rotl(s1, 37)]
        return out & ((1 << k) - 1)


# VlRandomizer's UniGen2 constants (verilated_random.cpp).
_UG2_KAPPA = 0.638
_UG2_TINY = 61            # solutions; a smaller space is enumerated whole
_UG2_LARGE_HASH = 10      # XORs at most; a space still too big is "large"
_UG2_LARGE_THRESH = 16
_UG2_LARGE_BATCH = 16
_WITNESS = re.compile(r"\(([A-Za-z_][\w.$]*)( *#(?:b[01]+|x[0-9a-fA-F]+) *)\)")


class Session5055(Session):
    """Verilator 5.054+: UniGen2 sampling. Scalar variables; no soft
    constraints, randc, `unique` arrays or solve-before.

    The names follow VlRandomizer's methods, and so does the order of the
    random draws. One Session is one object whose constraint set never changes.
    """

    PROBE = "; sampler: default\n" + Session.PROBE

    def __init__(self, *args, **kw):
        super().__init__(*args, **kw)
        logic = "(set-logic QF_ABV)\n"
        self.fixed_flat = self.fixed.replace(
            logic, "(set-option :produce-unsat-assumptions true)\n" + logic, 1)
        self.first = True                # the set is first seen: unigen2() declines
        self.params = None               # (hash bits, lo, hi, large), once estimated
        self.last_i = -1                 # XOR count that worked last
        self.batch = []                  # solutions not handed out yet
        self.checks = 0

    def _status(self, cmd: str) -> str:
        self._send(cmd)
        self.checks += 1
        v = self._line()
        if v not in ("sat", "unsat", "unknown"):
            raise ProtocolError(f"{cmd.strip()}: {v}")
        return v

    def _randomize(self, rng) -> tuple:
        self.checks = 0
        m = self._unigen2(rng)
        if m is None:
            m = self._flat(rng)
        return m, self.checks

    # ---- the first call: solve, then pin random bits

    def _flat(self, rng) -> dict:
        self._send(self.fixed_flat)
        v = self._status("(check-sat)\n")
        if v != "sat":
            raise ProtocolError(f"base problem: {v}")
        model = self._pins(rng, self._model())
        self._send("(reset)\n")
        return model

    def _pins(self, rng, model: dict) -> dict:
        out, live = "", []
        for n in self.names:
            for b in range(self.widths[n]):
                k = len(live)
                out += (f"(declare-fun a{k} () Bool)\n(assert (= a{k} (= ((_ extract {b} {b}) {n})"
                        f" #b{rng.getrandbits(32) & 1})))\n")
                live.append(k)
        self._send(out)
        npins = len(live)
        for _ in range(npins + 1):
            v = self._status("(check-sat-assuming (" + "".join(f" a{k}" for k in live) + "))\n")
            if v == "sat":
                return self._model()
            if v != "unsat":
                break
            self._send("(get-unsat-assumptions)\n")
            core = [int(x) for x in re.findall(r"\d+", self._sexpr())]
            drop = next((k for k in core if k < npins), None)
            if drop is None:
                break
            if drop in live:
                live.remove(drop)
        return model

    # ---- the later calls: a batch of solutions of one random cell

    def _unigen2(self, rng):
        if self.first:
            self.first = False
            return None
        if not self.batch:
            self._send(self.fixed)
            ok = True
            if self.params is None:
                self.params = self._estimate(rng)
                self.last_i = -1
                ok = self.params is not None
            ok = ok and self._generate(rng)
            self._send("(reset)\n")
            if not ok:
                return None
        w = self.batch.pop()
        return {n: _value(w[n].strip(), "") for n in self.names}

    def _bsat(self, bound: int, rng=None):
        """Up to `bound` different solutions, or None if the solver gave up.
        With `rng`, each is asked to differ from the last in one variable."""
        out, k = [], 0
        while len(out) < bound:
            v = None
            if rng is not None and out:
                n = self.names[rng.getrandbits(32) % len(self.names)]
                self._send(f"(declare-fun d{k} () Bool)\n"
                           f"(assert (= d{k} (not (= {n} {out[-1][n]}))))\n")
                v = self._status(f"(check-sat-assuming (d{k}))\n")
                k += 1
            if v != "sat":
                v = self._status("(check-sat)\n")
            if v != "sat":
                if v != "unsat":
                    return None
                break
            self._send(self.getv)
            # The value text is echoed back as the solver wrote it.
            w = dict(_WITNESS.findall(self._sexpr()))
            if set(w) != set(self.names):
                return None
            self._send("(assert (not (and"
                       + "".join(f" (= {n} {w[n]})" for n in self.names) + ")))\n")
            out.append(w)
        return out

    def _xors(self, rng, bits: int) -> None:
        if bits <= 0:
            return
        out = "(assert (= #b" + "".join(str(rng.getrandbits(32) & 1) for _ in range(bits))
        if bits > 1:
            out += " (concat"
        for _ in range(bits):
            out += " (bvxor #b0"
            for n in self.names:
                for j in range(self.widths[n]):
                    if rng.getrandbits(32) & 1:
                        out += f" ((_ extract {j} {j}) {n})"
            out += ")"
        self._send(out + (")" if bits > 1 else "") + "))\n")

    def _estimate(self, rng):
        """How finely to cut the space: (XOR count, lo, hi, large)."""
        pivot = math.ceil(4.03 * (1 + 1 / _UG2_KAPPA) ** 2)
        hi = math.ceil(1 + math.sqrt(2) * (1 + _UG2_KAPPA) * pivot)
        lo = math.floor(pivot / (math.sqrt(2) * (1 + _UG2_KAPPA)))
        self._send("(push 1)\n")
        tiny = self._bsat(_UG2_TINY)
        self._send("(pop 1)\n")
        if tiny is None:
            return None
        if 1 <= len(tiny) < _UG2_TINY:
            return 0, len(tiny), len(tiny) + 1, False
        for i in range(1, min(sum(self.widths.values()), _UG2_LARGE_HASH) + 1):
            self._send("(push 1)\n")
            self._xors(rng, i)
            cell = self._bsat(_UG2_TINY)
            self._send("(pop 1)\n")
            if cell is None:
                return None
            if 1 <= len(cell) < _UG2_TINY:
                bits = math.log2(len(cell)) + i + math.log2(1.8) - math.log2(pivot)
                return math.floor(bits + 0.5), lo, hi, False
        return _UG2_LARGE_HASH, lo, _UG2_LARGE_THRESH, True

    def _generate(self, rng) -> bool:
        """Refill the batch from the first cell of a usable size."""
        bits, lo, hi, large = self.params
        cands = [bits - 2, bits - 1, bits]
        if large:
            cands.reverse()
        elif self.last_i >= 0:
            j = self.last_i - (bits - 2)
            cands[0], cands[j] = cands[j], cands[0]
        for i in cands:
            if i < 0:
                continue
            self._send("(push 1)\n")
            self._xors(rng, i)
            cell = self._bsat(hi, rng if large else None)
            ok = cell is not None and lo <= len(cell) and (len(cell) < hi or large)
            if ok:
                self.last_i = i
                idx = list(range(len(cell)))
                for k in range(min(_UG2_LARGE_BATCH, len(cell)) if large else lo):
                    p = k + rng.getrandbits(32) % (len(idx) - k)
                    idx[k], idx[p] = idx[p], idx[k]
                    self.batch.append(cell[idx[k]])
            self._send("(pop 1)\n")
            if ok:
                return True
        self.last_i = -1
        return False


def sample(argv: list, widths: dict, cons: list, n: int, seed: int,
           env: dict | None = None) -> dict:
    """n randomize() calls in one process: models, per-call wall time, CPU."""
    rng = random.Random(seed)
    s = Session(argv, widths, cons, env)
    models, wall, checks = [], [], 0
    try:
        for _ in range(n):
            t0 = time.perf_counter()
            m, c = s.randomize(rng)
            wall.append(time.perf_counter() - t0)
            models.append(tuple(m[k] for k in sorted(widths)))
            checks += c
    finally:
        cpu = s.close()
    return {"models": models, "wall_s": wall, "cpu_s": cpu, "checks": checks}
