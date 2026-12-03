#!/usr/bin/env bash
# run_p4.sh — M2.2 RaptorQ file-recovery matrix driver (hot_house).
# Runs the p4 cell grid in parallel (24 workers), one log per cell under
# randfec/results/p4-cells/. Then summarize_p4.py builds the tables.
# Log: randfec/results/p4-driver.log
set -u
cd /root/lzply/randfec
mkdir -p results/p4-cells
CELLS=results/p4-cells/cells.txt
: > "$CELLS"
S=1000
add() { echo "$1" >> "$CELLS"; S=$((S+1)); }

# Leg A: iid symbol loss, K=100, real decode, 5000 trials
for R in 0 2 5 10; do
  for E in 0.001 0.005 0.01 0.02 0.05 0.10; do
    add "./p4 100 1024 $R $E 0 5000 $S iid --real"
  done
done
# Leg A-real-src: real archive bytes as source (2 cells)
add "./p4 100 1024 10 0.02 0 2000 $S iid --real --srcfile m2/mixed-e4.lzply"
add "./p4 100 1024 10 0.02 4 2000 $S gilbert --real --srcfile m2/mixed-e4.lzply"
# Leg B: Gilbert burst symbol loss, K=100, real decode, 5000 trials
for R in 0 2 5 10; do
  for B in 4 16; do
    for E in 0.005 0.01 0.02 0.05; do
      add "./p4 100 1024 $R $E $B 5000 $S gilbert --real"
    done
  done
done
# Leg C: BCH-block failures, real decode
for R in 0 20 51 102; do
  for Q in 0.001 0.005 0.01 0.02 0.05; do
    add "./p4 1024 1024 $R $Q 0 2000 $S block --real"
  done
done
for R in 0 82 205 410; do
  for Q in 0.001 0.005 0.01 0.02 0.05; do
    add "./p4 4096 1024 $R $Q 0 1000 $S block --real"
  done
done
# Leg C: model-only at large K
for R in 0 328 819 1638; do
  for Q in 0.001 0.005 0.01 0.02 0.05; do
    add "./p4 16384 1024 $R $Q 0 2000 $S block"
  done
done
for R in 0 1024 2560 5120; do
  for Q in 0.001 0.005 0.01 0.02 0.05; do
    add "./p4 51200 1024 $R $Q 0 2000 $S block"
  done
done
# Leg C spots: real decode at K=16384, 50 trials
for R in 819 1638; do
  for Q in 0.005 0.01 0.02; do
    add "./p4 16384 1024 $R $Q 0 50 $S block --real"
  done
done
# Leg C-burst: block failures in bursts of 2 blocks
for R in 205 410; do
  for Q in 0.005 0.01 0.02; do
    add "./p4 4096 1024 $R $Q 2 1000 $S blockburst --real"
  done
done
for R in 819 1638; do
  for Q in 0.005 0.01 0.02; do
    add "./p4 16384 1024 $R $Q 2 2000 $S blockburst"
  done
done

echo "cells: $(wc -l < "$CELLS")"
date -u
awk '{print NR" "$0}' "$CELLS" > results/p4-cells/cells_n.txt
# each line: <n> <cmd...>; run with per-cell log
xargs -a results/p4-cells/cells_n.txt -P 24 -L 1 sh -c \
  'n=$1; shift; "$@" > results/p4-cells/cell-$n.log 2>&1' sh
echo "xargs done"
date -u
grep -c '^cell' results/p4-cells/cell-*.log | grep -v ':1' || true
echo "cells done: $(grep -h '^cell' results/p4-cells/cell-*.log | wc -l) / $(wc -l < "$CELLS")"
