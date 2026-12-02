#!/bin/bash
# run_sweep.sh - staged search driver for randfec (stage 1: small blocks).
# Runs on hot_newyork only. Appends timestamped logs under results/.
# Usage: bash run_sweep.sh [stage]   (default: all stages 0-4)
set -u
cd "$(dirname "$0")"
BIN=./randfec
LOGDIR=results
mkdir -p "$LOGDIR"
STAMP=$(date -u +%Y%m%d-%H%M%S)
STAGE=${1:-all}

run() { # run <tag> <args...>
    local tag="$1"; shift
    local log="$LOGDIR/sweep1-${tag}.log"
    echo "=== $tag : $(date -u +%FT%TZ) ===" | tee -a "$log"
    "$BIN" "$@" 2>&1 | tee -a "$log"
    echo "=== end $tag rc=$? : $(date -u +%FT%TZ) ===" | tee -a "$log"
}

if [ "$STAGE" = all ] || [ "$STAGE" = 0 ]; then
    run baseline baseline
fi
if [ "$STAGE" = all ] || [ "$STAGE" = 1 ]; then
    # cyclic (random CRC): small blocks, exact d_min
    run cyclic-n16-r4  sweep cyclic n=16 r=4  count=2000 seed=11
    run cyclic-n16-r8  sweep cyclic n=16 r=8  count=2000 seed=12
    run cyclic-n24-r8  sweep cyclic n=24 r=8  count=2000 seed=13
    run cyclic-n24-r12 sweep cyclic n=24 r=12 count=2000 seed=14
    run cyclic-n32-r8  sweep cyclic n=32 r=8  count=1000 seed=15
    run cyclic-n32-r16 sweep cyclic n=32 r=16 count=1000 seed=16
fi
if [ "$STAGE" = all ] || [ "$STAGE" = 2 ]; then
    # rotxor CRC variants
    run rotxor-n16-r4  sweep rotxor n=16 r=4  count=2000 seed=21
    run rotxor-n16-r8  sweep rotxor n=16 r=8  count=2000 seed=22
    run rotxor-n24-r8  sweep rotxor n=24 r=8  count=2000 seed=23
    run rotxor-n24-r12 sweep rotxor n=24 r=12 count=2000 seed=24
    run rotxor-n32-r8  sweep rotxor n=32 r=8  count=1000 seed=25
    run rotxor-n32-r16 sweep rotxor n=32 r=16 count=1000 seed=26
fi
if [ "$STAGE" = all ] || [ "$STAGE" = 3 ]; then
    # 2D/3D product codes (higher-dimensional interleaving)
    run product sweep product samples=10 seed=31
fi
if [ "$STAGE" = all ] || [ "$STAGE" = 4 ]; then
    # nonlinear hybrids (pairwise distance + decode test)
    run nonlin-k8-r8   sweep nonlin k=8  r=8  count=200 seed=41
    run nonlin-k10-r10 sweep nonlin k=10 r=10 count=100 seed=42
fi
echo "ALL DONE $(date -u +%FT%TZ)"
