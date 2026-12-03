#!/usr/bin/env python3
"""fit.py - fit a Gilbert 2-state burst channel to real lzply damage.

Usage: fit.py <orig> <corrupt> <name> [--outdir DIR]

Reads orig vs corrupt archives, takes the XOR as the channel error
pattern on the stored BCH codeword bits, and:
  1. reports observed statistics (BER, lag-k P(11) joints, mean 1-run
     / 0-run, max 1-run, window-weight histograms for w=32/64),
  2. fits a Gilbert model (a=P(G->B), b=P(B->G), p0=flip prob in G,
     q1=flip prob in B) by matching 5 moments (BER + lag-1/2/4/8
     P(11)) computed exactly from the 4-state (state,bit) chain,
     via random-restart coordinate descent in transformed space,
  3. writes <outdir>/<name>.json with observed stats + fitted params
     (and prints a one-line FIT line for fit_params.h).

Moment formulas: Y=(state,bit) is a 4-state chain with transition
P_Y[(s,x),(s',x')] = T[s,s'] * e_{s'}(x'), stationary piY(s,x) =
pi_s * e_s(x). BER = sum piY(.,1). P11(lag k) = piY' D1 P_Y^k D1 1.
Mean 1-run = BER / (BER - P11(1)); mean 0-run = (1-BER) / (BER - P11(1)).
Validation against simulation is done separately by gilsim.c, which
prints the same statistics for the fitted parameters.
"""
import sys, os, json, math
import numpy as np

def stats_of(bits):
    n = len(bits)
    ber = float(bits.mean())
    j = {}
    for k in (1, 2, 4, 8, 64, 256):
        j[k] = float((bits[:-k] & bits[k:]).mean()) if n > k else 0.0
    # run lengths: pad with 0 both ends; a run starts at padded index
    # bnd+1 where d[bnd] != 0; runs[0] and runs[-1] touch the pads.
    padded = np.concatenate(([0], bits, [0])).astype(np.int8)
    d = np.diff(padded)
    bnd = np.flatnonzero(d != 0)
    starts_p = np.concatenate(([0], bnd + 1))
    ends_p = np.concatenate((bnd + 1, [len(padded)]))
    lens = ends_p - starts_p
    vals = padded[starts_p]
    # drop the two pad-touching runs (first and last); negligible count
    if len(lens) > 2:
        lens, vals = lens[1:-1], vals[1:-1]
    r1 = lens[vals == 1]
    r0 = lens[vals == 0]
    def whist(W):
        nw = n // W
        w = bits[:nw * W].reshape(nw, W).sum(axis=1)
        hist = [(float((w == i).mean())) for i in range(9)] + [float((w >= 9).mean())]
        return hist, float((w > 2).mean()), float((w > 4).mean())
    h32, p32gt2, p32gt4 = whist(32)
    h64, p64gt2, p64gt4 = whist(64)
    return {
        "nbits": int(n), "ber": ber,
        "lag1": j[1], "lag2": j[2], "lag4": j[4], "lag8": j[8],
        "lag64": j[64], "lag256": j[256],
        "meanrun1": float(r1.mean()) if len(r1) else 0.0,
        "meanrun0": float(r0.mean()) if len(r0) else 0.0,
        "maxrun1": int(r1.max()) if len(r1) else 0,
        "nrun1": int(len(r1)), "nrun0": int(len(r0)),
        "win32_hist": h32, "win32_pgt2": p32gt2, "win32_pgt4": p32gt4,
        "win64_hist": h64, "win64_pgt2": p64gt2, "win64_pgt4": p64gt4,
    }

def model_moments(a, b, p0, q1):
    f = a / (a + b)
    pi = np.array([1 - f, f])
    T = np.array([[1 - a, a], [b, 1 - b]])
    e1 = np.array([p0, q1])          # P(bit=1 | state)
    # Y order: (G,0),(G,1),(B,0),(B,1)
    PY = np.zeros((4, 4))
    for s in range(2):
        for sp in range(2):
            PY[s * 2 + 0, sp * 2 + 0] = T[s, sp] * (1 - e1[sp])
            PY[s * 2 + 0, sp * 2 + 1] = T[s, sp] * e1[sp]
            PY[s * 2 + 1, sp * 2 + 0] = T[s, sp] * (1 - e1[sp])
            PY[s * 2 + 1, sp * 2 + 1] = T[s, sp] * e1[sp]
    piY = np.array([pi[0] * (1 - p0), pi[0] * p0, pi[1] * (1 - q1), pi[1] * q1])
    D1 = np.diag([0.0, 1.0, 0.0, 1.0])
    one = np.ones(4)
    ber = float(piY @ np.array([0.0, 1.0, 0.0, 1.0]))
    lags = {}
    for k in (1, 2, 4, 8, 64, 256):
        Ppow = np.linalg.matrix_power(PY, k)
        lags[k] = float(piY @ D1 @ Ppow @ D1 @ one)
    # mean run lengths from the renewal identity:
    # P(a 1-run starts) = BER - P11(1); mean 1-run = BER / that.
    pstart = max(ber - lags[1], 1e-12)
    return ber, lags, ber / pstart, (1.0 - ber) / pstart

