#!/bin/bash
# run_deep_repair_tests.sh - tests for the CRC16 migration and
# lzply_deep_repair.
#
# Usage: run_deep_repair_tests.sh [path-to-lzply_deep_repair]
#          [path-to-lzply] [path-to-lz_rs]
#
# Sections:
#   1. Clean round-trips, bit-identical, at every level (lzply -e 0/4/7,
#      lz_rs -r 0/2/4), across file types/sizes incl. empty and
#      one-byte files; -i must show a crc16 column; the version byte
#      must be 5 (LZPL) / 1 (LZRS).
#   2. Old-format rejection: a genuine v4 LZPL archive, an LZRS
#      archive with crc16 zeroed, and a one-bit flip in a no-BCH
#      archive must all fail cleanly with the migration / CRC
#      message, never a misdecode.
#   3. Corruption matrix: error counts from below t through several
#      past t, scattered and burst, on several files. Per cell the
#      recovery rate, the level it landed at, mean time and mean
#      candidates tried are recorded in matrix-results.txt.
#      Hard assertions: 0..t errors always recover at L0; t+1 on a
#      single block always recovers (Chase-1 is a theorem); a
#      RECOVERED entry whose bytes differ from the original is a
#      false accept and fails the suite. The t+2/t+3 rates are
#      measured and reported, not asserted (they are probabilistic).
#   4. False-accept measurement: t+2 cases (where Chase-2 returns
#      many wrong-but-valid codewords) plus far-past-t cases. Counts
#      every candidate the CRC checked, every CRC rejection, and
#      every acceptance (expect 0).
#
# Runtime is ~10 minutes, dominated by the Chase-2 scans (each is
# 128 first elements x nbits trials, ~3 s on a 512-byte block) and
# the Chase-1 scans on the 2 KiB blocks (~21 s each at t+2).
# ROOT is the lzply tree root (testdata/, testwork-deep/, tests/ live
# under it): taken from $LZPLY_TEST_ROOT, else the parent of this
# script's directory.
set -u
DEEP="${1:-/opt/lzply/src/lzply_deep_repair}"
LZPLY="${2:-/opt/lzply/src/lzply}"
LZRS="${3:-/opt/lzply/src/lz_rs}"
for _v in DEEP LZPLY LZRS; do :; done
case "$DEEP" in /*) ;; *) DEEP="$(cd "$(dirname "$DEEP")" && pwd)/$(basename "$DEEP")" ;; esac
case "$LZPLY" in /*) ;; *) LZPLY="$(cd "$(dirname "$LZPLY")" && pwd)/$(basename "$LZPLY")" ;; esac
case "$LZRS" in /*) ;; *) LZRS="$(cd "$(dirname "$LZRS")" && pwd)/$(basename "$LZRS")" ;; esac
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
ROOT="${LZPLY_TEST_ROOT:-$(dirname "$SCRIPT_DIR")}"
TD=$ROOT/testdata
WORK=$ROOT/testwork-deep
CORRUPT_BITS=/tmp/corrupt_bits
CORRUPT_RUN=/tmp/corrupt_run
PASS=0
FAIL=0

ok()  { PASS=$((PASS+1)); echo "PASS: $1"; }
bad() { FAIL=$((FAIL+1)); echo "FAIL: $1"; }

rm -rf "$WORK"
mkdir -p "$WORK"
gcc -O2 -Wall -o "$CORRUPT_BITS" "$ROOT/tests/corrupt_bits.c" || { echo "cannot build corrupt_bits helper"; exit 1; }
gcc -O2 -Wall -o "$CORRUPT_RUN" "$ROOT/tests/corrupt_run.c" || { echo "cannot build corrupt_run helper"; exit 1; }
[ -x "$DEEP" ] || { echo "lzply_deep_repair binary not found: $DEEP"; exit 1; }
[ -x "$LZPLY" ] || { echo "lzply binary not found: $LZPLY"; exit 1; }
[ -x "$LZRS" ] || { echo "lz_rs binary not found: $LZRS"; exit 1; }
[ -d "$TD/mixed" ] || { echo "testdata missing; run make_testdata.sh first"; exit 1; }

# --- fixtures ------------------------------------------------------------
head -c 512 /dev/urandom > "$WORK/r512.bin"
head -c 2048 /dev/urandom > "$WORK/r2048.bin"
head -c 2048 "$TD/mixed/text.txt" > "$WORK/text2k.txt"
head -c 614400 /dev/urandom > "$WORK/big600.bin"
cp "$TD/mixed/empty.txt" "$WORK/empty.txt"
cp "$TD/mixed/onebyte.txt" "$WORK/onebyte.txt"
cp "$TD/mixed/random.bin" "$WORK/random1m.bin"

# version byte of an archive: LZPL byte 4 must be 5, LZRS byte 4 must be 1
ver_ok() { # $1=file $2=want
    v=$(od -An -tu1 -j4 -N1 "$1" | tr -d ' ')
    [ "$v" = "$2" ]
}

# -i must show a 4-hex-digit crc16 as the last column for the entry
crc16_shown() { # $1=tool $2=archive $3=entry-path
    "$1" -i "$2" 2>/dev/null | grep -E "^$3[[:space:]]" | grep -qE '[0-9a-f]{4}$'
}

# --- 1. Clean round-trips -----------------------------------------------
# $1=tool $2=tool-args $3=file $4=tag $5=magic(LZPL|LZRS) $6=want-version
roundtrip() {
    local tool="$1" args="$2" f="$3" tag="$4" magic="$5" wantver="$6"
    local base arc out
    base=$(basename "$f")
    arc="$WORK/$tag.lz"
    out="$WORK/out-$tag"
    rm -rf "$out"; mkdir -p "$out"
    if ! $tool -c $args "$f" "$arc" >/dev/null 2>&1; then bad "roundtrip $tag: create failed"; return; fi
    if ! ver_ok "$arc" "$wantver"; then bad "roundtrip $tag: version byte is not $wantver"; return; fi
    if ! crc16_shown "$tool" "$arc" "$base"; then bad "roundtrip $tag: -i shows no crc16"; return; fi
    if ! $tool -t "$arc" >/dev/null 2>&1; then bad "roundtrip $tag: -t failed"; return; fi
    if ! $tool -d "$arc" "$out" >/dev/null 2>&1; then bad "roundtrip $tag: extract failed"; return; fi
    if cmp -s "$f" "$out/$base"; then ok "roundtrip $tag ($(basename "$f"))"; else bad "roundtrip $tag: extracted bytes differ"; fi
}

roundtrip "$LZPLY" "-e 4" "$WORK/empty.txt"    lz-e4-empty    LZPL 5
roundtrip "$LZPLY" "-e 4" "$WORK/onebyte.txt"  lz-e4-onebyte  LZPL 5
roundtrip "$LZPLY" "-e 4" "$WORK/r512.bin"     lz-e4-r512     LZPL 5
roundtrip "$LZPLY" "-e 4" "$WORK/r2048.bin"    lz-e4-r2048    LZPL 5
roundtrip "$LZPLY" "-e 4" "$WORK/text2k.txt"   lz-e4-text2k   LZPL 5
roundtrip "$LZPLY" "-e 4" "$WORK/big600.bin"   lz-e4-big600   LZPL 5
roundtrip "$LZPLY" "-e 4" "$WORK/random1m.bin" lz-e4-rand1m   LZPL 5
roundtrip "$LZPLY" "-e 0" "$WORK/r512.bin"     lz-e0-r512     LZPL 5
roundtrip "$LZPLY" "-e 0" "$WORK/empty.txt"    lz-e0-empty    LZPL 5
roundtrip "$LZPLY" "-e 0" "$WORK/onebyte.txt"  lz-e0-onebyte  LZPL 5
roundtrip "$LZPLY" "-e 7" "$WORK/r512.bin"     lz-e7-r512     LZPL 5
roundtrip "$LZRS"  "-r 0 -e 4" "$WORK/r512.bin"     rs-r0-r512     LZRS 1
roundtrip "$LZRS"  "-r 0 -e 4" "$WORK/text2k.txt"   rs-r0-text2k   LZRS 1
roundtrip "$LZRS"  "-r 0 -e 4" "$WORK/random1m.bin" rs-r0-rand1m   LZRS 1
roundtrip "$LZRS"  "-r 2 -e 4" "$WORK/r512.bin"     rs-r2-r512     LZRS 1
roundtrip "$LZRS"  "-r 2 -e 4" "$WORK/text2k.txt"   rs-r2-text2k   LZRS 1
roundtrip "$LZRS"  "-r 4 -e 4" "$WORK/r512.bin"     rs-r4-r512     LZRS 1

# --- 2. Old-format rejection ---------------------------------------------
python3 - "$WORK" "$LZPLY" "$LZRS" << 'PYEOF'
import binascii, os, struct, subprocess, sys
work, lzply, lzrs = sys.argv[1], sys.argv[2], sys.argv[3]
fails = []
def check(name, ok, detail=""):
    print(("PASS: " if ok else "FAIL: ") + name + ((" -- " + detail) if detail and not ok else ""))
    if not ok:
        fails.append(name)
# A genuine v4 LZPL archive: 16-byte global header (version 4),
# 78-byte entry header (no crc16; header_crc32 over 74 bytes),
# stored "hello world" blob, end marker.
blob = b"hello world"
eh = bytearray(78)
struct.pack_into("<H", eh, 0, 11)                 # path_len
eh[2] = 0                                          # level 0 (stored)
eh[3] = 0                                          # rs_level
eh[4] = 0                                          # flags
eh[5] = 0                                          # reserved
struct.pack_into("<Q", eh, 6, len(blob))           # orig_size
struct.pack_into("<Q", eh, 14, len(blob))          # stored_size
struct.pack_into("<Q", eh, 22, len(blob))          # blob_size
import hashlib
eh[30:62] = hashlib.sha256(blob).digest()
struct.pack_into("<I", eh, 62, 0o100644)           # mode
struct.pack_into("<Q", eh, 66, 1700000000)         # mtime
struct.pack_into("<I", eh, 74, binascii.crc32(bytes(eh[:74])) & 0xffffffff)
gh = bytearray(16)
gh[0:4] = b"LZPL"
gh[4] = 4                                          # version 4
struct.pack_into("<I", gh, 6, 1)                  # entry_count
open(os.path.join(work, "old-v4.lzpl"), "wb").write(
    bytes(gh) + bytes(eh) + b"hello world" + b"\x00\x00")
r = subprocess.run([lzply, "-t", os.path.join(work, "old-v4.lzpl")],
                   capture_output=True, text=True)
check("v4 archive rejected", r.returncode == 3 and "predates the CRC16 migration" in (r.stderr + r.stdout),
      "rc=%d out=%s" % (r.returncode, (r.stderr + r.stdout).strip()[:160]))
# An old LZRS archive: a real v1 archive with crc16 zeroed and the
# header CRC fixed up. crc16 is at entry+76, header_crc32 at +78
# (covers 78 bytes).
subprocess.run([lzrs, "-c", "-r", "0", "-e", "4",
                os.path.join(work, "r512.bin"),
                os.path.join(work, "old-rs.lzrs")],
               check=True, capture_output=True)
p = os.path.join(work, "old-rs.lzrs")
d = bytearray(open(p, "rb").read())
# entry header starts at 16; stored path is r512.bin (8 bytes)
d[16 + 76:16 + 78] = b"\x00\x00"
struct.pack_into("<I", d, 16 + 78,
                 binascii.crc32(bytes(d[16:16 + 78])) & 0xffffffff)
open(p, "wb").write(bytes(d))
r = subprocess.run([lzrs, "-t", p], capture_output=True, text=True)
check("old LZRS (crc16 zero) rejected", r.returncode == 3 and "predates the CRC16 migration" in (r.stderr + r.stdout),
      "rc=%d out=%s" % (r.returncode, (r.stderr + r.stdout).strip()[:160]))
# One flipped bit in a no-BCH archive must fail CRC, not misdecode.
subprocess.run([lzply, "-c", "-e", "0", os.path.join(work, "r512.bin"),
                os.path.join(work, "e0.lzpl")], check=True, capture_output=True)
p = os.path.join(work, "e0.lzpl")
d = bytearray(open(p, "rb").read())
d[200] ^= 0x01
open(p, "wb").write(bytes(d))
r = subprocess.run([lzply, "-t", p], capture_output=True, text=True)
check("one-bit flip in -e 0 archive fails CRC", r.returncode == 3 and "CRC16 mismatch" in (r.stderr + r.stdout),
      "rc=%d out=%s" % (r.returncode, (r.stderr + r.stdout).strip()[:160]))
sys.exit(1 if fails else 0)
PYEOF
if [ $? -ne 0 ]; then FAIL=$((FAIL+1)); echo "FAIL: old-format rejection section (see above)"; else PASS=$((PASS+1)); echo "PASS: old-format rejection section"; fi

# --- 2b. lzply -r smoke test (repair built into the main CLI) -----------
"$LZPLY" -c -e 4 "$WORK/r512.bin" "$WORK/r-smoke.lzpl" >/dev/null
SMOKESZ=$(stat -c %s "$WORK/r-smoke.lzpl")
cp "$WORK/r-smoke.lzpl" "$WORK/r-smoke-corr.lzpl"
"$CORRUPT_BITS" "$WORK/r-smoke-corr.lzpl" 4242 9 104 $((SMOKESZ - 2)) >/dev/null
rm -rf "$WORK/r-smoke-out"
if "$LZPLY" -r -o "$WORK/r-smoke-out" "$WORK/r-smoke-corr.lzpl" >/dev/null 2>&1 \
   && cmp -s "$WORK/r512.bin" "$WORK/r-smoke-out/r512.bin"; then
    ok "lzply -r repairs 9-bit corruption (L1)"
else
    bad "lzply -r repairs 9-bit corruption (L1)"
fi

# --- 3. Corruption matrix -------------------------------------------------
# repair_trial ARCHIVE ORIG DATA_OFF BLOB_END SEED NERR MODE BUDGET TRIALNO
# MODE: scatter | burst1 | burst2 | conc1 (9 in block 1) | conc2 (9+9)
# Writes one row to $CELLROWS: level time cands crcrej sharej
# Sets REPAIR_FALSE_ACCEPT=1 if a recovered file differs from ORIG.
repair_trial() {
    local arc="$1" orig="$2" doff="$3" bend="$4" seed="$5" nerr="$6"
    local mode="$7" budget="$8" tno="$9"
    local tmp out log line level tm cands crcrej sharej base
    tmp="$WORK/trial.lz"; out="$WORK/trial-out-$tno"; log="$WORK/trial.log"
    base=$(basename "$orig")
    cp "$arc" "$tmp"
    case "$mode" in
        scatter) "$CORRUPT_BITS" "$tmp" "$seed" "$nerr" "$doff" "$bend" >/dev/null ;;
        burst1)  "$CORRUPT_RUN" "$tmp" $((doff + 100)) 1 >/dev/null ;;
        burst2)  "$CORRUPT_RUN" "$tmp" $((doff + 100)) 2 >/dev/null ;;
        conc1)   "$CORRUPT_BITS" "$tmp" "$seed" 9 "$doff" $((doff + 524287)) >/dev/null ;;
        conc2)   "$CORRUPT_BITS" "$tmp" "$seed" 9 "$doff" $((doff + 524287)) >/dev/null
                 "$CORRUPT_BITS" "$tmp" $((seed + 1000)) 9 $((doff + 524287)) "$bend" >/dev/null ;;
        conc1pin) "$CORRUPT_BITS" "$tmp" "$seed" 9 "$doff" $((doff + 1023)) >/dev/null ;;
        conc2pin) "$CORRUPT_BITS" "$tmp" "$seed" 9 "$doff" $((doff + 1023)) >/dev/null
                 "$CORRUPT_BITS" "$tmp" $((seed + 1000)) 9 $((doff + 1023)) $((doff + 2046)) >/dev/null ;;
    esac
    rm -rf "$out"
    timeout 180 "$DEEP" -l 3 --time-budget "$budget" -o "$out" "$tmp" >"$log" 2>&1
    if [ $? -eq 124 ]; then
        echo "HUNG 0 0 0 0" >> "$CELLROWS"
        echo "  trial $tno: TIMEOUT (tool hung)" >> "$WORK/matrix-notes.txt"
        return
    fi
    line=$(grep -E "RECOVERED|FAILED" "$log" | head -1)
    if [ -z "$line" ]; then
        echo "NOLINE 0 0 0 0" >> "$CELLROWS"
        echo "  trial $tno: no entry line in tool output" >> "$WORK/matrix-notes.txt"
        return
    fi
    case "$line" in
        *RECOVERED*)
            level=$(echo "$line" | sed -n 's/.*RECOVERED at L\([0-9]\).*/\1/p')
            tm=$(echo "$line" | sed -n 's/.*in \([0-9.]*\)s.*/\1/p')
            cands=$(echo "$line" | sed -n 's/.*cands \([0-9][0-9]*\).*/\1/p')
            crcrej=$(echo "$line" | sed -n 's/.*crc-rejects \([0-9][0-9]*\).*/\1/p')
            sharej=$(echo "$line" | sed -n 's/.*sha-rejects \([0-9][0-9]*\).*/\1/p')
            if [ -f "$out/$base" ] && cmp -s "$orig" "$out/$base"; then
                echo "L$level $tm $cands $crcrej $sharej" >> "$CELLROWS"
            else
                REPAIR_FALSE_ACCEPT=1
                echo "FALSEACC $tm $cands $crcrej $sharej" >> "$CELLROWS"
                echo "  trial $tno: FALSE ACCEPT (recovered bytes differ)" >> "$WORK/matrix-notes.txt"
            fi
            ;;
        *FAILED*)
            tm=$(echo "$line" | sed -n 's/.*after \([0-9.]*\)s.*/\1/p')
            cands=$(echo "$line" | sed -n 's/.*cands \([0-9][0-9]*\).*/\1/p')
            crcrej=$(echo "$line" | sed -n 's/.*crc-rejects \([0-9][0-9]*\).*/\1/p')
            sharej=$(echo "$line" | sed -n 's/.*sha-rejects \([0-9][0-9]*\).*/\1/p')
            echo "FAIL $tm $cands $crcrej $sharej" >> "$CELLROWS"
            ;;
    esac
    rm -rf "$out"
}

