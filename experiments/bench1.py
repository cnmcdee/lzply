#!/usr/bin/env python3
"""bench1.py: single-run variant of bench.py (for slow tools like bwt).
Usage: bench1.py <name> <enc-template> <dec-template> [corpus...]
Appends to results/<name>.csv and prints one line per corpus."""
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

def run(cmd, timeout=3600):
    t0 = time.perf_counter()
    r = subprocess.run(cmd, shell=True, stdout=subprocess.DEVNULL,
                       stderr=subprocess.DEVNULL, timeout=timeout)
    return r.returncode, time.perf_counter() - t0

def main():
    name, enc, dec = sys.argv[1], sys.argv[2], sys.argv[3]
    corpora = sys.argv[4:] or ["text", "code", "bin", "mixed", "rand"]
    csvp = os.path.join(RES, name + ".csv")
    new = not os.path.exists(csvp)
    print(f"== {name} (single run)", flush=True)
    with open(csvp, "a", newline="") as fh:
        w = csv.writer(fh)
        if new:
            w.writerow(["tool", "corpus", "orig", "comp", "ratio_pct",
                        "enc_s", "dec_s", "enc_MBs", "dec_MBs", "status"])
        for c in corpora:
            src = os.path.join(CORP, c)
            n = os.path.getsize(src)
            want = sha(src)
            out = os.path.join(TMP, name + ".out")
            decf = os.path.join(TMP, name + ".dec")
            for f in (out, decf):
                if os.path.exists(f):
                    os.unlink(f)
            rc, es = run(enc.format(**{"in": src, "out": out, "dec": decf}))
            if rc != 0:
                print(f"{c}: ENCFAIL", flush=True)
                w.writerow([name, c, n, "", "", "", "", "", "", "ENCFAIL"])
                continue
            cs = os.path.getsize(out)
            if os.path.exists(decf):
                os.unlink(decf)
            rc, ds = run(dec.format(**{"in": src, "out": out, "dec": decf}))
            if rc != 0:
                print(f"{c}: DECFAIL", flush=True)
                w.writerow([name, c, n, cs, "", "", "", "", "", "DECFAIL"])
                continue
            ok = sha(decf) == want
            st = "OK" if ok else "MISMATCH"
            ratio = 100.0 * cs / n
            print(f"{c:8s} {n:9d} {cs:9d} {ratio:6.2f}% enc {es:7.1f}s "
                  f"({n/1e6/es:5.1f} MB/s) dec {ds:6.1f}s ({n/1e6/ds:5.1f} MB/s) {st}",
                  flush=True)
            w.writerow([name, c, n, cs, f"{ratio:.2f}", f"{es:.3f}", f"{ds:.3f}",
                        f"{n/1e6/es:.1f}", f"{n/1e6/ds:.1f}", st])
    print("csv: " + csvp, flush=True)

if __name__ == "__main__":
    main()
