"""The C arrangement (src/c/dvs_arrange.c) behind arrange.Arrangement's
API, for tests that check the two draw the same values (test only).

Ports are named here as in Python and numbered for C in the order the
template's dicts give them."""

import ctypes
from typing import Dict, Optional, Sequence, Tuple

from .arrange import _Value
from .ctx import SolveCtx, _SolveOpts
from .lib import _load_lib

_U32 = ctypes.c_uint32
_I64 = ctypes.c_int64
_NONE = 0xFFFFFFFF


class _Port(ctypes.Structure):
    _fields_ = [("tid", _U32), ("port", _U32)]


class _Leaf(ctypes.Structure):
    _fields_ = [("is_value", ctypes.c_uint8), ("v", _I64)]


def _arr(t, xs):
    xs = list(xs)
    return (t * max(1, len(xs)))(*xs)


def _ranges(ranges):
    r = list((ranges or {}).items())
    return (len(r), _arr(_U32, [k for k, _ in r]), _arr(_I64, [v[0] for _, v in r]),
            _arr(_I64, [v[1] for _, v in r]))


def _sigs(lib):
    if getattr(lib, "_carrange_sigs", False):
        return
    P, p = ctypes.c_void_p, ctypes.POINTER
    lib.dvs_arrange_new.restype = P
    lib.dvs_arrange_new.argtypes = [P, _U32, ctypes.c_int, _U32, ctypes.c_int32]
    lib.dvs_arrange_free.argtypes = [P]
    lib.dvs_arrange_free.restype = None
    lib.dvs_arrange_template.argtypes = [P, P, _U32, p(_U32), p(_U32), _U32, p(_U32), p(_U32),
                                         _U32, p(_U32), p(_I64), _U32, p(_U32), p(_I64), p(_I64)]
    lib.dvs_arrange_candidates.argtypes = [P, _U32, _U32, _U32, p(_Port)]
    lib.dvs_arrange_offer.argtypes = [P, _U32, _U32, _U32, p(_I64)]
    lib.dvs_arrange_fix.argtypes = [P, _U32, _I64]
    lib.dvs_arrange_demand.argtypes = [P, _U32, p(_U32), _U32, p(_Port), ctypes.c_int, _U32,
                                       p(_Leaf), p(_U32), _U32, p(_U32), p(_I64), p(_I64)]
    lib.dvs_arrange_solve.argtypes = [P, p(_SolveOpts)]
    lib.dvs_arrange_get_value.argtypes = [P, _U32]
    lib.dvs_arrange_get_value.restype = _I64
    for f in ("n_instances", "full", "rounds"):
        getattr(lib, "dvs_arrange_" + f).argtypes = [P]
    lib.dvs_arrange_n_instances.restype = _U32
    lib.dvs_arrange_rounds.restype = _U32
    lib.dvs_arrange_unsat_reach.argtypes = [P, p(ctypes.c_int32), p(ctypes.c_int32)]
    lib.dvs_arrange_skipped.argtypes = [P]
    lib.dvs_arrange_skipped.restype = _U32
    lib.dvs_arrange_pruned_from.argtypes = [P]
    lib.dvs_arrange_pruned_from.restype = ctypes.c_int32
    lib.dvs_arrange_n_demands.argtypes = [P]
    lib.dvs_arrange_n_demands.restype = _U32
    lib.dvs_arrange_supplier_of.argtypes = [P, _U32, p(_U32)]
    lib.dvs_arrange_instance.argtypes = [P, _U32, p(_U32), p(_U32)]
    lib.dvs_arrange_instance_input.argtypes = [P, _U32, _U32]
    lib.dvs_arrange_instance_input.restype = ctypes.c_int32
    lib._carrange_sigs = True


