#!/bin/bash
# run_lzcsv_tests.sh - test suite for lzcsv (standalone CSV compressor).
# Usage: run_lzcsv_tests.sh [path-to-lzcsv]
# Follows the repo's test conventions (PASS/FAIL counters, ok/bad).
# The corpus tests run only when the fftdict corpus is present
# (/root/fftdict-shared/corpus2); otherwise they are skipped, and the
# synthetic round-trips (generated here) still run. The oracle check
# runs only when the Python COLT1 prototype is present.
set -u
LZCSV="${1:-./lzcsv}"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$SCRIPT_DIR")"
WORK="$ROOT/testwork-lzcsv"
CORPUS="/root/fftdict-shared/corpus2"
HELD="/root/hot-qwen/lzcsv-heldout"
PY="/root/hot-qwen/cycle1/transpose.py"
PASS=0
FAIL=0
SKIP=0

ok()   { PASS=$((PASS+1)); echo "PASS: $1"; }
bad()  { FAIL=$((FAIL+1)); echo "FAIL: $1"; }
skip() { SKIP=$((SKIP+1)); echo "SKIP: $1"; }

rm -rf "$WORK"
mkdir -p "$WORK"
[ -x "$LZCSV" ] || { echo "lzcsv binary not found: $LZCSV"; exit 1; }

# --- 1. selftest + help ---------------------------------------------
if "$LZCSV" selftest > "$WORK/selftest.log" 2>&1; then ok "selftest"; else bad "selftest"; cat "$WORK/selftest.log"; fi
if "$LZCSV" --help > "$WORK/help.log" 2>&1; then ok "--help"; else bad "--help"; fi

# --- 2. synthetic round-trips (generated here, always run) -----------
printf 'a,b,c\n1,2,3\n4,5,6\n' > "$WORK/synth1.csv"
printf 'name,age,city\r\nann,34,oslo\r\nbob,29,bergen\r\n' > "$WORK/synth-crlf.csv"
printf 'a,b,c\n1,2\n3,4,5,6,7\n8\n' > "$WORK/synth-ragged.csv"
printf 'id,note\n1,"hello, world"\n2,"say ""hi"""\n3,plain "quoted" text\n' > "$WORK/synth-quotes.csv"
printf 'x,y\n1,2\n3,4' > "$WORK/synth-noeol.csv"
printf 'col1,col2,col3\n' > "$WORK/synth-header.csv"
: > "$WORK/synth-empty.csv"
for f in "$WORK"/synth*.csv; do
    n="$(basename "$f")"
    if "$LZCSV" c -f "$f" "$WORK/$n.lzcsv" > /dev/null 2>&1 && \
       "$LZCSV" d -f "$WORK/$n.lzcsv" "$WORK/$n.rt.csv" > /dev/null 2>&1 && \
       cmp -s "$f" "$WORK/$n.rt.csv"; then
        ok "round-trip $n"
    else
        bad "round-trip $n"
    fi
done
# in-memory test subcommand over the synthetic set
if "$LZCSV" test "$WORK"/synth*.csv > "$WORK/test.log" 2>&1; then ok "lzcsv test (synthetic)"; else bad "lzcsv test (synthetic)"; cat "$WORK/test.log"; fi