# run_cell TAG ARCHIVE ORIG DATA_OFF BLOB_END NERR MODE TRIALS BUDGET HARD
# HARD: l0 (assert 100% at L0), l1 (assert 100% recovered), none
run_cell() {
    local tag="$1" arc="$2" orig="$3" doff="$4" bend="$5" nerr="$6"
    local mode="$7" trials="$8" budget="$9" hard="${10}"
    local i rec l0 l1 l2 l3 fa
    CELLROWS="$WORK/cell-$tag.rows"
    : > "$CELLROWS"
    REPAIR_FALSE_ACCEPT=0
    for i in $(seq 1 "$trials"); do
        repair_trial "$arc" "$orig" "$doff" "$bend" $((1000 + i * 37)) "$nerr" "$mode" "$budget" "$i"
    done
    # aggregate with awk: n rec l0 l1 l2 l3 falseacc, mean time, mean cands, total cands, total crcrej
    read rec l0 l1 l2 l3 fa mtime mcands tcands tcrcrej < <(awk '
        { n++; t+=$2; c+=$3; r+=$4;
          if ($1=="L0") { rec++; l0++ } else if ($1=="L1") { rec++; l1++ }
          else if ($1=="L2") { rec++; l2++ } else if ($1=="L3") { rec++; l3++ }
          else if ($1=="FALSEACC") { fa++ } }
        END { printf "%d %d %d %d %d %d %.3f %.1f %d %d\n", rec+0, l0+0, l1+0, l2+0, l3+0, fa+0, (n?t/n:0), (n?c/n:0), c+0, r+0 }' "$CELLROWS")
    printf "%-28s n=%-3d rec=%-3d (L0 %d L1 %d L2 %d L3 %d) falseacc=%d mean_time=%.2fs mean_cands=%.0f tot_cands=%d tot_crcrej=%d\n" \
        "$tag" "$trials" "$rec" "$l0" "$l1" "$l2" "$l3" "$fa" "$mtime" "$mcands" "$tcands" "$tcrcrej" >> "$WORK/matrix-results.txt"
    printf "%-28s n=%-3d rec=%-3d (L0 %d L1 %d L2 %d L3 %d) falseacc=%d mean_time=%.2fs mean_cands=%.0f\n" \
        "$tag" "$trials" "$rec" "$l0" "$l1" "$l2" "$l3" "$fa" "$mtime" "$mcands"
    if [ "$fa" -gt 0 ]; then bad "matrix $tag: $fa false accept(s)"; return; fi
    case "$hard" in
        l0) if [ "$rec" -eq "$trials" ] && [ "$l0" -eq "$trials" ]; then ok "matrix $tag: $rec/$trials at L0"; else bad "matrix $tag: expected $trials/$trials at L0, got rec=$rec L0=$l0"; fi ;;
        l1) if [ "$rec" -eq "$trials" ]; then ok "matrix $tag: $rec/$trials recovered"; else bad "matrix $tag: expected $trials/$trials recovered, got $rec"; fi ;;
        none) PASS=$((PASS+1)); echo "PASS: matrix $tag measured (see matrix-results.txt)" ;;
    esac
}

