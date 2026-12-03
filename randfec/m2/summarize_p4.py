#!/usr/bin/env python3
# summarize_p4.py — parse randfec/results/p4-cells/cell-*.log into tables.
# Usage: summarize_p4.py [results dir, default results/p4-cells]
# Prints rates (%) with Wilson 95% CI half-widths, grouped by leg.
import glob, math, os, re, sys
from collections import defaultdict

d = sys.argv[1] if len(sys.argv) > 1 else "results/p4-cells"
pat = re.compile(r"cell K=(\d+) T=(\d+) R=(\d+) e=([\d.e+-]+) burst=([\d.e+-]+) "
                 r"mode=(\S+) trials=(\d+) seed=\d+ bch=(\d+) rs=(\d+) rqmod=(\d+) "
                 r"rqreal=(-?\d+) rq_only=(\d+) rs_only=(\d+) agree=(-?\d+)")

def wilson(k, n):
    if n == 0: return 0.0, 0.0
    z = 1.96; p = k / n; den = 1 + z*z/n
    c = p + z*z/(2*n); h = z*math.sqrt(p*(1-p)/n + z*z/(4*n*n))
    return 100*(c-h)/den, 100*(c+h)/den

cells = []
for f in sorted(glob.glob(os.path.join(d, "cell-*.log"))):
    with open(f) as fh:
        for line in fh:
            m = pat.search(line)
            if m:
                K, T, R = int(m.group(1)), int(m.group(2)), int(m.group(3))
                e, burst = float(m.group(4)), float(m.group(5))
                mode, n = m.group(6), int(m.group(7))
                bch, rs, rqmod = int(m.group(8)), int(m.group(9)), int(m.group(10))
                rqreal = int(m.group(11)); rqo, rso = int(m.group(12)), int(m.group(13))
                agree = int(m.group(14))
                cells.append(dict(K=K, T=T, R=R, e=e, burst=burst, mode=mode, n=n,
                                  bch=bch, rs=rs, rqmod=rqmod, rqreal=rqreal,
                                  rq_only=rqo, rs_only=rso, agree=agree, f=f))
print(f"cells parsed: {len(cells)}")

def fmt(k, n):
    lo, hi = wilson(k, n)
    return f"{100*k/n:6.2f} [{lo:5.2f},{hi:5.2f}]"

def table(title, rows, cols, get):
    # rows: list of row labels with key fn; cols: list of (label, R)
    print(f"\n## {title}")
    print("row | " + " | ".join(f"{c:>22}" for c in cols))
    for rl, rk in rows:
        vals = []
        for cl, R in cols:
            c = get(rk, R)
            vals.append(fmt(c[0], c[1]) if c else " " * 22)
        print(f"{rl} | " + " | ".join(vals))

# Leg A: K=100 iid
A = [c for c in cells if c["K"] == 100 and c["mode"] == "iid" and "mixed" not in c["f"]]
# (srcfile cells are in the same K/mode; they share cell files only if the
#  command line differs — they do, but the log line has no srcfile marker;
#  identify them by trials=2000)
A = [c for c in A if c["n"] == 5000]
if A:
    Rs = sorted(set(c["R"] for c in A))
    es = sorted(set(c["e"] for c in A))
    print("\n## Leg A — iid symbol loss, K=100 T=1024, REAL foxsen decode, 5000 trials/cell")
    print("rate% [Wilson95 lo,hi]; columns = overhead R (symbols)")
    for scheme, key in [("rqreal", "rqreal"), ("rs(MDS)", "rs"), ("rqmod(K+2)", "rqmod"), ("bch-alone", "bch")]:
        print(f"\n### {scheme}")
        print("e     | " + " | ".join(f"R={R:<18}" for R in Rs))
        for e in es:
            vals = []
            for R in Rs:
                cc = [c for c in A if c["e"] == e and c["R"] == R]
                vals.append(fmt(cc[0][key], cc[0]["n"]) if cc and cc[0][key] >= 0 else " " * 22)
            print(f"{e:<5} | " + " | ".join(vals))

