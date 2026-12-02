#!/bin/bash
# run_rs_tests.sh - test suite for lz_rs (LZRS v1: lzply + Reed-Solomon).
# Usage: run_rs_tests.sh [path-to-lz_rs]
# Requires: testdata built by make_testdata.sh, corrupt helpers compiled.
# ROOT is the lzply tree root (testdata/, testwork-rs/, tests/ live under
# it): taken from $LZPLY_TEST_ROOT, else the parent of the directory
# holding this script.
set -u
LZ_RS="${1:-/opt/lzply/src/lz_rs}"
case "$LZ_RS" in
    /*) ;;
    *) LZ_RS="$(cd "$(dirname "$LZ_RS")" && pwd)/$(basename "$LZ_RS")" ;;
esac
LZPLY="$(dirname "$LZ_RS")/lzply"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="${LZPLY_TEST_ROOT:-$(dirname "$SCRIPT_DIR")}"
TD=$ROOT/testdata
WORK=$ROOT/testwork-rs
CORRUPT=/tmp/corrupt
CORRUPT_BITS=/tmp/corrupt_bits
CORRUPT_RUN=/tmp/corrupt_run
PASS=0
FAIL=0

ok()  { PASS=$((PASS+1)); echo "PASS: $1"; }
bad() { FAIL=$((FAIL+1)); echo "FAIL: $1"; }

rm -rf "$WORK"
mkdir -p "$WORK"
gcc -O2 -Wall -o "$CORRUPT" "$ROOT/tests/corrupt.c" || { echo "cannot build corrupt helper"; exit 1; }
gcc -O2 -Wall -o "$CORRUPT_BITS" "$ROOT/tests/corrupt_bits.c" || { echo "cannot build corrupt_bits helper"; exit 1; }
gcc -O2 -Wall -o "$CORRUPT_RUN" "$ROOT/tests/corrupt_run.c" || { echo "cannot build corrupt_run helper"; exit 1; }
[ -x "$LZ_RS" ] || { echo "lz_rs binary not found: $LZ_RS"; exit 1; }
[ -d "$TD/mixed" ] || { echo "testdata missing; run make_testdata.sh first"; exit 1; }

# data_range <archive> <path_len>: prints "start end" for the stored
# bytes of the (only) file entry of a single-file archive.
# Layout: 16-byte global header + 82-byte entry header + path.
data_range() {
    local size start end
    size=$(stat -c %s "$1")
    start=$((16 + 82 + $2))
    end=$((size - 2))
    echo "$start $end"
}

# --- 1. Round-trips at every -r level ---------------------------------
for R in 0 1 2 3 4; do
    rm -rf "$WORK/out"
    "$LZ_RS" -c -r "$R" "$TD/mixed" "$WORK/mixed-r$R.lzrs" >/dev/null 2>&1 &&
    "$LZ_RS" -d "$WORK/mixed-r$R.lzrs" "$WORK/out" >/dev/null 2>&1 &&
    diff -r "$TD/mixed" "$WORK/out/mixed" >/dev/null 2>&1 &&
        ok "level -r $R roundtrip" || bad "level -r $R roundtrip"
done

# --- 2. ECC variations, determinism, modes ----------------------------
rm -rf "$WORK/out"
"$LZ_RS" -c -r 4 -e 0 "$TD/mixed" "$WORK/e0-r4.lzrs" >/dev/null 2>&1 &&
"$LZ_RS" -d "$WORK/e0-r4.lzrs" "$WORK/out" >/dev/null 2>&1 &&
diff -r "$TD/mixed" "$WORK/out/mixed" >/dev/null 2>&1 &&
    ok "-e 0 -r 4 roundtrip (RS only)" || bad "-e 0 -r 4 roundtrip (RS only)"

rm -rf "$WORK/out"
"$LZ_RS" -c -r 4 -e 7 "$TD/mixed" "$WORK/e7-r4.lzrs" >/dev/null 2>&1 &&
"$LZ_RS" -d "$WORK/e7-r4.lzrs" "$WORK/out" >/dev/null 2>&1 &&
diff -r "$TD/mixed" "$WORK/out/mixed" >/dev/null 2>&1 &&
    ok "-e 7 -r 4 roundtrip (max BCH + max RS)" || bad "-e 7 -r 4 roundtrip (max BCH + max RS)"

rm -rf "$WORK/out"
"$LZ_RS" -c -r 4 -0 "$TD/mixed" "$WORK/store-r4.lzrs" >/dev/null 2>&1 &&
"$LZ_RS" -d "$WORK/store-r4.lzrs" "$WORK/out" >/dev/null 2>&1 &&
diff -r "$TD/mixed" "$WORK/out/mixed" >/dev/null 2>&1 &&
    ok "-0 -r 4 roundtrip (stored uncompressed)" || bad "-0 -r 4 roundtrip (stored uncompressed)"

"$LZ_RS" -c -r 4 "$TD/mixed" "$WORK/det1.lzrs" >/dev/null 2>&1
"$LZ_RS" -c -r 4 "$TD/mixed" "$WORK/det2.lzrs" >/dev/null 2>&1
cmp -s "$WORK/det1.lzrs" "$WORK/det2.lzrs" &&
    ok "determinism -r 4 (identical archives)" || bad "determinism -r 4 (identical archives)"

"$LZ_RS" -c -r2 "$TD/mixed/text.txt" "$WORK/attached.lzrs" >/dev/null 2>&1 &&
"$LZ_RS" -t "$WORK/attached.lzrs" >/dev/null 2>&1 &&
    ok "attached form -r2" || bad "attached form -r2"

"$LZ_RS" -c --rs-level 3 "$TD/mixed/text.txt" "$WORK/longopt.lzrs" >/dev/null 2>&1 &&
"$LZ_RS" -t "$WORK/longopt.lzrs" >/dev/null 2>&1 &&
    ok "long form --rs-level 3" || bad "long form --rs-level 3"

"$LZ_RS" -c -r 5 "$TD/mixed/text.txt" "$WORK/bad-r.lzrs" >/dev/null 2>&1
if [ $? = 1 ]; then ok "-r 5 rejected (exit 1)"; else bad "-r 5 rejected (exit 1)"; fi

"$LZ_RS" -l "$WORK/mixed-r2.lzrs" | grep -q "text.txt" &&
    ok "-l lists entries" || bad "-l lists entries"
"$LZ_RS" -tr "$WORK/mixed-r2.lzrs" | grep -q "text.txt" &&
    ok "-tr prints tree" || bad "-tr prints tree"
"$LZ_RS" -i "$WORK/mixed-r2.lzrs" | grep -q "BCH 001a r2" &&
    ok "-i shows BCH poly + RS level" || bad "-i shows BCH poly + RS level"

rm -rf "$WORK/sel-out"
"$LZ_RS" -d -y "$WORK/mixed-r2.lzrs" "$WORK/sel-out" "mixed/text.txt" >/dev/null 2>&1
if [ -f "$WORK/sel-out/mixed/text.txt" ] && [ ! -f "$WORK/sel-out/mixed/source.c" ]; then
    ok "-d with selector extracts only that entry"
else
    bad "-d with selector extracts only that entry"
fi

"$LZ_RS" -c -r 4 "$TD/mixed/empty.txt" "$WORK/empty.lzrs" >/dev/null 2>&1
rm -rf "$WORK/eout"
"$LZ_RS" -d -y "$WORK/empty.lzrs" "$WORK/eout" >/dev/null 2>&1
if [ -f "$WORK/eout/empty.txt" ] && [ ! -s "$WORK/eout/empty.txt" ]; then
    ok "empty file at -r 4"
else
    bad "empty file at -r 4"
fi

"$LZ_RS" -c -r 4 "$TD/mixed/onebyte.txt" "$WORK/one.lzrs" >/dev/null 2>&1
rm -rf "$WORK/oout"
"$LZ_RS" -d -y "$WORK/one.lzrs" "$WORK/oout" >/dev/null 2>&1
cmp -s "$TD/mixed/onebyte.txt" "$WORK/oout/onebyte.txt" &&
    ok "one-byte file at -r 4" || bad "one-byte file at -r 4"

# --- 3. Append ---------------------------------------------------------
"$LZ_RS" -c -r 2 "$TD/mixed/text.txt" "$WORK/app.lzrs" >/dev/null 2>&1
"$LZ_RS" -a "$WORK/app.lzrs" "$TD/mixed/source.c" >/dev/null 2>&1
"$LZ_RS" -t "$WORK/app.lzrs" >/dev/null 2>&1 &&
    ok "-a appends and archive tests clean" || bad "-a appends and archive tests clean"
"$LZ_RS" -a "$WORK/app.lzrs" "$TD/mixed/text.txt" >/dev/null 2>&1
N=$("$LZ_RS" -l "$WORK/app.lzrs" | grep -c "text.txt")
if [ "$N" = 1 ]; then ok "-a duplicate replaces (one entry per path)"; else bad "-a duplicate replaces (one entry per path)"; fi
rm -rf "$WORK/app-out"
"$LZ_RS" -d -y "$WORK/app.lzrs" "$WORK/app-out" >/dev/null 2>&1
cmp -s "$TD/mixed/text.txt" "$WORK/app-out/text.txt" &&
cmp -s "$TD/mixed/source.c" "$WORK/app-out/source.c" &&
    ok "appended archive extracts bit-identical" || bad "appended archive extracts bit-identical"

# --- 4. -r 0 equivalence with lzply ------------------------------------
# With no RS parity, the stored bytes must be exactly the lzply -e 0
# bytes (same lzip blob, same BCH layer): only the headers differ.
if [ -x "$LZPLY" ]; then
    "$LZPLY" -c -6 -e 0 "$TD/mixed/text.txt" "$WORK/lp.lzply" >/dev/null 2>&1
    "$LZ_RS" -c -6 -e 0 -r 0 "$TD/mixed/text.txt" "$WORK/rs0.lzrs" >/dev/null 2>&1
    LSZ=$(($(stat -c %s "$WORK/lp.lzply") - 104 - 2))
    RSZ=$(($(stat -c %s "$WORK/rs0.lzrs") - 106 - 2))
    dd if="$WORK/lp.lzply" bs=1 skip=104 count="$LSZ" of="$WORK/lp.bin" 2>/dev/null
    dd if="$WORK/rs0.lzrs" bs=1 skip=106 count="$RSZ" of="$WORK/rs.bin" 2>/dev/null
    if [ "$LSZ" = "$RSZ" ] && cmp -s "$WORK/lp.bin" "$WORK/rs.bin"; then
        ok "-r 0 stored bytes equal lzply -e 0"
    else
        bad "-r 0 stored bytes equal lzply -e 0"
    fi
else
    echo "SKIP: lzply binary not found, -r 0 equivalence not checked"
fi

# --- 5. Corruption recovery matrix -------------------------------------
# random.bin: 1 MiB of random data, stored uncompressed, thousands of
# RS blocks. t = 4 * R correctable symbol errors per block.
for R in 1 2 3 4; do
    T=$((4 * R))
    "$LZ_RS" -c -r "$R" "$TD/mixed/random.bin" "$WORK/rand-r$R.lzrs" >/dev/null 2>&1
    set -- $(data_range "$WORK/rand-r$R.lzrs" 10)
    DS=$1
    DE=$2

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT" "$WORK/c.lzrs" 42 "$T" "$DS" "$DE" >/dev/null
    rm -rf "$WORK/cout"
    if "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1; then
        "$LZ_RS" -d -y "$WORK/c.lzrs" "$WORK/cout" >/dev/null 2>&1
        cmp -s "$TD/mixed/random.bin" "$WORK/cout/random.bin" &&
            ok "-r $R: $T scattered byte errors recovered" ||
            bad "-r $R: $T scattered byte errors recovered"
    else
        bad "-r $R: $T scattered byte errors recovered"
    fi

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT" "$WORK/c.lzrs" 7 "$T" "$DS" $((DS + 255)) >/dev/null
    if "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1; then
        ok "-r $R: $T byte errors in one block recovered"
    else
        bad "-r $R: $T byte errors in one block recovered"
    fi

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT_RUN" "$WORK/c.lzrs" "$DS" "$T" >/dev/null
    if "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1; then
        ok "-r $R: burst of $T bytes recovered"
    else
        bad "-r $R: burst of $T bytes recovered"
    fi

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT_RUN" "$WORK/c.lzrs" $((DS + 255 - T)) $((2 * T)) >/dev/null
    if "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1; then
        ok "-r $R: burst of $((2 * T)) bytes over a block boundary recovered"
    else
        bad "-r $R: burst of $((2 * T)) bytes over a block boundary recovered"
    fi

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT" "$WORK/c.lzrs" 11 $((T + 1)) "$DS" $((DS + 255)) >/dev/null
    "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1
    RC=$?
    if [ "$RC" = 3 ]; then
        ok "-r $R: $((T + 1)) byte errors in one block fail (exit 3)"
    else
        bad "-r $R: $((T + 1)) byte errors in one block fail (exit 3, got $RC)"
    fi

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT_RUN" "$WORK/c.lzrs" "$DS" $((T + 1)) >/dev/null
    "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1
    RC=$?
    if [ "$RC" = 3 ]; then
        ok "-r $R: burst of $((T + 1)) bytes fails (exit 3)"
    else
        bad "-r $R: burst of $((T + 1)) bytes fails (exit 3, got $RC)"
    fi

    cp "$WORK/rand-r$R.lzrs" "$WORK/c.lzrs"
    "$CORRUPT_BITS" "$WORK/c.lzrs" 99 8 "$DS" "$DE" >/dev/null
    if "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1; then
        ok "-r $R: 8 scattered bit errors recovered"
    else
        bad "-r $R: 8 scattered bit errors recovered"
    fi

    if "$LZ_RS" -i "$WORK/c.lzrs" >/dev/null 2>&1; then
        ok "-r $R: -i works on corrupted data"
    else
        bad "-r $R: -i works on corrupted data"
    fi
done

# --- 6. RS-only matrix (-e 0): RS alone recovers t, fails at t+1 ------
"$LZ_RS" -c -e 0 -r 2 "$TD/mixed/random.bin" "$WORK/rand-e0.lzrs" >/dev/null 2>&1
set -- $(data_range "$WORK/rand-e0.lzrs" 10)
DS=$1
DE=$2
cp "$WORK/rand-e0.lzrs" "$WORK/c.lzrs"
"$CORRUPT" "$WORK/c.lzrs" 5 8 "$DS" "$DE" >/dev/null
if "$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1; then
    ok "-e 0 -r 2: 8 scattered byte errors recovered (RS only)"
else
    bad "-e 0 -r 2: 8 scattered byte errors recovered (RS only)"
fi
cp "$WORK/rand-e0.lzrs" "$WORK/c.lzrs"
"$CORRUPT" "$WORK/c.lzrs" 6 9 "$DS" $((DS + 255)) >/dev/null
"$LZ_RS" -t "$WORK/c.lzrs" >/dev/null 2>&1
RC=$?
if [ "$RC" = 3 ]; then
    ok "-e 0 -r 2: 9 byte errors in one block fail (exit 3)"
else
    bad "-e 0 -r 2: 9 byte errors in one block fail (exit 3, got $RC)"
fi

# --- 7. Format rejection and truncation --------------------------------
"$LZ_RS" -c -r 2 "$TD/mixed/text.txt" "$WORK/x.lzrs" >/dev/null 2>&1
if [ -x "$LZPLY" ]; then
    if "$LZPLY" -t "$WORK/x.lzrs" >/dev/null 2>&1; then
        bad "lzply rejects .lzrs archives"
    else
        ok "lzply rejects .lzrs archives"
    fi
    "$LZPLY" -c -e 0 "$TD/mixed/text.txt" "$WORK/y.lzply" >/dev/null 2>&1
    if "$LZ_RS" -t "$WORK/y.lzply" >/dev/null 2>&1; then
        bad "lz_rs rejects .lzply archives"
    else
        ok "lz_rs rejects .lzply archives"
    fi
else
    echo "SKIP: lzply binary not found, format rejection not checked"
fi

SZ=$(stat -c %s "$WORK/x.lzrs")
dd if="$WORK/x.lzrs" bs=1 count=$((SZ - 100)) of="$WORK/trunc.lzrs" 2>/dev/null
if "$LZ_RS" -t "$WORK/trunc.lzrs" >/dev/null 2>&1; then
    bad "truncated archive fails"
else
    ok "truncated archive fails"
fi

# CRC16 (v5 migration): -i shows a crc16 column, and an archive with
# crc16 zeroed (pre-migration) is rejected cleanly.
"$LZ_RS" -i "$WORK/x.lzrs" 2>/dev/null | grep -qE '[0-9a-f]{4}$' &&
    ok "-i shows a crc16 column" || bad "-i shows a crc16 column"
if command -v python3 >/dev/null 2>&1; then
    cp "$WORK/x.lzrs" "$WORK/oldcrc.lzrs"
    python3 - "$WORK/oldcrc.lzrs" << 'PYEOF'
import binascii, struct, sys
p = sys.argv[1]
d = bytearray(open(p, "rb").read())
d[16 + 76:16 + 78] = b"\x00\x00"
struct.pack_into("<I", d, 16 + 78, binascii.crc32(bytes(d[16:16 + 78])) & 0xffffffff)
open(p, "wb").write(bytes(d))
PYEOF
    if "$LZ_RS" -t "$WORK/oldcrc.lzrs" 2>&1 | grep -q "predates the CRC16 migration"; then
        ok "old LZRS (crc16 zero) is rejected with the migration message"
    else
        bad "old LZRS (crc16 zero) must be rejected with the migration message"
    fi
else
    echo "SKIP: python3 not found, old-CRC16 rejection not checked"
fi

# --- 8. Benchmarks ------------------------------------------------------
echo "--- benchmarks: testdata/mixed, 13 entries ---"
printf "%-4s %12s %10s %10s\n" "r" "archive" "compress" "extract"
for R in 0 1 2 3 4; do
    S=$(date +%s%N)
    "$LZ_RS" -c -r "$R" "$TD/mixed" "$WORK/bench-r$R.lzrs" >/dev/null 2>&1
    E=$(date +%s%N)
    C_MS=$(((E - S) / 1000000))
    SZ=$(stat -c %s "$WORK/bench-r$R.lzrs")
    rm -rf "$WORK/bench-out"
    S=$(date +%s%N)
    "$LZ_RS" -d -y "$WORK/bench-r$R.lzrs" "$WORK/bench-out" >/dev/null 2>&1
    E=$(date +%s%N)
    D_MS=$(((E - S) / 1000000))
    printf "%-4s %12s %10s %10s\n" "r$R" "$SZ" "${C_MS}ms" "${D_MS}ms"
done

echo "run_rs_tests: $PASS passed, $FAIL failed"
if [ "$FAIL" = 0 ]; then exit 0; else exit 1; fi