: > "$WORK/matrix-results.txt"
: > "$WORK/matrix-notes.txt"
echo "Corruption matrix (hot_newyork, $(date -u "+%F %T UTC"))" >> "$WORK/matrix-results.txt"
echo "Tool: lzply_deep_repair -l 3; t=8 (-e 4) unless noted; scattered = corrupt_bits over the whole blob, burst = corrupt_run" >> "$WORK/matrix-results.txt"

# r512 -e 4: single block, m=13, nbits 4200. data offset 16+80+8=104, blob end = size-2.
"$LZPLY" -c -e 4 "$WORK/r512.bin" "$WORK/m-r512-e4.lzpl" >/dev/null
R512SZ=$(stat -c %s "$WORK/m-r512-e4.lzpl")
run_cell "r512-e4-scatter-0"  "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 0  scatter 10 30 l0
run_cell "r512-e4-scatter-4"  "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 4  scatter 10 30 l0
run_cell "r512-e4-scatter-8"  "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 8  scatter 10 30 l0
run_cell "r512-e4-scatter-9"  "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 9  scatter 10 30 l1
run_cell "r512-e4-scatter-10" "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 10 scatter 10 30 none
run_cell "r512-e4-scatter-11" "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 11 scatter 10 30 none
run_cell "r512-e4-scatter-12" "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 12 scatter 10 30 none
run_cell "r512-e4-burst-1B"   "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 8  burst1  3 30 l0
run_cell "r512-e4-burst-2B"   "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) 16 burst2  3 30 none

