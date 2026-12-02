#!/bin/bash
# run_sweep3.sh - stage 3: verify scale-up winners exactly (lowmsg + certify),
# plus a fair Fletcher-16 check (k=8, r=16, full bytes).
set -u
cd "$(dirname "$0")"
BIN=./randfec
LOGDIR=results
mkdir -p "$LOGDIR"

run() { # run <tag> <args...>
    local tag="$1"; shift
    local log="$LOGDIR/sweep3-${tag}.log"
    echo "=== $tag : $(date -u +%FT%TZ) ===" | tee -a "$log"
    "$BIN" "$@" 2>&1 | tee -a "$log"
    echo "=== end $tag rc=$? : $(date -u +%FT%TZ) ===" | tee -a "$log"
}

# scale winners at n=64: exact bracket via lowmsg (W=6) + syndrome certify (t<=4)
run verify-64r8   verify cyclic g=0x1d7   r=8  n=64 W=6 tmax=4
run verify-64r12  verify cyclic g=0x1343  r=12 n=64 W=6 tmax=4
run verify-64r16  verify cyclic g=0x109b1 r=16 n=64 W=6 tmax=4
# sanity: n=32 winner must verify as dmin=7 (lowmsg finds 7, t=3 passes, t=4 fails)
run verify-32r16  verify cyclic g=0x109b1 r=16 n=32 W=6 tmax=4
# fair Fletcher check: k=8 r=16 (full 16-bit Fletcher, not the nibble-truncated r=8 form)
run nonlin-k8-r16 sweep nonlin k=8 r=16 count=1 seed=43
echo "ALL DONE $(date -u +%FT%TZ)"
