# Random equations with FEC-like properties — search report

Branch `experiments/randfec` (from lzply main `b27b345`). Research only:
nothing here touches lzply core. Program: `randfec/randfec.c` (C11,
stdlib only, `-O2`), driver scripts `run_sweep*.sh`, raw logs
`results/sweep*-*.log`. All numbers below come from those logs.

## What "FEC-like" means here (measured, not asserted)

For a code with n codeword bits, k data bits, r parity bits (n = k+r):

- `d_min` — minimum Hamming distance between distinct codewords.
  Linear codes: exact by Gray-code enumeration (k <= 25). Nonlinear:
  exact pairwise distance (k <= 10). Large k: low-weight-message
  enumeration (`verify`, exact whenever d_min <= 6) plus syndrome
  certification (all weight-<=t errors have distinct nonzero syndromes
  <=> d_min >= 2t+1).
- `t = floor((d_min-1)/2)` — random-error correction radius.
- `b_max` — longest burst length such that *every* burst pattern of
  length <= b_max has a distinct nonzero syndrome (the union over
  lengths matters: Hamming(7,4) has b_max = 1, not 2, because a
  length-1 burst aliases a length-2 burst).
- `A_dmin` — number of minimum-weight codewords (tie-breaker).
- Encode throughput, table-driven CRC where applicable.

Baselines on the same harness, same (n,k): CRC-16/CCITT-FALSE
shortened, BCH shortened (generator polys from `bch_polys.h`,
ids 0x0001..0x0004), RS quoted analytically (byte-symbol code).

## Headline result

**Random CRC polynomials win. Everything else tried does not.**

Random generator polynomials of degree r, scored exactly, beat the
shortened-BCH and CRC-16 baselines at every block size tested from
n=16 to n=64. ROT/XOR mixes, product codes, and nonlinear hybrids
all lose to plain random cyclic codes at the same (n,k). No new
system was found that beats random cyclic codes, so nothing is
proposed for integration on distance grounds. (RS keeps its niche:
see below.)

## Winners — random cyclic codes (family `cyclic`)

| n | k | r | best g | d_min | t | b_max | baseline at same (n,k) |
|---|---|---|--------|-------|---|-------|------------------------|
| 16 | 8 | 8 | 0x1d7 | 5 | 2 | 3 | BCH m8t1: 3/1 |
| 24 | 16 | 8 | 0x1f9 | 4 | 1 | 3 | BCH m8t1: 3/1 |
| 24 | 12 | 12 | 0x1343 | 6 | 2 | 6 | BCH m7t2 (r=14): 6/6 — same protection, 2 fewer parity bits |
| 32 | 16 | 16 | 0x109b1 | 7 | 3 | 7 | BCH m8t2: 6/6; CRC-16: 4/5 |
| 32 | 24 | 8 | 0x1e3 | 4 | 1 | 3 | BCH m8t1: 3/1 |
| 64 | 48 | 16 | 0x14669 | 6 | 2 | 6 | BCH m8t2: 5/6; CRC-16: 4/5 |
| 64 | 56 | 8 | 0x1cb | 4 | 1 | 2 | BCH m8t1: 3/1 |

Hit rates (random draws reaching the best d_min): n=16 r=8: 28/2000
reach 5; n=24 r=12: 486/2000 reach 6; n=32 r=16: 14/1000 reach 7;
n=64 r=16: 28/200 reach 6; n=64 r=8: 34/100 reach 4. Good random
codes are common, not rare — this is the Gilbert–Varshamov bound
doing its job at short lengths, where BCH's long-block structure is
wasted by shortening. Encode cost is unchanged: table-driven CRC,
~500 MB/s single-threaded scalar (measured), same as CRC-16.

Head-to-head against the product-code winners, same (n,k):
random cyclic reaches d_min 13 / b_max 11 at (35,8,r=27) and
d_min 12 / b_max 10 at (25,4,r=21).

## Rejects (with numbers)

- **ROT/XOR CRC** (`rotxor`, 11,000 candidates): never beats plain
  cyclic at the same (n,k), usually worse. n=32 r=16: best d_min 6
  vs cyclic 7. n=32 r=8: 836/1000 draws have d_min 2 (cyclic: 215),
  15/1000 are degenerate (d_min 1 — the state machine collapses).
  Expected in hindsight: rotations and XORs are linear over GF(2),
  so this family is a reparameterisation of linear codes; the
  rotation constraint only shrinks the fraction of good codes.
  Also ~50x slower to encode (bit-serial only, ~7 MB/s, no table
  form) for equal-or-worse distance.