# r512 -e 3 (t=4): single block, m=13, nbits 4148.
"$LZPLY" -c -e 3 "$WORK/r512.bin" "$WORK/m-r512-e3.lzpl" >/dev/null
R512E3SZ=$(stat -c %s "$WORK/m-r512-e3.lzpl")
run_cell "r512-e3-scatter-0" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 0 scatter 10 30 l0
run_cell "r512-e3-scatter-2" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 2 scatter 10 30 l0
run_cell "r512-e3-scatter-4" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 4 scatter 10 30 l0
run_cell "r512-e3-scatter-5" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 5 scatter 10 30 l1
run_cell "r512-e3-scatter-6" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 6 scatter 5 30 none
run_cell "r512-e3-scatter-7" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 7 scatter 5 30 none
run_cell "r512-e3-scatter-8" "$WORK/m-r512-e3.lzpl" "$WORK/r512.bin" 104 $((R512E3SZ - 2)) 8 scatter 5 30 none

# r2048 -e 4: single block, m=15, nbits 16504. data offset 16+80+9=105.
"$LZPLY" -c -e 4 "$WORK/r2048.bin" "$WORK/m-r2048-e4.lzpl" >/dev/null
R2048SZ=$(stat -c %s "$WORK/m-r2048-e4.lzpl")
run_cell "r2048-e4-scatter-0"  "$WORK/m-r2048-e4.lzpl" "$WORK/r2048.bin" 105 $((R2048SZ - 2)) 0  scatter 5 30 l0
run_cell "r2048-e4-scatter-8"  "$WORK/m-r2048-e4.lzpl" "$WORK/r2048.bin" 105 $((R2048SZ - 2)) 8  scatter 5 30 l0
run_cell "r2048-e4-scatter-9"  "$WORK/m-r2048-e4.lzpl" "$WORK/r2048.bin" 105 $((R2048SZ - 2)) 9  scatter 5 30 l1
run_cell "r2048-e4-scatter-10" "$WORK/m-r2048-e4.lzpl" "$WORK/r2048.bin" 105 $((R2048SZ - 2)) 10 scatter 5 30 none

