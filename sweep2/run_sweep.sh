#!/bin/bash
# Chase-1 extended benchmark sweep #2 — hot_house (parrot), RTX 3080 Ti
# Branch experiments/cuda-chase @ 368644a. Read-only benchmarking; no commits/pushes.
# CUDA on all patterns; CPU on 5 spread across nerr values.
# NOTE: nerr 7/8 cannot run the Chase scan: t=8 standard decode corrects
# them, so the harness control check fails by design. Valid nerr: 9-12.
set -u
cd /root/cuda-chase/lzply || exit 1
mkdir -p sweep2
SUM=sweep2/summary.csv
echo "seed,nerr,impl,suspects,trials,split_pass,codewords,candidates,time_s,rate_trials_s,hash,original,match" > "$SUM"

run_one() { # $1=impl(cpu|cuda) $2=seed $3=nerr
  local impl="$1" seed="$2" nerr="$3"
  local bin="./chase_bench_cpu" flag="--cpu"
  [ "$impl" = "cuda" ] && { bin="./chase_bench_cuda"; flag="--cuda"; }
  local log="sweep2/${impl}-seed${seed}-nerr${nerr}.log"
  echo "=== $impl seed=$seed nerr=$nerr $(date -u +%FT%TZ) ===" | tee -a sweep2/driver.log
  "$bin" $flag --seed "$seed" --nerr "$nerr" > "$log" 2>&1
  local rc=$?
  if [ $rc -ne 0 ]; then
    echo "FAILED rc=$rc seed=$seed nerr=$nerr impl=$impl (see $log)" | tee -a sweep2/driver.log
    echo "$seed,$nerr,$impl,,,,,,,,,,rc=$rc" >> "$SUM"
    return 1
  fi
  local susp trials sp cw nc t rate hash orig
  susp=$(grep -oP '^suspects: \K[0-9]+' "$log" || echo "?")
  trials=$(grep -oP '^trials=\K[0-9]+' "$log" || echo "?")
  sp=$(grep -oP 'split_pass=\K[0-9]+' "$log" || echo "?")
  cw=$(grep -oP 'codewords=\K[0-9]+' "$log" || echo "?")
  nc=$(grep -oP 'candidates=\K[0-9]+' "$log" || echo "?")
  t=$(grep -oP '^time=\K[0-9.]+' "$log" || echo "?")
  rate=$(grep -oP 'rate=\K[0-9]+' "$log" || echo "?")
  hash=$(grep -oP '^cands_hash=\K0x[0-9a-f]+' "$log" || echo "?")
  orig=$(grep -oP '^original among candidates: \K[A-Z]+' "$log" || echo "?")
  echo "$seed,$nerr,$impl,$susp,$trials,$sp,$cw,$nc,$t,$rate,$hash,$orig," >> "$SUM"
  echo "done $impl seed=$seed nerr=$nerr susp=$susp cands=$nc time=${t}s hash=$hash orig=$orig" | tee -a sweep2/driver.log
  return 0
}

# Control probes: nerr 7/8 expected to fail (standard decode succeeds)
for n in 7 8; do
  ./chase_bench_cuda --cuda --seed 11 --nerr "$n" > "sweep2/cuda-seed11-nerr${n}.log" 2>&1
  echo "control probe nerr=$n rc=$? : $(tail -1 sweep2/cuda-seed11-nerr${n}.log)" | tee -a sweep2/driver.log
done

# CUDA sweep: 24 new patterns, 6 seeds x nerr 9/10/11/12
for n in 9 10 11 12; do
  case $n in
    9)  seeds="11 21 101 777 31337 8675309" ;;
    10) seeds="12 22 100 1234 55555 424242" ;;
    11) seeds="13 31 2024 11111 98765 22222" ;;
    12) seeds="14 42 1000 54321 77777 999999" ;;
  esac
  for s in $seeds; do run_one cuda "$s" "$n"; done
done

# CPU verification on 5 patterns spread across nerr/suspects (~170 s each)
for spec in "11 9" "22 10" "2024 11" "42 12" "31337 9"; do
  set -- $spec; run_one cpu "$1" "$2"
done

# Hash-match check: append match=Y/N to CPU rows by comparing with CUDA rows
python3 - <<'PYEOF'
import csv
rows = list(csv.DictReader(open('sweep2/summary.csv')))
cuda = {(r['seed'], r['nerr']): r['hash'] for r in rows if r['impl'] == 'cuda' and r['hash']}
for r in rows:
    if r['impl'] == 'cpu' and r['hash']:
        k = (r['seed'], r['nerr'])
        r['match'] = 'Y' if k in cuda and cuda[k] == r['hash'] else ('N' if k in cuda else '?')
with open('sweep2/summary.csv', 'w', newline='') as f:
    w = csv.DictWriter(f, fieldnames=list(rows[0].keys()))
    w.writeheader(); w.writerows(rows)
print("match column filled")
PYEOF

echo "SWEEP DONE $(date -u +%FT%TZ)" | tee -a sweep2/driver.log
