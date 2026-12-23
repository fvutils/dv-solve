#!/bin/bash
# Baseline sweep of bench/seqgen/gen.py: every prob/style over SIZES x SEEDS.
# usage: bench/seqgen/sweep.sh OUT.jsonl   env: SIZES="q:len:dead ..." SEEDS="1 2 3" TMS=10000
# Run from the repo root. One JSON line per run; a hung run gets status TIMEOUT.
OUT=${1:?out file}
SIZES=${SIZES:-"200:48:0.7 1000:64:0.4 1000:64:0.7"}
SEEDS=${SEEDS:-"1 2 3"}
STYLES=${STYLES:-"hdr:impl hdr:case fsm:impl fsm:ite desc:sel desc:ite desc:impl roster:impl"}
TMS=${TMS:-10000}
for sz in $SIZES; do IFS=: read q l dd <<< "$sz"
 for is in $SEEDS; do for ps in $STYLES; do p=${ps%%:*}; s=${ps##*:}
  r=$(PYTHONPATH=src timeout $((TMS/1000+60)) packages/python/bin/python bench/seqgen/gen.py \
      --prob $p --style $s --q $q --len $l --dead $dd --inst-seed $is --time-ms $TMS 2>/dev/null | tail -1)
  [ -n "$r" ] || r="{\"prob\":\"$p\",\"style\":\"$s\",\"q\":$q,\"len\":$l,\"inst_seed\":$is,\"status\":\"TIMEOUT\"}"
  echo "$r" | sed "s/^{/{\"dead\": $dd, /" >> "$OUT"
 done; done
done