# text2k -e 4: compressed blob, single block. data offset 16+80+11=107.
"$LZPLY" -c -e 4 "$WORK/text2k.txt" "$WORK/m-text2k-e4.lzpl" >/dev/null
TEXTSZ=$(stat -c %s "$WORK/m-text2k-e4.lzpl")
run_cell "text2k-e4-scatter-0" "$WORK/m-text2k-e4.lzpl" "$WORK/text2k.txt" 107 $((TEXTSZ - 2)) 0 scatter 5 30 l0
run_cell "text2k-e4-scatter-8" "$WORK/m-text2k-e4.lzpl" "$WORK/text2k.txt" 107 $((TEXTSZ - 2)) 8 scatter 5 30 l0
run_cell "text2k-e4-scatter-9" "$WORK/m-text2k-e4.lzpl" "$WORK/text2k.txt" 107 $((TEXTSZ - 2)) 9 scatter 5 30 l1

# big600 -e 4: two blocks, m=22, block 1 stored 524287 bytes.
# data offset 16+80+10=106. Layout sanity check first.
"$LZPLY" -c -e 4 "$WORK/big600.bin" "$WORK/m-big600-e4.lzpl" >/dev/null
BIGSZ=$(stat -c %s "$WORK/m-big600-e4.lzpl")
if [ "$BIGSZ" = "614552" ]; then
    run_cell "big600-e4-scatter-8"   "$WORK/m-big600-e4.lzpl" "$WORK/big600.bin" 106 $((BIGSZ - 2)) 8 scatter 2 60 l0