class CArrangement:
    """Arrangement's building and solving calls, done by the C port."""

    def __init__(self, ctx: SolveCtx, limit: int = 64, share: bool = False,
                 order_width: int = 16, growth: str = "levels",
                 short_restarts: int = 1, max_levels: Optional[int] = None):
        if share:
            raise ValueError("share is not in the C port")
        self._lib = lib = _load_lib()
        _sigs(lib)
        self.ctx = ctx
        g = {"levels": 0, "path": 1}[growth]
        self._a = lib.dvs_arrange_new(ctx._ctx, limit, g, short_restarts,
                                      -1 if max_levels is None else max_levels)
        if not self._a:
            raise MemoryError("dvs_arrange_new")
        self._out: list = []        # tid -> {port name: index}
        self._in: list = []
        self._keep = []             # problems the C side refers to

    def close(self) -> None:
        if self._a:
            self._lib.dvs_arrange_free(self._a)
            self._a = None

    def __del__(self):
        self.close()

    def _ports(self, ports):
        ps = list((ports or {}).items())
        return (len(ps), _arr(_U32, [len(v) for _, v in ps]),
                _arr(_U32, [i for _, v in ps for i in v]))

    def template(self, problem, outputs: Dict[str, Sequence[int]] = None,
                 inputs: Dict[str, Sequence[int]] = None, fixed: Dict[int, int] = None,
                 ranges: Dict[int, Tuple[int, int]] = None) -> int:
        fx = list((fixed or {}).items())
        tid = self._lib.dvs_arrange_template(
            self._a, problem._sp, *self._ports(outputs), *self._ports(inputs),
            len(fx), _arr(_U32, [k for k, _ in fx]), _arr(_I64, [v for _, v in fx]),
            *_ranges(ranges))
        if tid < 0:
            raise ValueError(f"template refused: {tid}")
        self._keep.append(problem)
        self._out.append({k: i for i, k in enumerate(outputs or {})})
        self._in.append({k: i for i, k in enumerate(inputs or {})})
        return tid

    def _pports(self, ports):
        return _arr(_Port, [_Port(t, self._out[t][p]) for t, p in ports])

    def candidates(self, tid: int, port: str, serving) -> None:
        serving = list(serving)
        rc = self._lib.dvs_arrange_candidates(self._a, tid, self._in[tid][port],
                                              len(serving), self._pports(serving))
        if rc:
            raise ValueError(rc)

    def offer(self, tid: int, port: str, offers) -> None:
        offers = [list(o) for o in offers]
        rc = self._lib.dvs_arrange_offer(self._a, tid, self._in[tid][port], len(offers),
                                         _arr(_I64, [v for o in offers for v in o]))
        if rc:
            raise ValueError(rc)

    def fix(self, var: int, value: int) -> bool:
        rc = self._lib.dvs_arrange_fix(self._a, var, value)
        if rc < 0:
            raise RuntimeError(rc)
        return rc == 1

    def demand(self, leaves, extends=(), exactly_one: bool = True, offers=(),
               ranges=None) -> int:
        leaves, extends = list(leaves), list(extends)
        offs = [o if len(o) == 2 and not isinstance(o[0], int) else (o, None)
                for o in offers]
        flat = [_Leaf(1, v) if isinstance(v, _Value) else _Leaf(0, v)
                for o, _ in offs for v in o]
        pres = _arr(_U32, [_NONE if p is None else p for _, p in offs])
        rc = self._lib.dvs_arrange_demand(self._a, len(leaves), _arr(_U32, leaves),
                                          len(extends), self._pports(extends),
                                          1 if exactly_one else 0, len(offs),
                                          _arr(_Leaf, flat), pres, *_ranges(ranges))
        if rc < 0:
            raise RuntimeError(rc)
        return rc

    def solve(self, seed: int = 0, max_conflicts: int = 0, max_restarts: int = 0,
              use_phase_save: bool = False, max_shave_iters: int = 0,
              fair_pick: bool = False, time_limit_ms: int = 0, use_lcg: bool = True,
              seq_pick: bool = False) -> int:
        opts = _SolveOpts(seed=seed, max_conflicts=max_conflicts, max_restarts=max_restarts,
                          use_phase_save=int(use_phase_save), fair_pick=int(fair_pick),
                          max_shave_iters=max_shave_iters, time_limit_ms=time_limit_ms,
                          use_lcg=int(use_lcg), seq_pick=int(seq_pick))
        return self._lib.dvs_arrange_solve(self._a, ctypes.byref(opts))

    def get_value(self, var: int) -> int:
        return self._lib.dvs_arrange_get_value(self._a, var)

    @property
    def n_instances(self) -> int:
        return self._lib.dvs_arrange_n_instances(self._a)

    @property
    def n_demands(self) -> int:
        return self._lib.dvs_arrange_n_demands(self._a)

    def supplier_of(self, d: int):
        """What served demand *d*: ``("inst", index)``, ``"offer"`` or None."""
        x = _U32()
        k = self._lib.dvs_arrange_supplier_of(self._a, d, ctypes.byref(x))
        return ("inst", x.value) if k == 1 else "offer" if k == 2 else None

    def instance(self, i: int):
        """Instance *i* as ``(tid, base, [demand of each input port])``."""
        tid, base = _U32(), _U32()
        if self._lib.dvs_arrange_instance(self._a, i, ctypes.byref(tid), ctypes.byref(base)):
            return None
        ins = []
        while True:
            d = self._lib.dvs_arrange_instance_input(self._a, i, len(ins))
            if d < 0:
                return tid.value, base.value, ins
            ins.append(d)

    @property
    def full(self) -> bool:
        return bool(self._lib.dvs_arrange_full(self._a))

    @property
    def rounds(self) -> int:
        return self._lib.dvs_arrange_rounds(self._a)

    @property
    def skipped(self) -> int:
        return self._lib.dvs_arrange_skipped(self._a)

    @property
    def pruned_from(self):
        """First instance of the standing pruned levels, or None."""
        n = self._lib.dvs_arrange_pruned_from(self._a)
        return None if n < 0 else n

    @property
    def unsat_reach(self):
        """(demand, leaf) the hulls excluded when they proved the scenario
        unsat (leaf None: nothing can serve it), or None; Python's
        unsat_reach holds these as its first two items."""
        d, j = ctypes.c_int32(), ctypes.c_int32()
        if not self._lib.dvs_arrange_unsat_reach(self._a, ctypes.byref(d), ctypes.byref(j)):
            return None
        return d.value, (None if j.value < 0 else j.value)
