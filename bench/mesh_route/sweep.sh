#!/bin/bash
# Run mesh_dvs.py over every instance in inst/ and every encoding/mode.
# Usage: [ENCS='pin reach'] [SCALE=0] sweep.sh OUT.jsonl [time_ms]
# (the full run takes ~10-15 min; ENCS/SCALE split it into parts)
here=$(cd "$(dirname "$0")" && pwd)
root=$(cd "$here/../.." && pwd)
PY=${PY:-$root/packages/python/bin/python}
out=$1; tms=${2:-20000}
: > "$out"
run() {  # run INST ARGS...: one JSON line, or a KILLED line after 120 s
  PYTHONPATH=$root/src timeout 120 $PY "$here/mesh_dvs.py" "$@" >> "$out" 2>/dev/null \
    || [ $? -ne 124 ] || echo "{\"inst\":\"$(basename $1 .json)\",\"args\":\"${*:2}\",\"status\":\"KILLED\"}" >> "$out"
}
for j in "$here"/inst/*.json; do
  case $(basename $j) in m_*|free*) continue;; esac
  for enc in ${ENCS:-pin pinite const reach}; do
    for mode in "" "--lcg" "--fair" "--fair --lcg"; do
      run "$j" --enc $enc $mode --time-ms $tms
    done
  done
done
# Many-path instances: arc disjointness, shortest by re-solving with caps.
[ "${SCALE:-1}" = 0 ] || for n in 8 16; do
  for enc in pin reach; do
    for mode in "" "--lcg" "--fair" "--fair --lcg"; do
      run "$here/inst_scale/s$n.json" --enc $enc $mode --disj arc --short tight --time-ms 100000
    done
  done
done