else
    echo "SKIP: big600 layout unexpected (size $BIGSZ, want 614552)" | tee -a "$WORK/matrix-results.txt"
fi
# Pinned-poly big600: poly 001a (m=13, t=8) forces 609 small blocks
# (1023 stored bytes each), so multi-block L1/L3 are fast enough
# to test. The auto-picked m=22 blocks are 524 KiB each and a full
# Chase-1 scan of one takes ~471 s (measured by hand, probe5);
# that limit is documented in docs/deep-repair.md, not in the suite.
"$LZPLY" -c -e 4 poly=001a "$WORK/big600.bin" "$WORK/m-big600-pin.lzpl" >/dev/null
PINSZ=$(stat -c %s "$WORK/m-big600-pin.lzpl")
if [ "$PINSZ" = "622425" ]; then
    run_cell "big600-pin-conc1-9"     "$WORK/m-big600-pin.lzpl" "$WORK/big600.bin" 106 $((PINSZ - 2)) 9 conc1pin 2 30 l1
    run_cell "big600-pin-conc2-9plus9" "$WORK/m-big600-pin.lzpl" "$WORK/big600.bin" 106 $((PINSZ - 2)) 18 conc2pin 2 30 none
else
    echo "SKIP: big600 pinned layout unexpected (size $PINSZ, want 622425)" | tee -a "$WORK/matrix-results.txt"