def loss_of(theta, obs):
    # theta = (log a, log b, logit p0, logit q1)
    a = math.exp(theta[0]); b = math.exp(theta[1])
    p0 = 1.0 / (1.0 + math.exp(-theta[2]))
    q1 = 1.0 / (1.0 + math.exp(-theta[3]))
    if a >= 2 or b >= 2 or a <= 0 or b <= 0:
        return 1e9
    ber, lags, mr1, mr0 = model_moments(a, b, p0, q1)
    # Loss moments: BER + lag-1/2/4 joints + mean run lengths.
    # lag8 is REPORTED only, not fitted: fixed-length damage has a hard
    # cutoff (runs of exactly 8 bits give observed lag8 ~= 0) while any
    # geometric Gilbert model with mean burst 8 gives lag8 ~= 0.34*BER;
    # including it lets a ~0 observed moment veto the right burst length.
    # lag64/256 likewise (tail behaviour beyond the GRAND guess-list
    # horizon of 12 bits). Mean-run terms use squared-count weights:
    # a 1-sample mean (e.g. 2 runs in the whole file) carries ~no
    # information about the mean and must not steer the fit.
    w1 = min(1.0, obs["nrun1"] / 30.0) ** 2
    w0 = min(1.0, obs["nrun0"] / 30.0) ** 2
    terms = [
        ((ber - obs["ber"]) / max(obs["ber"], 1e-4)) ** 2,
        ((lags[1] - obs["lag1"]) / max(obs["lag1"], 0.02 * obs["ber"])) ** 2,
        ((lags[2] - obs["lag2"]) / max(obs["lag2"], 0.02 * obs["ber"])) ** 2,
        ((lags[4] - obs["lag4"]) / max(obs["lag4"], 0.02 * obs["ber"])) ** 2,
        w1 * ((mr1 - obs["meanrun1"]) / max(obs["meanrun1"], 2.0)) ** 2,
        w0 * ((mr0 - obs["meanrun0"]) / max(obs["meanrun0"], 50.0)) ** 2,
    ]
    return sum(terms)

def fit(obs):
    rng = np.random.default_rng(12345)
    inits = [
        (math.log(0.001), math.log(0.125), -7.0, 2.0),
        (math.log(0.01), math.log(0.25), -6.0, 0.0),
        (math.log(0.05), math.log(0.5), -5.0, 0.0),
        (math.log(0.5), math.log(0.5), -4.0, -1.0),
        (math.log(0.0002), math.log(0.05), -8.0, 3.0),
        (math.log(0.002), math.log(0.5), -6.0, 2.0),
    ]
    # data-driven init: b ~ 1/meanrun1, a ~ 1/meanrun0
    mr1 = max(obs["meanrun1"], 1.5); mr0 = max(obs["meanrun0"], 2.0)
    inits.append((math.log(1.0 / mr0), math.log(1.0 / mr1), -6.0, 1.0))
    # iid init: p0 = q1 = BER (states indistinguishable)
    ber0 = max(min(obs["ber"], 0.4), 1e-5)
    lp = math.log(ber0 / (1.0 - ber0))
    inits.append((math.log(0.5), math.log(0.5), lp, lp))
    def descend(th):
        th = list(th); L = loss_of(th, obs)
        step = [0.7, 0.7, 1.0, 1.0]
        for _ in range(400):
            improved = False
            for i in range(4):
                for sgn in (1, -1):
                    cand = list(th); cand[i] += sgn * step[i]
                    cand[0] = min(max(cand[0], math.log(1e-8)), math.log(1.5))
                    cand[1] = min(max(cand[1], math.log(1e-8)), math.log(1.5))
                    cand[2] = min(max(cand[2], -13.0), 13.0)
                    cand[3] = min(max(cand[3], -13.0), 13.0)
                    Lc = loss_of(cand, obs)
                    if Lc < L - 1e-12:
                        th, L = cand, Lc; improved = True
            if not improved:
                step = [s * 0.5 for s in step]
                if max(step) < 1e-4:
                    break
        return th, L
    best, bestL = None, 1e18
    for init in inits:
        th, L = descend(init)
        # basin hopping: random log-space kicks, re-descend, keep best
        for _ in range(12):
            kick = [th[0] + rng.normal(0, 0.8), th[1] + rng.normal(0, 0.8),
                    th[2] + rng.normal(0, 1.5), th[3] + rng.normal(0, 1.5)]
            kick[0] = min(max(kick[0], math.log(1e-8)), math.log(1.5))
            kick[1] = min(max(kick[1], math.log(1e-8)), math.log(1.5))
            kick[2] = min(max(kick[2], -13.0), 13.0)
            kick[3] = min(max(kick[3], -13.0), 13.0)
            th2, L2 = descend(kick)
            if L2 < L:
                th, L = th2, L2
        if L < bestL:
            bestL, best = L, list(th)
    a = math.exp(best[0]); b = math.exp(best[1])
    p0 = 1.0 / (1.0 + math.exp(-best[2]))
    q1 = 1.0 / (1.0 + math.exp(-best[3]))
    return {"a": a, "b": b, "p0": p0, "q1": q1, "f": a / (a + b),
            "mean_burst": 1.0 / b, "mean_gap": 1.0 / a, "loss": bestL}

