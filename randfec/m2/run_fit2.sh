#!/bin/bash
# run_fit2.sh - refit all scenarios with the fixed fitter (correct
# meanrun0, lag64/256 + mean runs in the loss, basin hopping), then
# validate the headline fits by simulating the fitted Gilbert model
# with gilsim and comparing the window-weight histograms (which were
# NOT in the fit loss) against the real damage.
set -u
cd /root/lzply/randfec/m2 || exit 1
gcc -O2 -std=c11 -Wall -Wextra -o gilsim gilsim.c -lm || exit 1
rm -rf fits2; mkdir -p fits2
echo "== refits on mixed =="
for n in iid001 iid01 run1ff run4ff run8ff run4rand mix run512ff; do
  python3 fit.py mixed-e4.lzply dmg/mixed-$n.lzply mixed-$n fits2/ 2>&1
done
echo "== refits on big =="
python3 fit.py big-e4.lzply dmg/big-mix.lzply big-mix fits2/ 2>&1
python3 fit.py big-e4.lzply dmg/big-run4ff.lzply big-run4ff fits2/ 2>&1
echo "== gilsim validation: simulate fitted params, compare vs real =="
# reads FITPARAMS lines from fits2 and runs gilsim with those params
python3 - <<'PYEOF'
import json, subprocess, glob, os
for jf in sorted(glob.glob("fits2/*.json")):
    d = json.load(open(jf))
    p = d["fitted"]; obs = d["observed"]
    nbits = 20000000
    out = subprocess.run(["./gilsim", repr(p["a"]), repr(p["b"]), repr(p["p0"]),
                          repr(p["q1"]), str(nbits), "99"],
                         capture_output=True, text=True).stdout
    print(f"VALIDATE {d['name']}: real win32_Pgt2={obs['win32_pgt2']:.4f} "
          f"win32_Pgt4={obs['win32_pgt4']:.4f} win64_Pgt2={obs['win64_pgt2']:.4f} "
          f"win64_Pgt4={obs['win64_pgt4']:.4f} meanrun1={obs['meanrun1']:.2f} "
          f"meanrun0={obs['meanrun0']:.0f}")
    print("  sim: " + " | ".join(l.strip() for l in out.strip().split("\n")))
PYEOF
echo "== DONE =="