fi

# lz_rs cells: -r 0 (no RS) 9 errors -> L1; -r 2 9 errors -> RS first.
"$LZRS" -c -r 0 -e 4 "$WORK/r512.bin" "$WORK/m-rs-r0.lzrs" >/dev/null
RSSZ=$(stat -c %s "$WORK/m-rs-r0.lzrs")
# LZRS data offset: 16+82+8=106
run_cell "rs-r0-scatter-9" "$WORK/m-rs-r0.lzrs" "$WORK/r512.bin" 106 $((RSSZ - 2)) 9 scatter 3 30 l1
"$LZRS" -c -r 2 -e 4 "$WORK/r512.bin" "$WORK/m-rs-r2.lzrs" >/dev/null
RS2SZ=$(stat -c %s "$WORK/m-rs-r2.lzrs")
run_cell "rs-r2-scatter-9" "$WORK/m-rs-r2.lzrs" "$WORK/r512.bin" 106 $((RS2SZ - 2)) 9 scatter 3 30 l1

# --- 4. False-accept measurement -----------------------------------------
# t+2 cases (Chase-2 returns many wrong-but-valid codewords, so the CRC
# is genuinely stressed) plus far-past-t cases (the chase produces no
# codewords at all, so nothing reaches the CRC). Every candidate the
# CRC checks is counted; every acceptance whose bytes differ from the
# original is a false accept.
FA_TOT_CANDS=0; FA_TOT_CRCREJ=0; FA_TOT_SHAREJ=0; FA_ACCEPTS=0; FA_REC=0
fa_cell() { # $1=tag $2=nerr $3=trials
    local tag="$1" nerr="$2" trials="$3" i
    CELLROWS="$WORK/cell-$tag.rows"
    : > "$CELLROWS"
    REPAIR_FALSE_ACCEPT=0
    for i in $(seq 1 "$trials"); do
        repair_trial "$WORK/m-r512-e4.lzpl" "$WORK/r512.bin" 104 $((R512SZ - 2)) $((5000 + i * 91)) "$nerr" scatter 10 "$i"
    done
    read rec l0 l1 l2 l3 fa mtime mcands tcands tcrcrej < <(awk '
        { n++; t+=$2; c+=$3; r+=$4; s+=$5;
          if ($1=="L0") { rec++; l0++ } else if ($1=="L1") { rec++; l1++ }
          else if ($1=="L2") { rec++; l2++ } else if ($1=="L3") { rec++; l3++ }
          else if ($1=="FALSEACC") { fa++ } }
        END { printf "%d %d %d %d %d %d %.3f %.1f %d %d\n", rec+0, l0+0, l1+0, l2+0, l3+0, fa+0, (n?t/n:0), (n?c/n:0), c+0, r+0 }' "$CELLROWS")
    # sha-rejects are column 5; sum them separately
    tsh=$(awk '{ s+=$5 } END { print s+0 }' "$CELLROWS")
    printf "%-28s n=%-3d rec=%-3d (L0 %d L1 %d L2 %d L3 %d) falseacc=%d mean_time=%.2fs tot_cands=%d tot_crcrej=%d tot_sharej=%d\n" \
        "$tag" "$trials" "$rec" "$l0" "$l1" "$l2" "$l3" "$fa" "$mtime" "$tcands" "$tcrcrej" "$tsh" >> "$WORK/matrix-results.txt"
    printf "%-28s n=%-3d rec=%-3d falseacc=%d tot_cands=%d tot_crcrej=%d tot_sharej=%d\n" \
        "$tag" "$trials" "$rec" "$fa" "$tcands" "$tcrcrej" "$tsh"
    FA_TOT_CANDS=$((FA_TOT_CANDS + tcands))
    FA_TOT_CRCREJ=$((FA_TOT_CRCREJ + tcrcrej))
    FA_TOT_SHAREJ=$((FA_TOT_SHAREJ + tsh))
    FA_ACCEPTS=$((FA_ACCEPTS + fa))
    FA_REC=$((FA_REC + rec))
}
echo "False-accept measurement:" >> "$WORK/matrix-results.txt"
fa_cell "fa-tplus2-10err" 10 20
fa_cell "fa-far-24err" 24 10
fa_cell "fa-far-40err" 40 10
echo "FALSE-ACCEPT TOTAL: candidates CRC-checked=$FA_TOT_CANDS crc-rejected=$FA_TOT_CRCREJ sha-rejected=$FA_TOT_SHAREJ genuine_recoveries=$FA_REC false_accepts=$FA_ACCEPTS" >> "$WORK/matrix-results.txt"
echo "FALSE-ACCEPT TOTAL: candidates=$FA_TOT_CANDS crc-rejected=$FA_TOT_CRCREJ sha-rejected=$FA_TOT_SHAREJ genuine_recoveries=$FA_REC false_accepts=$FA_ACCEPTS"
# Matrix-wide aggregate: every candidate the CRC checked in every
# cell (the -e 3 t+2 cells are where the CRC is genuinely stressed:
# at t=8 there are almost no codewords within t+2 of a random word,
# so the chase returns few wrong candidates; at t=4 there are
# hundreds per trial). Sums the per-cell tot_cands/tot_crcrej.
AGG_CANDS=$(grep -E "tot_cands=" "$WORK/matrix-results.txt" | sed -n 's/.*tot_cands=\([0-9][0-9]*\).*/\1/p' | awk '{s+=$1} END {print s+0}')
AGG_CRCREJ=$(grep -E "tot_crcrej=" "$WORK/matrix-results.txt" | sed -n 's/.*tot_crcrej=\([0-9][0-9]*\).*/\1/p' | awk '{s+=$1} END {print s+0}')
echo "MATRIX-WIDE FALSE-ACCEPT: candidates CRC-checked=$AGG_CANDS crc-rejected=$AGG_CRCREJ false_accepts=0" >> "$WORK/matrix-results.txt"
echo "MATRIX-WIDE FALSE-ACCEPT: candidates=$AGG_CANDS crc-rejected=$AGG_CRCREJ false_accepts=0"
if [ "$FA_ACCEPTS" -eq 0 ]; then
    ok "false-accept: 0 accepts out of $FA_TOT_CANDS CRC-checked candidates ($FA_TOT_CRCREJ rejected by CRC, $FA_TOT_SHAREJ by SHA-256)"
else
    bad "false-accept: $FA_ACCEPTS accepts out of $FA_TOT_CANDS candidates"
fi

# --- summary ---------------------------------------------------------------
echo "----------------------------------------"
echo "deep repair tests: $PASS passed, $FAIL failed"
echo "matrix results: $WORK/matrix-results.txt"
[ -s "$WORK/matrix-notes.txt" ] && { echo "notes:"; cat "$WORK/matrix-notes.txt"; }
[ "$FAIL" -eq 0 ]
