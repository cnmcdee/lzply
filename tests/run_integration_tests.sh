#!/bin/sh
# tests/run_integration_tests.sh - smoke tests for the integrated experiment
# winners on current main (LZPL v5). Fast by design: small trial counts,
# 64 KiB windows. The full matrices live in exp/run_matrix.sh and
# experiments/bench.py and are NOT re-run here.
#
# Assumes CWD is the repo root and the main binaries are already built
# (make test invokes this after building them). Exit nonzero on any
# failure. Work dir: ./testwork-int (git-ignored).
set -u

ROOT=$PWD
W=$ROOT/testwork-int
FAIL=0

say()  { printf '%s\n' "int-test: $*"; }
pass() { say "PASS $1"; }
fail() { say "FAIL $1"; FAIL=1; }

# rate_of <csv> -> success rate, field 9 of the bench CSV
rate_of() { awk -F, 'NR==1{print $9}' "$1"; }
# rate_ok <csv> <min> <desc>: rate >= min
rate_ok() {
    r=$(rate_of "$1")
    ok=$(awk -v r="$r" -v m="$2" 'BEGIN{print (r+0 >= m+0) ? 1 : 0}')
    if [ "$ok" = 1 ]; then pass "$3 (rate=$r)"; else fail "$3 (rate=$r, want >= $2)"; fi
}

rm -rf "$W"; mkdir -p "$W"

# ---- build the integrated winners (max cores) ----
say "building exp bench + experiments tools"
make -C "$ROOT/exp" -j8 bench ldpc_diag pass2_diag >/dev/null 2>"$W/build-exp.log" \
    || { fail "exp build (see $W/build-exp.log)"; cat "$W/build-exp.log"; exit 1; }
make -C "$ROOT" bch.o >/dev/null 2>&1
make -C "$ROOT/experiments" -j8 rans_tool dict bchcheck >/dev/null 2>"$W/build-experiments.log" \
    || { fail "experiments build (see $W/build-experiments.log)"; cat "$W/build-experiments.log"; exit 1; }
pass "exp + experiments build"

# ---- corpora: text + code, lzip -6 blobs (what lzply protects) ----
# Corpora must be genuinely varied: repetition compresses to ~nothing
# under lzip (docs x12 still gave a 30 KiB blob). Use every text file
# in the tree for text, every C file for code.
find "$ROOT" -type f \( -name "*.md" -o -name "*.c" -o -name "*.h" -o -name "*.sh" -o -name "*.py" -o -name "*.txt" \) -not -path "$ROOT/testwork*" -not -path "$ROOT/.git/*" -not -path "$ROOT/testdata/*" -print0 2>/dev/null | sort -z | xargs -0 cat > "$W/text.txt"
find "$ROOT" -type f \( -name "*.c" -o -name "*.h" \) -not -path "$ROOT/testwork*" -not -path "$ROOT/.git/*" -print0 2>/dev/null | sort -z | xargs -0 cat > "$W/code.txt"
lzip -6 -c "$W/text.txt" > "$W/text.lz"
lzip -6 -c "$W/code.txt" > "$W/code.lz"
for b in text.lz code.lz; do
    sz=$(stat -c%s "$W/$b")
    [ "$sz" -gt 70000 ] || { fail "blob $b too small ($sz bytes)"; exit 1; }
done
pass "corpora built (text.lz + code.lz > 64 KiB)"

BENCH="$ROOT/exp/bench --blob $W/text.lz --size 65536 --seed 1234"

# ---- clean round-trips: every integrated ECC codec ----
for c in bch1k-t32 intlv-d64-bch1k-t32 ldpc-r90; do
    $BENCH --codec "$c" --clean --trials 5 --out "$W/clean-$c.csv" 2>/dev/null
    rate_ok "$W/clean-$c.csv" 1.0 "clean round-trip $c"
done

# ---- winner 1: interleaving d64 survives a 256-byte burst ----
$BENCH --codec intlv-d64-bch1k-t32 --burst 256,1 --trials 20 --out "$W/intlv-burst.csv" 2>/dev/null
rate_ok "$W/intlv-burst.csv" 0.95 "intlv-d64-bch1k-t32 burst 256 B"
# same burst kills uninterleaved small-block BCH (control: expect 0)
$BENCH --codec bch1k-t32 --burst 256,1 --trials 20 --out "$W/bch1k-burst.csv" 2>/dev/null
r=$(rate_of "$W/bch1k-burst.csv")
[ "$(awk -v r="$r" 'BEGIN{print (r+0 <= 0.05) ? 1 : 0}')" = 1 ] \
    && pass "control: bch1k-t32 burst 256 B rate=$r (expected ~0)" \
    || fail "control: bch1k-t32 burst 256 B rate=$r (expected ~0)"