# Leg A real-src
As = [c for c in cells if c["K"] == 100 and c["n"] == 2000]
if As:
    print("\n## Leg A-real-src — real archive bytes as source, K=100 R=10, 2000 trials")
    for c in As:
        print(f"mode={c['mode']} e={c['e']} burst={c['burst']}: "
              f"rqreal={fmt(c['rqreal'], c['n'])} rs={fmt(c['rs'], c['n'])} "
              f"bch={fmt(c['bch'], c['n'])}")

# Leg B: K=100 gilbert
B = [c for c in cells if c["K"] == 100 and c["mode"] == "gilbert" and c["n"] == 5000]
if B:
    Rs = sorted(set(c["R"] for c in B))
    print("\n## Leg B — Gilbert burst symbol loss, K=100, REAL decode, 5000 trials/cell")
    for scheme, key in [("rqreal", "rqreal"), ("rs(MDS)", "rs"), ("rqmod(K+2)", "rqmod"), ("bch-alone", "bch")]:
        print(f"\n### {scheme}")
        print("burst e | " + " | ".join(f"R={R:<18}" for R in Rs))
        for burst in sorted(set(c["burst"] for c in B)):
            for e in sorted(set(c["e"] for c in B if c["burst"] == burst)):
                vals = []
                for R in Rs:
                    cc = [c for c in B if c["e"] == e and c["burst"] == burst and c["R"] == R]
                    vals.append(fmt(cc[0][key], cc[0]["n"]) if cc and cc[0][key] >= 0 else " " * 22)
                print(f"{burst:>5.0f} {e:<5} | " + " | ".join(vals))

# Leg C: block / blockburst
C = [c for c in cells if c["mode"] in ("block", "blockburst")]
if C:
    print("\n## Leg C — BCH-block failures (1 block = 512 symbols @T=1024)")
    for mode in ("block", "blockburst"):
        CC = [c for c in C if c["mode"] == mode]
        if not CC: continue
        for K in sorted(set(c["K"] for c in CC)):
            KK = [c for c in CC if c["K"] == K]
            Rs = sorted(set(c["R"] for c in KK))
            print(f"\n### {mode} K={K} ({K//512} source blocks/file; R% = "
                  + ", ".join(f"{R}={100*R/K:.0f}%" for R in Rs) + ")")
            for scheme, key in [("rqreal", "rqreal"), ("rqmod(K+2)", "rqmod"),
                                ("rs(MDS)", "rs"), ("bch-alone", "bch")]:
                print(f"-- {scheme}")
                print("q     | " + " | ".join(f"R={R:<18}" for R in Rs))
                for q in sorted(set(c["e"] for c in KK)):
                    vals = []
                    for R in Rs:
                        cc = [c for c in KK if c["e"] == q and c["R"] == R]
                        # prefer the largest-trials cell when duplicates (spots vs main)
                        cc = sorted(cc, key=lambda c: -c["n"])
                        v = cc[0] if cc else None
                        vals.append(fmt(v[key], v["n"]) if v and v[key] >= 0 else " " * 22)
                    print(f"{q:<5} | " + " | ".join(vals))

# Model-vs-real agreement (all --real cells)
R = [c for c in cells if c["rqreal"] >= 0]
if R:
    tot_agree = sum(c["agree"] for c in R); tot_n = sum(c["n"] for c in R)
    tot_rqo = sum(c["rq_only"] for c in R); tot_rso = sum(c["rs_only"] for c in R)
    print(f"\n## Model-vs-real: rqmod==rqreal on {tot_agree}/{tot_n} trials "
          f"({100*tot_agree/tot_n:.2f}%); real-beats-RS {tot_rqo} trials, "
          f"RS-beats-real {tot_rso} trials (paired, same masks)")
    # burst-only agreement
    Rb = [c for c in R if c["mode"] in ("gilbert", "blockburst")]
    if Rb:
        a = sum(c["agree"] for c in Rb); n = sum(c["n"] for c in Rb)
        print(f"   bursty modes only: agree {a}/{n} ({100*a/n:.2f}%)")
