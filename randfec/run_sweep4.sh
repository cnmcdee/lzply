#!/bin/bash
# run_sweep4.sh - stage 4: search AT n=64 (lowmsg mode) + BCH/CRC baselines
# at n=64 + nonlin r=16 pairwise distribution (decode test off).
set -u
cd "$(dirname "$0")"
BIN=./randfec
LOGDIR=results
mkdir -p "$LOGDIR"

run() { # run <tag> <args...>
    local tag="$1"; shift
    local log="$LOGDIR/sweep4-${tag}.log"
    echo "=== $tag : $(date -u +%FT%TZ) ===" | tee -a "$log"
    "$BIN" "$@" 2>&1 | tee -a "$log"
    echo "=== end $tag rc=$? : $(date -u +%FT%TZ) ===" | tee -a "$log"
}

# baselines at n=64, exact bracket
run verify-bch-m8t2-64 verify cyclic g=0x1cbe3 r=16 n=64 W=6 tmax=4
run verify-bch-m7t2-64 verify cyclic g=0x68ed  r=14 n=64 W=6 tmax=4
run verify-crc16-64   verify cyclic g=0x11021 r=16 n=64 W=6 tmax=4
# random search AT n=64 (lowmsg dmin: exact when <= 6)
run cyclic-n64-r16 sweep cyclic n=64 r=16 count=200 seed=61 lowmsg=1
run cyclic-n64-r8  sweep cyclic n=64 r=8  count=100 seed=62 lowmsg=1
# nonlin at k=8 r=16, pairwise dmin only (decode test off: fast)
run nonlin-k8-r16 sweep nonlin k=8 r=16 count=200 seed=43 decode=0
echo "ALL DONE $(date -u +%FT%TZ)"