# --- 3. corpus round-trips (only where the corpus exists) ------------
if [ -d "$CORPUS" ]; then
    n=0; ok_n=0
    for f in "$CORPUS"/*.csv; do
        n=$((n+1))
        b="$(basename "$f")"
        if "$LZCSV" c -f "$f" "$WORK/$b.lzcsv" > /dev/null 2>&1 && \
           "$LZCSV" d -f "$WORK/$b.lzcsv" "$WORK/$b.rt.csv" > /dev/null 2>&1 && \
           cmp -s "$f" "$WORK/$b.rt.csv"; then
            ok_n=$((ok_n+1))
        else
            bad "corpus round-trip $b"
        fi
    done
    [ "$ok_n" = "$n" ] && ok "corpus round-trips $ok_n/$n"
else
    skip "corpus round-trips (no $CORPUS)"
fi

# --- 4. held-out round-trips (only where the set exists) --------------
if [ -d "$HELD" ]; then
    n=0; ok_n=0
    for f in "$HELD"/*.csv; do
        b="$(basename "$f")"
        [ "$b" = "embedded-nl.csv" ] && continue
        n=$((n+1))
        if "$LZCSV" c -f "$f" "$WORK/h-$b.lzcsv" > /dev/null 2>&1 && \
           "$LZCSV" d -f "$WORK/h-$b.lzcsv" "$WORK/h-$b.rt.csv" > /dev/null 2>&1 && \
           cmp -s "$f" "$WORK/h-$b.rt.csv"; then
            ok_n=$((ok_n+1))
        else
            bad "held-out round-trip $b"
        fi
    done
    [ "$ok_n" = "$n" ] && ok "held-out round-trips $ok_n/$n"
else
    skip "held-out round-trips (no $HELD)"
fi

# --- 5. oracle: COLT1 output byte-identical to the Python prototype --
if [ -f "$PY" ] && [ -d "$CORPUS" ]; then
    n=0; ok_n=0
    for f in "$CORPUS"/*.csv; do
        n=$((n+1))
        b="$(basename "$f")"
        python3 "$PY" enc "$f" "$WORK/$b.py.colt" 2>/dev/null
        "$LZCSV" raw-enc -f "$f" "$WORK/$b.c.colt" 2>/dev/null
        if cmp -s "$WORK/$b.py.colt" "$WORK/$b.c.colt"; then
            ok_n=$((ok_n+1))
        else
            bad "oracle raw-enc $b"
        fi
        # cross-decode both ways
        "$LZCSV" raw-dec -f "$WORK/$b.py.colt" "$WORK/$b.c-dec.csv" 2>/dev/null
        python3 "$PY" dec "$WORK/$b.c.colt" "$WORK/$b.py-dec.csv" 2>/dev/null
        cmp -s "$WORK/$b.c-dec.csv" "$f" || bad "C raw-dec of Python .colt $b"
        cmp -s "$WORK/$b.py-dec.csv" "$f" || bad "Python dec of C .colt $b"
    done
    [ "$ok_n" = "$n" ] && ok "oracle raw-enc byte-identical $ok_n/$n"
else
    skip "oracle check (no prototype or no corpus)"
fi

# --- 6. clean rejections ----------------------------------------------
printf 'id,note\n1,"first line\nsecond line"\n2,plain\n' > "$WORK/embedded.csv"
if "$LZCSV" c "$WORK/embedded.csv" "$WORK/embedded.lzcsv" > /dev/null 2>&1; then
    bad "embedded-newline input must be rejected"
else
    ok "embedded-newline input rejected cleanly"
fi
# truncated input
if [ -f "$WORK/synth1.csv.lzcsv" ]; then
    head -c 20 "$WORK/synth1.csv.lzcsv" > "$WORK/trunc.lzcsv"
    if "$LZCSV" d "$WORK/trunc.lzcsv" "$WORK/trunc.csv" > /dev/null 2>&1; then
        bad "truncated input must fail"
    else
        ok "truncated input fails cleanly"
    fi
    printf 'NOTLZCSV' > "$WORK/badmagic.lzcsv"
    cat "$WORK/synth1.csv.lzcsv" >> "$WORK/badmagic.lzcsv"
    if "$LZCSV" d "$WORK/badmagic.lzcsv" "$WORK/bm.csv" > /dev/null 2>&1; then
        bad "bad-magic input must fail"
    else
        ok "bad-magic input fails cleanly"
    fi
fi
# info works
if "$LZCSV" info "$WORK/synth1.csv.lzcsv" > /dev/null 2>&1; then ok "info"; else bad "info"; fi

echo "lzcsv tests: $PASS passed, $FAIL failed, $SKIP skipped"
[ "$FAIL" = 0 ]
