"""Root conftest: ensure local packages/zuspec-dataclasses and src/ take priority."""
import os
import sys
from pathlib import Path

_REPO = Path(__file__).parent.parent

# Fixtures and tests build libdv_solve with ``cmake --build``.  A bare
# ``--parallel`` becomes ``make -j`` (no limit) under the Makefile generator,
# which on a 32-core host starts hundreds of compilers and can exceed a batch
# job's memory cap (the OOM killer then takes out the whole job).  Builds
# instead take their job count from CMAKE_BUILD_PARALLEL_LEVEL, which we
# bound here unless the caller already set it.
if not os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL"):
    try:
        _ncpu = len(os.sched_getaffinity(0))
    except AttributeError:
        _ncpu = os.cpu_count() or 1
    os.environ["CMAKE_BUILD_PARALLEL_LEVEL"] = str(max(1, min(_ncpu, 4)))

# Our solver src must come before any editable install of another zuspec-solver
_LOCAL_SOLVER = str(_REPO / "src")
if _LOCAL_SOLVER not in sys.path:
    sys.path.insert(0, _LOCAL_SOLVER)

# Local zuspec-dataclasses before any external copy
_LOCAL_ZDC = str(_REPO / "packages" / "zuspec-dataclasses" / "src")
if _LOCAL_ZDC not in sys.path:
    sys.path.insert(0, _LOCAL_ZDC)

# Local dv-flow-libhdlsim before any external copy
_LOCAL_HDLSIM = str(_REPO / "packages" / "dv-flow-libhdlsim" / "src")
if _LOCAL_HDLSIM not in sys.path:
    sys.path.insert(0, _LOCAL_HDLSIM)
