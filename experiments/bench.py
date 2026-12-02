#!/usr/bin/env python3
"""bench.py <name> <enc-template> <dec-template> [corpus...]
Templates use {in} {out} {dec}; run via /bin/sh. Times encode/decode
(wall, best of 3 for encode, best of 3 for decode), records ratio,
MB/s, sha256 round-trip. Appends CSV rows to results/<name>.csv and
prints a table. Encode failure on a corpus records 'FAIL'.
"""
import subprocess, sys, os, time, hashlib, csv

EXP = os.path.dirname(os.path.abspath(__file__))
CORP = os.path.join(EXP, "corpora")
RES = os.path.join(EXP, "results")
TMP = "/tmp/expbench"
os.makedirs(TMP, exist_ok=True)
os.makedirs(RES, exist_ok=True)

def sha(p):
    h = hashlib.sha256()
    with open(p, "rb") as fh:
        for c in iter(lambda: fh.read(1 << 20), b""):
            h.update(c)
    return h.hexdigest()

def run(cmd, timeout=600):
    t0 = time.perf_counter()
    r = subprocess.run(cmd, shell=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=timeout)
    return r.returncode, time.perf_counter() - t0

def bench_one(name, enc, dec, corpus):
    src = os.path.join(CORP, corpus)
    n = os.path.getsize(src)
    want = sha(src)
    out = os.path.join(TMP, name + ".out")
    decf = os.path.join(TMP, name + ".dec")
    for f in (out, decf):
        if os.path.exists(f):
            os.unlink(f)
    best_enc = None
    for _ in range(3):
        rc, dt = run(enc.format(**{"in": src, "out": out, "dec": decf}))
        if rc != 0:
            return (corpus, n, None, None, None, "ENCFAIL")
        best_enc = dt if best_enc is None else min(best_enc, dt)
    csize = os.path.getsize(out)
    best_dec = None
    for _ in range(3):
        if os.path.exists(decf):
            os.unlink(decf)
        rc, dt = run(dec.format(**{"in": src, "out": out, "dec": decf}))
        if rc != 0:
            return (corpus, n, csize, None, None, "DECFAIL")
        best_dec = dt if best_dec is None else min(best_dec, dt)
    ok = sha(decf) == want
    return (corpus, n, csize, best_enc, best_dec, "OK" if ok else "MISMATCH")

def main():
    name, enc, dec = sys.argv[1], sys.argv[2], sys.argv[3]
    corpora = sys.argv[4:] or ["text", "code", "bin", "mixed", "rand"]
    csvp = os.path.join(RES, name + ".csv")
    new = not os.path.exists(csvp)
    print(f"== {name}: enc=[{enc}] dec=[{dec}]")
    print(f"{'corpus':8s} {'orig':>9s} {'comp':>9s} {'ratio%':>7s} {'encMB/s':>8s} {'decMB/s':>8s}  status")
    with open(csvp, "a", newline="") as fh:
        w = csv.writer(fh)
        if new:
            w.writerow(["tool", "corpus", "orig", "comp", "ratio_pct",
                        "enc_s", "dec_s", "enc_MBs", "dec_MBs", "status"])
        for c in corpora:
            corpus, n, cs, es, ds, st = bench_one(name, enc, dec, c)
            if cs is None:
                print(f"{c:8s} {n:9d} {'-':>9s} {'-':>7s} {'-':>8s} {'-':>8s}  {st}")
                w.writerow([name, c, n, "", "", "", "", "", "", st])
                continue
            ratio = 100.0 * cs / n
            emb = n / 1e6 / es if es else 0
            dmb = n / 1e6 / ds if ds else 0
            print(f"{c:8s} {n:9d} {cs:9d} {ratio:7.2f} {emb:8.1f} {dmb:8.1f}  {st}")
            w.writerow([name, c, n, cs, f"{ratio:.2f}", f"{es:.3f}", f"{ds:.3f}",
                        f"{emb:.1f}", f"{dmb:.1f}", st])
    print("csv: " + csvp)

if __name__ == "__main__":
    main()
