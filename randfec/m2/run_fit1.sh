#!/bin/bash
# run_fit1.sh - Milestone 2.1, experiment A: real damage + Gilbert fit.
# Builds damage.c/gilsim.c, applies calibrated damage scenarios to real
# lzply archives, fits a Gilbert model to each XOR error stream.
set -u
cd /root/lzply/randfec/m2 || exit 1
gcc -O2 -std=c11 -Wall -Wextra -o damage damage.c -lm || exit 1
gcc -O2 -std=c11 -Wall -Wextra -o gilsim gilsim.c -lm || exit 1
mkdir -p dmg fits
M=mixed-e4.lzply
echo "== damage on $M =="
./damage $M dmg/mixed-iid001.lzply iid 0.001 11
./damage $M dmg/mixed-iid01.lzply iid 0.01 12
./damage $M dmg/mixed-run1ff.lzply runs 1 800 ff 15
./damage $M dmg/mixed-run4ff.lzply runs 4 200 ff 13
./damage $M dmg/mixed-run8ff.lzply runs 8 100 ff 14
./damage $M dmg/mixed-run4rand.lzply runs 4 200 rand 18
./damage $M dmg/mixed-mix.lzply mix 0.0005 4 200 ff 16
./damage $M dmg/mixed-run512ff.lzply runs 512 2 ff 17
echo "== fits on $M =="
for n in iid001 iid01 run1ff run4ff run8ff run4rand mix run512ff; do
  python3 fit.py $M dmg/mixed-$n.lzply mixed-$n fits/ 2>&1
done
echo "== damage + fit on big-e4.lzply (50MB, tight stats) =="
./damage big-e4.lzply dmg/big-mix.lzply mix 0.0005 4 200 ff 16
./damage big-e4.lzply dmg/big-run4ff.lzply runs 4 200 ff 13
python3 fit.py big-e4.lzply dmg/big-mix.lzply big-mix fits/ 2>&1
python3 fit.py big-e4.lzply dmg/big-run4ff.lzply big-run4ff fits/ 2>&1
echo "== DONE =="
ls -la fits/
