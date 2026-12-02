#!/bin/sh
# Benchmarks for the integrated winners vs plain lzply at b27b345.
# Runs on hot_newyork in the integrated checkout. The lzply core is
# untouched by the integration (binaries md5-identical to pristine
# b27b345), so the lzply numbers below ARE the plain-b27b345 numbers.
# Each timed measurement is best-of-3; sizes are exact.
# Output: stdout + results file $OUT.
set -u
ROOT=$PWD
W=$ROOT/testwork-bench
OUT=$W/bench-results.txt
mkdir -p "$W"
: > "$OUT"
say() { printf '%s\n' "$*" | tee -a "$OUT"; }
# t3 <label> <cmd...>: best-of-3 wall seconds
t3() {
    label=$1; shift
    best=""
    for i in 1 2 3; do
        s=$(date +%s.%N)
        "$@" >/dev/null 2>&1
        e=$(date +%s.%N)
        d=$(awk -v s="$s" -v e="$e" 'BEGIN{printf "%.3f", e-s}')
        if [ -z "$best" ] || [ "$(awk -v a="$d" -v b="$best" 'BEGIN{print (a<b)?1:0}')" = 1 ]; then best=$d; fi
    done
    say "$label best-of-3: ${best}s"
    echo "$best"
}
say "== benchmark run $(date -u +%Y-%m-%dT%H:%M:%SZ) hot_newyork $(nproc) cores load: $(uptime | sed 's/.*average: //')"
say "== data set =="
# mixed set: repo docs (text) + repo C sources (code) + system binaries
mkdir -p "$W/mixed"
# Varied content only: repetition compresses to ~nothing under lzip.
find "$ROOT" -type f \( -name "*.md" -o -name "*.c" -o -name "*.h" -o -name "*.sh" -o -name "*.py" -o -name "*.txt" \) -not -path "$ROOT/testwork*" -not -path "$ROOT/.git/*" -not -path "$ROOT/testdata/*" -print0 2>/dev/null | sort -z | xargs -0 cat > "$W/mixed/text.txt"
find "$ROOT" -type f \( -name "*.c" -o -name "*.h" \) -not -path "$ROOT/testwork*" -not -path "$ROOT/.git/*" -print0 2>/dev/null | sort -z | xargs -0 cat > "$W/mixed/code.c"
cp /bin/ls /bin/cat /usr/bin/lzip "$W/mixed/" 2>/dev/null
head -c 1048576 /dev/urandom > "$W/rand1m.bin"
ls -l "$W/mixed" | tee -a "$OUT"
say "mixed dir bytes: $(du -sb "$W/mixed" | cut -f1); rand1m: 1048576"
lzip -6 -c "$W/mixed/text.txt" > "$W/text.lz"
lzip -6 -c "$W/mixed/code.c" > "$W/code.lz"
cat "$W/text.lz" "$W/code.lz" > "$W/mixed.lz"
say "lzip -6 blobs: text.lz $(stat -c%s "$W/text.lz"), code.lz $(stat -c%s "$W/code.lz"), mixed.lz $(stat -c%s "$W/mixed.lz")"

say ""
say "== plain lzply at b27b345 (integrated binary, md5 = pristine) =="
"$ROOT/lzply" -c -y -6 "$W/mixed" "$W/mixed.lzply" >/dev/null 2>&1
say "lzply -c -6 mixed: $(stat -c%s "$W/mixed.lzply") bytes"
t3 "lzply -c -6 mixed" "$ROOT/lzply" -c -y -6 "$W/mixed" "$W/mixed.lzply" > /dev/null
mkdir -p "$W/mixed-out"
t3 "lzply -d mixed" "$ROOT/lzply" -d -y "$W/mixed.lzply" "$W/mixed-out" > /dev/null
"$ROOT/lzply" -c -y -6 -e 0 "$W/mixed" "$W/mixed-e0.lzply" >/dev/null 2>&1
say "lzply -c -6 -e 0 mixed: $(stat -c%s "$W/mixed-e0.lzply") bytes (no BCH)"
"$ROOT/lzply" -c -y -6 "$W/rand1m.bin" "$W/rand.lzply" >/dev/null 2>&1
say "lzply -c -6 rand1m: $(stat -c%s "$W/rand.lzply") bytes (stored, level 0 expected)"
t3 "lzply -c -6 rand1m" "$ROOT/lzply" -c -y -6 "$W/rand1m.bin" "$W/rand.lzply" > /dev/null
t3 "lzply -d rand1m" "$ROOT/lzply" -d -y "$W/rand.lzply" "$W/rand-out" > /dev/null

say ""
say "== exp bench --speed, 64 KiB windows, mixed.lz blob =="
for c in bch-t32 bch1k-t32 intlv-d64-bch1k-t32 ldpc-r90; do
    "$ROOT/exp/bench" --codec "$c" --blob "$W/mixed.lz" --size 65536 --speed --out "$W/speed-$c.csv" 2>&1 | sed 's/^/  /' | tee -a "$OUT"
done
say "CSV (codec,corpus,win,trials,mode,param,success,rescued,rate,enc_MBps,dec_MBps,rss_kb,ovh_pct):"
cat "$W"/speed-*.csv | tee -a "$OUT"

say ""
say "== exp bench: recovery on the mixed blob (20 trials) =="
"$ROOT/exp/bench" --codec intlv-d64-bch1k-t32 --blob "$W/mixed.lz" --size 65536 --trials 20 --burst 256,1 --out "$W/mixed-intlv-burst.csv" 2>&1 | sed 's/^/  /' | tee -a "$OUT"
"$ROOT/exp/bench" --codec bch1k-t32 --blob "$W/mixed.lz" --size 65536 --trials 20 --ber 1e-3 --out "$W/mixed-bch1k-ber.csv" 2>&1 | sed 's/^/  /' | tee -a "$OUT"
"$ROOT/exp/bench" --codec ldpc-r90 --blob "$W/mixed.lz" --size 65536 --trials 10 --ber 1e-3 --out "$W/mixed-ldpc-ber.csv" 2>&1 | sed 's/^/  /' | tee -a "$OUT"

say ""
say "== dict transform vs plain lzip -6 (sizes, bytes) =="
for f in text code; do
    if [ "$f" = text ]; then SRC="$W/mixed/text.txt"; else SRC="$W/mixed/code.c"; fi
    lzip -6 -c "$SRC" > "$W/$f.plain.lz"
    "$ROOT/experiments/dict" c "$SRC" "$W/$f.dict" && lzip -6 -k -f "$W/$f.dict"
    say "$f: plain lzip6 $(stat -c%s "$W/$f.plain.lz") vs dict+lzip6 $(stat -c%s "$W/$f.dict.lz")"
done

say ""
say "== rANS order-0 (infrastructure context) =="
"$ROOT/experiments/rans_tool" c "$W/mixed/text.txt" "$W/text.rans"
say "text: plain $(stat -c%s "$W/mixed/text.txt") -> rANS order-0 $(stat -c%s "$W/text.rans")"
t3 "rans_tool c text" "$ROOT/experiments/rans_tool" c "$W/mixed/text.txt" "$W/text.rans" > /dev/null
t3 "rans_tool d text" "$ROOT/experiments/rans_tool" d "$W/text.rans" "$W/text.rans.out" > /dev/null
say "== done =="