# ---- winner 2: small-block BCH 1 KiB survives BER 1e-3 ----
$BENCH --codec bch1k-t32 --ber 1e-3 --trials 20 --out "$W/bch1k-ber.csv" 2>/dev/null
rate_ok "$W/bch1k-ber.csv" 0.95 "bch1k-t32 BER 1e-3"
# as-shipped BCH does not (control: expect ~0 at 1e-3)
$BENCH --codec bch-t32 --ber 1e-3 --trials 20 --out "$W/bch-ber.csv" 2>/dev/null
r=$(rate_of "$W/bch-ber.csv")
[ "$(awk -v r="$r" 'BEGIN{print (r+0 <= 0.05) ? 1 : 0}')" = 1 ] \
    && pass "control: bch-t32 BER 1e-3 rate=$r (expected ~0)" \
    || fail "control: bch-t32 BER 1e-3 rate=$r (expected ~0)"

# ---- winner 3: LDPC r90 survives BER 1e-3 (and 3e-3 at 10 trials) ----
$BENCH --codec ldpc-r90 --ber 1e-3 --trials 10 --out "$W/ldpc-ber.csv" 2>/dev/null
rate_ok "$W/ldpc-ber.csv" 0.9 "ldpc-r90 BER 1e-3"
# speed mode also proves the round-trip path for the two slow codecs
$BENCH --codec intlv-d64-bch1k-t32 --speed --out "$W/intlv-speed.csv" 2>/dev/null \
    && pass "intlv-d64-bch1k-t32 speed-mode round-trip" || fail "intlv-d64-bch1k-t32 speed mode"
$BENCH --codec ldpc-r90 --speed --out "$W/ldpc-speed.csv" 2>/dev/null \
    && pass "ldpc-r90 speed-mode round-trip" || fail "ldpc-r90 speed mode"
# ldpc_diag single-block sweep runs
"$ROOT/exp/ldpc_diag" r90 40 50 >/dev/null 2>&1 \
    && pass "ldpc_diag r90 sweep" || fail "ldpc_diag r90 sweep"

# ---- rANS core: order-0 round-trip ----
"$ROOT/experiments/rans_tool" c "$W/text.txt" "$W/text.rans" \
    && "$ROOT/experiments/rans_tool" d "$W/text.rans" "$W/text.out" \
    && cmp -s "$W/text.txt" "$W/text.out" \
    && pass "rANS order-0 round-trip" || fail "rANS order-0 round-trip"

# ---- winner 4: dictionary transform, code-only opt-in ----
"$ROOT/experiments/dict" c "$W/code.txt" "$W/code.dict" \
    && lzip -6 -k -f "$W/code.dict" \
    && lzip -dc "$W/code.dict.lz" > "$W/code.dict2" \
    && "$ROOT/experiments/dict" d "$W/code.dict2" "$W/code.out" \
    && cmp -s "$W/code.txt" "$W/code.out" \
    && pass "dict+lzip round-trip (code)" || fail "dict+lzip round-trip (code)"
lzip -6 -c "$W/code.txt" > "$W/code.plain.lz"
sz_d=$(stat -c%s "$W/code.dict.lz"); sz_p=$(stat -c%s "$W/code.plain.lz")
say "dict+lzip6 code: $sz_d bytes vs plain lzip6: $sz_p bytes"
# text must NOT win with dict (the measured result: +0.5% worse) -- record only
"$ROOT/experiments/dict" c "$W/text.txt" "$W/text.dict" \
    && lzip -6 -k -f "$W/text.dict" \
    && lzip -6 -c "$W/text.txt" > "$W/text.plain.lz"
say "dict+lzip6 text: $(stat -c%s "$W/text.dict.lz") bytes vs plain lzip6: $(stat -c%s "$W/text.plain.lz") bytes (dict expected worse on text)"

# ---- bchcheck: end-to-end BCH over a real lzip blob ----
"$ROOT/experiments/bchcheck" "$W/code.lz" 8 1234 "$W/code.rec" \
    && cmp -s "$W/code.lz" "$W/code.rec" \
    && pass "bchcheck 8 flips recovered" || fail "bchcheck 8 flips"
if "$ROOT/experiments/bchcheck" "$W/code.lz" 32 1234 "$W/code.rec32" 2>/dev/null; then
    fail "bchcheck 32 flips unexpectedly recovered (t=8 must fail)"
else
    pass "bchcheck 32 flips fails as expected (beyond t=8)"
fi

# ---- current main end-to-end: LZPL v5 archive round-trip ----
mkdir -p "$W/v5out"
(cd "$W" \
    && "$ROOT/lzply" -c text.txt v5.lzply >/dev/null 2>&1 \
    && "$ROOT/lzply" -a v5.lzply code.txt >/dev/null 2>&1 \
    && (cd v5out && "$ROOT/lzply" -d -y ../v5.lzply >/dev/null 2>&1) \
    && cmp -s text.txt v5out/text.txt \
    && cmp -s code.txt v5out/code.txt) \
    && pass "LZPL v5 archive round-trip (integrated tree)" \
    || fail "LZPL v5 archive round-trip"

if [ "$FAIL" != 0 ]; then say "INTEGRATION TESTS FAILED (work in $W)"; exit 1; fi
say "ALL INTEGRATION TESTS PASSED"
exit 0