- **Product codes, 2D/3D** (`product`, 1,850 configs): best d_min 9
  at (35,8,r=27) and (25,4,r=21), b_max 9/8. Random cyclic at the
  same (n,k) reaches d_min 13/12 and b_max 11/10. Burst bits per
  parity bit 0.33 vs 0.41 for cyclic. The 2x2x2 parity cube
  ([27,8], d_min 8) also loses to random cyclic at the same size.
  Only unmeasured virtue left: decoder simplicity (iterative
  row/column checks, no Berlekamp–Massey). The d_min formula
  (product of axis d_min) was verified against brute force on 1,460
  configs, 0 mismatches.
- **Nonlinear hybrids** (`nonlin`, ~2,800 candidates; kinds: odd
  multiply, add-message, add-byte-sum, nibble S-box, Fletcher):
  best d_min 4 at (16,8,8) vs linear 5; best 5 at (24,8,16) vs
  BCH 6 (b_max 2 vs 7). Fletcher at r=8 is degenerate (d_min 1:
  the nibble-truncated variant ignores the high nibble — a
  construction artifact, not a property of Fletcher); at r=16 its
  best is 3. Nonlinearity costs distance here; nothing tested
  beats the linear codes.
- **n=16, r=4**: all 2,000 random cyclic codes have d_min 2.
  Structural: every odd degree-4 polynomial divides x^m+1 for
  some m <= 15, so a weight-2 codeword always exists.
- **RS is not beaten, it is complemented.** RS(4,2) corrects an
  aligned 2-byte burst with 16 parity bits = 1.00 burst-bit per
  parity-bit; the best cyclic code at n=32 r=16 manages 7/16 =
  0.44. RS still wins on aligned byte bursts; random cyclic wins
  on scattered-bit correction (t=3 bits vs RS t=1 byte) and on
  d_min. Different niches.

## Scaling: reuse fails, fresh search works

Reusing a small-block winner at n=64 regresses hard (verified
exactly with lowmsg + syndrome certification):

| poly | d_min at home size | d_min at n=64 | BCH at n=64, same r |
|------|--------------------|---------------|---------------------|
| 0x1d7 (r=8) | 5 @ n=16 | 2 | 3 |
| 0x1343 (r=12) | 6 @ n=24 | 4 | 5 (r=14) |
| 0x109b1 (r=16) | 7 @ n=32 | 5 | 5 |

But searching *at* n=64 recovers the edge: random search at
n=64 finds d_min 6 (r=16, vs BCH 5) and d_min 4 (r=8, vs BCH 3).
Lesson: the good codes are size-specific; search at the size you
deploy, do not carry polynomials up.

## Methodological findings (bugs caught by the harness itself)

- Random-sampling d_min at large k is unreliable: sampled d_min
  said 13 for the n=64 r=8 winner while the true d_min is 2
  (rare low-weight codewords are missed). Fixed with
  low-weight-message enumeration (exact when d_min <= 6) and
  syndrome certification; `verify` brackets d_min from both sides.
  Two sampled n=64 sweeps were thrown out and redone.
- Burst correction must test the *union* of burst syndromes over
  all lengths <= b, not each length separately (Hamming(7,4)
  b_max is 1, not 2).
- Greedy-descent d_min search must forbid walking to the zero
  codeword (m=0).
- Self-test: 9/9 pass (CRC-16 check value 0x29B1, rotxor==cyclic
  at zero params, product d_min formula vs brute force, shortened
  BCH meets designed distance, Hamming(7,4), single parity).

## Candidate counts

| family | candidates evaluated |
|--------|---------------------|
| cyclic (random CRC) | ~12,200 (10,000 @ n<=32, 600 head-to-head, 300 @ n=64 lowmsg, plus baselines/verifies) |
| rotxor | 11,000 |
| product (2D/3D) | 1,850 configs |
| nonlin | ~2,800 |
| **total** | **~27,500** |

## Reproduce

```
cd randfec && make && ./randfec selftest   # 9/9 pass
./randfec baseline
bash run_sweep.sh all    # stage 1: n<=32, all families (~3 min)
bash run_sweep2.sh       # stage 2: exact k=24, head-to-head, scale
bash run_sweep3.sh       # stage 3: verify/scale-up bracket
bash run_sweep4.sh       # stage 4: baselines @ n=64, nonlin r=16
bash run_sweep5.sh       # stage 5: search AT n=64 (lowmsg)
./randfec verify cyclic g=0x109b1 r=16 n=32 W=6 tmax=4
```

## Conclusion for integration

No candidate beats or genuinely complements the baselines in a way
that justifies new lzply machinery. The one actionable finding is
narrow and cheap: **at short block sizes, a randomly-searched CRC
polynomial beats the shortened-BCH polynomials lzply currently
uses** (e.g. d_min 7 vs 6 at n=32 r=16, d_min 5 vs 3 at n=16 r=8),
at identical encode cost (table-driven CRC) — but the decoder
would still be Berlekamp–Massey, and the win is one extra
correctable bit at small sizes. Whether that is worth a BCH-poly
swap is a separate decision; this job makes no integration change.
