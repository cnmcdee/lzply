#!/usr/bin/env python3
"""Benchmark lzcsv vs xz on the 14 corpus CSVs and the held-out set.
Methods per file: direct xz -6, direct xz -9e, lzcsv -6, lzcsv -9e.
Sizes are single-run (deterministic); times are median of 3.
Usage: python3 lzcsv-src/bench.py [--csv-only] [--heldout-only]
Writes lzcsv-src/bench-results.tsv and prints the tables.
"""
import concurrent.futures
import glob
import os
import statistics
import subprocess
import sys
import time

ROOT = "/root/lzply"
LZ = os.path.join(ROOT, "lzcsv")
CORPUS = "/root/fftdict-shared/corpus2"
HELD = "/root/hot-qwen/lzcsv-heldout"
WORK = "/tmp/lzcsv-bench"
os.makedirs(WORK, exist_ok=True)

def run_cmd(cmd):
    t0 = time.perf_counter()
    r = subprocess.run(cmd, capture_output=True)
    dt = time.perf_counter() - t0
    return r.returncode, dt

def xz_size_time(path, preset):
    # encode: xz -preset -c path -> stdout (captured); time it
    t0 = time.perf_counter()
    r = subprocess.run(["xz", preset, "-c", path], capture_output=True, check=True)
    dt = time.perf_counter() - t0
    # decode time: xz -dc the compressed bytes
    t0 = time.perf_counter()
    subprocess.run(["xz", "-dc"], input=r.stdout, capture_output=True, check=True)
    ddt = time.perf_counter() - t0
    return len(r.stdout), dt, ddt

def lzcsv_size_time(path, preset_args, tag):
    comp = os.path.join(WORK, tag + ".lzcsv")
    dec = os.path.join(WORK, tag + ".csv")
    enc_times, dec_times = [], []
    size = None
    for _ in range(3):
        t0 = time.perf_counter()
        r = subprocess.run([LZ, "c"] + preset_args + ["-f", path, comp], capture_output=True)
        enc_times.append(time.perf_counter() - t0)
        assert r.returncode == 0, f"lzcsv c failed on {path}: {r.stderr.decode()[:200]}"
        size = os.path.getsize(comp)
        t0 = time.perf_counter()
        r = subprocess.run([LZ, "d", "-f", comp, dec], capture_output=True)
        dec_times.append(time.perf_counter() - t0)
        assert r.returncode == 0, f"lzcsv d failed on {path}: {r.stderr.decode()[:200]}"
    return size, statistics.median(enc_times), statistics.median(dec_times)

def bench_one(path):
    name = os.path.basename(path)
    orig = os.path.getsize(path)
    tag = name.replace(".csv", "")
    row = {"file": name, "orig": orig}
    # direct xz -6 / -9e (encode median of 3 for time; size from first run)
    for preset, key in [("-6", "xz6"), ("-9e", "xz9e")]:
        sizes, ets, dts = [], [], []
        for _ in range(3):
            s, et, dt = xz_size_time(path, preset)
            sizes.append(s); ets.append(et); dts.append(dt)
        row[key] = sizes[0]
        row[key + "_enc"] = statistics.median(ets)
        row[key + "_dec"] = statistics.median(dts)
    # lzcsv -6 / -9e
    for args, key in [([], "lz6"), (["-p", "9", "-e"], "lz9e")]:
        s, et, dt = lzcsv_size_time(path, args, tag + "-" + key)
        row[key] = s
        row[key + "_enc"] = et
        row[key + "_dec"] = dt
    return row

def table(rows, title):
    print(f"\n## {title}")
    print("file\torig\txz-6\txz-9e\tlzcsv-6\tlzcsv-9e\tlz6-vs-xz6\tlz6-vs-xz9e\tenc-xz6\tenc-lz6\tdec-xz6\tdec-lz6")
    t = {k: 0 for k in ("orig", "xz6", "xz9e", "lz6", "lz9e", "xz6_enc", "lz6_enc", "xz6_dec", "lz6_dec")}
    for r in rows:
        print(f"{r['file']}\t{r['orig']}\t{r['xz6']}\t{r['xz9e']}\t{r['lz6']}\t{r['lz9e']}"
              f"\t{100.0*(r['lz6']-r['xz6'])/r['xz6']:+.1f}%\t{100.0*(r['lz6']-r['xz9e'])/r['xz9e']:+.1f}%"
              f"\t{r['xz6_enc']:.3f}\t{r['lz6_enc']:.3f}\t{r['xz6_dec']:.3f}\t{r['lz6_dec']:.3f}")
        for k in t:
            t[k] += r[k]
    n = len(rows)
    print(f"AGGREGATE\t{t['orig']}\t{t['xz6']}\t{t['xz9e']}\t{t['lz6']}\t{t['lz9e']}"
          f"\t{100.0*(t['lz6']-t['xz6'])/t['xz6']:+.1f}%\t{100.0*(t['lz6']-t['xz9e'])/t['xz9e']:+.1f}%"
          f"\t{t['xz6_enc']:.2f}\t{t['lz6_enc']:.2f}\t{t['xz6_dec']:.2f}\t{t['lz6_dec']:.2f}")
    print(f"ratios: xz-6 {t['xz6']/t['orig']:.4f}  xz-9e {t['xz9e']/t['orig']:.4f}  "
          f"lzcsv-6 {t['lz6']/t['orig']:.4f}  lzcsv-9e {t['lz9e']/t['orig']:.4f}")
    wins6 = sum(1 for r in rows if r['lz6'] < r['xz6'])
    wins9e = sum(1 for r in rows if r['lz6'] < r['xz9e'])
    print(f"lzcsv-6 wins vs xz-6: {wins6}/{n}; vs xz-9e: {wins9e}/{n}")
    return t

def main():
    csv_only = "--heldout-only" not in sys.argv
    held_only = "--csv-only" not in sys.argv
    sets = []
    if csv_only:
        sets.append(("14 corpus CSVs", sorted(glob.glob(os.path.join(CORPUS, "*.csv")))))
    if held_only:
        held = sorted(f for f in glob.glob(os.path.join(HELD, "*.csv"))
                      if os.path.basename(f) != "embedded-nl.csv")
        sets.append(("18 held-out CSVs", held))
    all_rows = []
    for title, files in sets:
        print(f"benchmarking {len(files)} files ({title}) ...", flush=True)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as ex:
            rows = list(ex.map(bench_one, files))
        rows.sort(key=lambda r: r["file"])
        table(rows, title)
        all_rows.extend(rows)
        with open(os.path.join(ROOT, "lzcsv-src", "bench-results.tsv"), "a") as f:
            for r in rows:
                f.write("\t".join(str(r[k]) for k in
                        ("file", "orig", "xz6", "xz9e", "lz6", "lz9e",
                         "xz6_enc", "lz6_enc", "xz6_dec", "lz6_dec")) + "\n")

if __name__ == "__main__":
    # fresh results file each run
    p = os.path.join(ROOT, "lzcsv-src", "bench-results.tsv")
    if os.path.exists(p):
        os.remove(p)
    main()
