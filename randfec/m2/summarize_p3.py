#!/usr/bin/env python3
"""summarize_p3.py - compact table from p3 matrix CELL lines.
Usage: summarize_p3.py results/p3-matrix-*.log
Per group x model: repair rates of the key schemes, the best specialist
(max of CRC-GRAND / CRC-GRAND-MO-oracle) and the regret of grandmix and
grand2pass vs that specialist, plus 2-pass arbitration accuracy.
"""
import sys, re

CELL = re.compile(
    r"CELL group=(\S+) model=(\S+) scheme=(\S+)\s+n=\d+ k=\d+ r=\d+ trials=(\d+) "
    r"repaired=(\d+) rate=([\d.]+) miscorr=(\d+) exhausted=(\d+) mean_scan=([\d.\-]+) "
    r"list=(\d+) agree=(\d+) disagree=(\d+) arb_ok=(\d+) arb_bad=(\d+) "
    r"single_rep=(\d+) single_misc=(\d+) secs=([\d.]+)")

MODELS = ["scat-p0.01", "scat-p0.03", "burst-L8-BER0.01", "burst-L32-BER0.01",
          "burst-L8-BER0.03", "mix-L16-BER0.01",
          "burst-FITRUN-BER0.01", "burst-FITRUN-BER0.03",
          "burst-FITMIX-BER0.01", "burst-FITMIX-BER0.03"]

# (column label, suffix to match; crc- preferred when several match)
COLS = [("bm", "-bm"), ("grand", "-grand"), ("grandmo", "-grandmo"),
        ("gmo-fix8", "-grandmo-fix8"), ("gmo-fit", "-grandmo-fit"),
        ("gmo-fitscaled", "-grandmo-fitscaled"), ("gmo-fitmix", "-grandmo-fitmix"),
        ("grandmix", "-grandmix"), ("grand2pass", "-grand2pass")]

def pick(cell, suffix):
    cands = [(s, v) for s, v in cell.items() if s.endswith(suffix)]
    if not cands:
        return None
    for s, v in cands:  # prefer the CRC scheme (same code as the GRAND-MO family)
        if s.startswith("crc-"):
            return v
    return cands[0][1]

def main():
    data = {}
    for path in sys.argv[1:]:
        for line in open(path):
            m = CELL.search(line)
            if not m:
                continue
            g, mo, sch = m.group(1), m.group(2), m.group(3)
            data.setdefault((g, mo), {})[sch] = (
                float(m.group(6)), int(m.group(7)), int(m.group(8)),
                int(m.group(11)), int(m.group(12)), int(m.group(13)),
                int(m.group(14)), int(m.group(15)), int(m.group(16)))
    for g in sorted({gg for gg, _ in data}):
        print(f"### group {g}")
        print("model                 | " + " | ".join(f"{c[0]:>13}" for c in COLS) +
              " | best-spec | mix-regr | 2p-regr | arb-acc")
        for mo in MODELS:
            cell = data.get((g, mo))
            if not cell:
                continue
            vals = {label: pick(cell, suf) for label, suf in COLS}
            spec = max([v[0] for v in (vals["grand"], vals["grandmo"]) if v] or [float("nan")])
            def r(v):
                return f"{v[0] * 100:13.2f}" if v else "          nan"
            mixreg = f"{(spec - vals['grandmix'][0]) * 100:8.2f}" if vals["grandmix"] else "     nan"
            p2reg = f"{(spec - vals['grand2pass'][0]) * 100:8.2f}" if vals["grand2pass"] else "     nan"
            arb = "-"
            p2 = vals["grand2pass"]
            if p2:
                d = p2[4] + p2[5]
                arb = f"{p2[4]}/{d}={100.0 * p2[4] / d:.0f}%" if d else "-"
            print(f"{mo:>22} | " + " | ".join(r(vals[label]) for label, _ in COLS) +
                  f" | {spec * 100:9.2f} | {mixreg} | {p2reg} | {arb}")
        print()

if __name__ == "__main__":
    main()
