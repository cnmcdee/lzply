#!/bin/bash
# run_p3.sh - Milestone 2.1, experiment B+C: p3 model-selection matrix
# (groups g1/g2/g4/g5 x all 10 models x 10,000 trials) + syndev test.
# Blob excluded: GRAND is infeasible at n=768 and blob schemes are
# unchanged from Milestone 1.
set -u
cd /root/lzply/randfec || exit 1
./p3 syndev all 20000 > results/p3-syndev.log 2>&1
for g in g1 g2 g4 g5; do
  echo "== group $g =="
  ./p3 matrix $g all 10000 > results/p3-matrix-$g.log 2>&1
  echo "== group $g done, rc=$? =="
done
echo "== DONE =="
grep -h "^CELL" results/p3-matrix-*.log | wc -l