def main():
    orig_p, corr_p, name = sys.argv[1], sys.argv[2], sys.argv[3]
    outdir = sys.argv[4] if len(sys.argv) > 4 else "."
    with open(orig_p, "rb") as f: orig = np.frombuffer(f.read(), dtype=np.uint8)
    with open(corr_p, "rb") as f: corr = np.frombuffer(f.read(), dtype=np.uint8)
    assert len(orig) == len(corr), "size mismatch"
    xor = np.bitwise_xor(orig, corr)
    bits = np.unpackbits(xor).astype(np.uint8)
    obs = stats_of(bits)
    if obs["ber"] == 0.0:
        print(f"FIT name={name} NO ERRORS (ber=0)")
        return 0
    par = fit(obs)
    ber_m, lags_m, mr1_m, mr0_m = model_moments(par["a"], par["b"], par["p0"], par["q1"])
    res = {"name": name, "observed": obs, "fitted": par,
           "model_moments": {"ber": ber_m, "lag1": lags_m[1], "lag2": lags_m[2],
                             "lag4": lags_m[4], "lag8": lags_m[8],
                             "lag64": lags_m[64], "lag256": lags_m[256]},
           "model_meanrun1": mr1_m,
           "model_meanrun0": mr0_m}
    os.makedirs(outdir, exist_ok=True)
    with open(os.path.join(outdir, name + ".json"), "w") as f:
        json.dump(res, f, indent=1)
    print(f"FIT name={name} nbits={obs['nbits']} ber={obs['ber']:.6g} "
          f"lag1={obs['lag1']:.6g} lag2={obs['lag2']:.6g} lag4={obs['lag4']:.6g} lag8={obs['lag8']:.6g} "
          f"lag64={obs['lag64']:.6g} lag256={obs['lag256']:.6g} "
          f"meanrun1={obs['meanrun1']:.3f} meanrun0={obs['meanrun0']:.1f} maxrun1={obs['maxrun1']} "
          f"win32_Pgt2={obs['win32_pgt2']:.4f} win32_Pgt4={obs['win32_pgt4']:.4f}")
    print(f"  PARAMS a={par['a']:.6g} b={par['b']:.6g} p0={par['p0']:.6g} q1={par['q1']:.6g} "
          f"f={par['f']:.6g} mean_burst={par['mean_burst']:.2f}bits mean_gap={par['mean_gap']:.1f}bits loss={par['loss']:.4g}")
    print(f"  MODEL  ber={ber_m:.6g} lag1={lags_m[1]:.6g} lag2={lags_m[2]:.6g} lag4={lags_m[4]:.6g} lag8={lags_m[8]:.6g} "
          f"lag64={lags_m[64]:.6g} lag256={lags_m[256]:.6g} "
          f"meanrun1={res['model_meanrun1']:.3f} meanrun0={res['model_meanrun0']:.1f}")
    print(f"FITPARAMS {name} {par['a']:.10g} {par['b']:.10g} {par['p0']:.10g} {par['q1']:.10g}")
    return 0

if __name__ == "__main__":
    sys.exit(main())
