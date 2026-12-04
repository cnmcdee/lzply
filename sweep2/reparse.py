import glob, os, re, csv
rows = []
for path in sorted(glob.glob("sweep2/*-seed*-nerr*.log")):
    m = re.match(r"sweep2/(cpu|cuda)-seed(\d+)-nerr(\d+)\.log", path)
    if not m: continue
    impl, seed, nerr = m.group(1), int(m.group(2)), int(m.group(3))
    txt = open(path).read()
    def g(pat):
        mm = re.search(pat, txt, re.M)
        return mm.group(1) if mm else ""
    ctrl_fail = "control FAILED" in txt
    rows.append(dict(seed=seed, nerr=nerr, impl=impl,
        suspects=g(r"^suspects: (\d+)") or ("CTRL-FAIL" if ctrl_fail else ""),
        trials=g(r"^trials=(\d+)"),
        split_pass=g(r"split_pass=(\d+)"),
        codewords=g(r"codewords=(\d+)"),
        candidates=g(r"candidates=(\d+)"),
        time_s=g(r"^time=([0-9.]+)"), rate=g(r"rate=(\d+)"),
        hash=g(r"^cands_hash=(0x[0-9a-f]+)"),
        original=g(r"^original among candidates: ([A-Z]+)"),
        partial=g(r"partial=(\d+)"),
        note="control-fail: std decode succeeds (nerr<=t)" if ctrl_fail else ""))
cuda = {(r["seed"], r["nerr"]): r["hash"] for r in rows if r["impl"]=="cuda" and r["hash"]}
for r in rows:
    if r["impl"]=="cpu" and r["hash"]:
        k=(r["seed"], r["nerr"])
        r["match"] = "Y" if k in cuda and cuda[k]==r["hash"] else ("N" if k in cuda else "?")
    else:
        r["match"] = ""
rows.sort(key=lambda r:(r["nerr"], r["seed"], r["impl"]))
with open("sweep2/summary.csv","w",newline="") as f:
    w=csv.DictWriter(f, fieldnames=["seed","nerr","impl","suspects","trials","split_pass","codewords","candidates","time_s","rate_trials_s","hash","original","partial","match","note"])
    w.writeheader()
    for r in rows:
        w.writerow({"seed":r["seed"],"nerr":r["nerr"],"impl":r["impl"],"suspects":r["suspects"],"trials":r["trials"],"split_pass":r["split_pass"],"codewords":r["codewords"],"candidates":r["candidates"],"time_s":r["time_s"],"rate_trials_s":r["rate"],"hash":r["hash"],"original":r["original"],"partial":r["partial"],"match":r["match"],"note":r["note"]})
print("rows:", len(rows))
# speedup stats for cpu-verified pairs
pairs=[]
for r in rows:
    if r["impl"]=="cpu" and r["hash"]:
        c=[x for x in rows if x["impl"]=="cuda" and x["seed"]==r["seed"] and x["nerr"]==r["nerr"]]
        if c: pairs.append((r["seed"],r["nerr"],float(r["time_s"]),float(c[0]["time_s"])))
for s,n,ct,gt in pairs:
    print(f"seed {s} nerr {n}: cpu {ct:.3f}s / cuda {gt:.3f}s = {ct/gt:.1f}x")
print("max_cands hits (partial=1 or candidates>=64):", [ (r["seed"],r["nerr"],r["impl"],r["candidates"],r["partial"]) for r in rows if r["partial"]=="1" or (r["candidates"].isdigit() and int(r["candidates"])>=64) ])
print("mismatches:", [ (r["seed"],r["nerr"]) for r in rows if r["match"]=="N" ])
