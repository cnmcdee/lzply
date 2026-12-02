#!/bin/bash
# run_sweep2.sh - stage 2: exact verification of the k=24 cases, baselines
# re-run exact, per-kind nonlin stats, product head-to-head, scale-up.
set -u
cd "$(dirname "$0")"
BIN=./randfec
LOGDIR=results
mkdir -p "$LOGDIR"

run() { # run <tag> <args...>
    local tag="$1"; shift
    local log="$LOGDIR/sweep2-${tag}.log"
    echo "=== $tag : $(date -u +%FT%TZ) ===" | tee -a "$log"
    "$BIN" "$@" 2>&1 | tee -a "$log"
    echo "=== end $tag rc=$? : $(date -u +%FT%TZ) ===" | tee -a "$log"
}

run baseline baseline
# k=24 cases, now exact (was sampled + buggy greedy descent)
run cyclic-n32-r8  sweep cyclic n=32 r=8  count=1000 seed=15
run rotxor-n32-r8  sweep rotxor n=32 r=8  count=1000 seed=25
# nonlin again for per-kind best lines
run nonlin-k8-r8   sweep nonlin k=8  r=8  count=200 seed=41
# product head-to-head: random cyclic at the product winners' (n,k)
run cyclic-n35-r27 sweep cyclic n=35 r=27 count=300 seed=51
run cyclic-n25-r21 sweep cyclic n=25 r=21 count=300 seed=52
# scale-up: best cyclic winners evaluated at n=64 (sampled dmin) + BCH/RS context
run scale-cyc-16r8  scale cyclic g=0x1d7   r=8  n=64
run scale-cyc-32r16 scale cyclic g=0x109b1 r=16 n=64
run scale-cyc-24r12 scale cyclic g=0x1343  r=12 n=64
echo "ALL DONE $(date -u +%FT%TZ)"
