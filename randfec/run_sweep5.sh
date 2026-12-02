#!/bin/bash
# run_sweep5.sh - stage 5 (redo): random search AT n=64 with lowmsg d_min.
set -u
cd "$(dirname "$0")"
BIN=./randfec
LOGDIR=results
mkdir -p "$LOGDIR"

run() { # run <tag> <args...>
    local tag="$1"; shift
    local log="$LOGDIR/sweep5-${tag}.log"
    echo "=== $tag : $(date -u +%FT%TZ) ===" | tee -a "$log"
    "$BIN" "$@" 2>&1 | tee -a "$log"
    echo "=== end $tag rc=$? : $(date -u +%FT%TZ) ===" | tee -a "$log"
}

run cyclic-n64-r16 sweep cyclic n=64 r=16 count=200 seed=61 lowmsg=1
run cyclic-n64-r8  sweep cyclic n=64 r=8  count=100 seed=62 lowmsg=1
echo "ALL DONE $(date -u +%FT%TZ)"
