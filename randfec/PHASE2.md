# Phase 2 — decoder-centric FEC comparison + GPU search

Branch `experiments/randfec` (from Phase 1 `828208c`). Research only:
nothing here touches lzply core. Programs: `p2.c` (CPU Monte Carlo:
GRAND / GRAND-MO / RLC / eBCH vs real BCH+BM), `cuda_dmin.cu`
(GPU d_min certification + mass sweep). Logs: `results/p2-matrix-*.log`,
`results/cuda-*.log`. Survivor lists: `results/cuda-sweep-*.txt`
(first 1000 lines in git; full lists on hot_house at
`/root/lzply-sweep-full/`, regenerable from the logged seed + command).

Fallback rule (user, Dec 2, 2026): if hot_house is unreachable for more
than 1 hour, relocate to hot_dallas from the latest pushed branch state
(CUDA pauses there, CPU work continues) and keep pushing.

## Method (p2.c)

Same (message, error) trial stream for every scheme in a group-model
cell, 10,000 trials per cell (blob: 5,000). Damage: iid scattered bit
flips (p=0.01, 0.03) and a Gilbert 2-state burst channel (mean burst
L=8/32, BER=0.01/0.03, plus a mix model with background p0=0.002).
GRAND = hard-decision, weight-ordered noise guesses (ML within a
1M-guess budget, weight <= 4). GRAND-MO = guesses ordered by Markov
burst-model likelihood (Viterbi-scored; bursts <= 12 + weight <= 4).
BM baseline is the REAL lzply decoder (`../bch.c`, `bch_decode_block`).
Repair rate = fraction of trials returning exactly the transmitted
codeword; miscorrections counted separately.

Groups: g1 (24,16,8) BCH m8t1 vs CRC 0x1f9 vs RLC; g2 (32,16,16) BCH
m8t2 vs CRC 0x109b1 vs RLC vs eBCH (g*(x+1), r=17); g3 (30,16,14) BCH
m7t2; g4 (64,48,16) BCH m8t2 vs CRC 0x14669 vs RLC; g5 (24,12,12) CRC
0x1343 vs RLC; blob (384 data bits, 384 parity bits): one BCH block
D=48 t=32 m=12 vs 24x CRC(32,16,16)+GRAND-MO vs 24x RLC+GRAND-MO vs
24x BCH+BM, damage drawn over the whole 768-bit stream.

## Milestone 1 results — the decoder was the limit, not the code

1. **BCH+GRAND beats BCH+BM everywhere, by +1.6 to +13.5 points.**
   Same poly, same (n,k,r), only the decoder changes. Examples (repair
   rate, 10k trials): g1 scat p=0.03: BM 82.96% -> GRAND 92.11%.
   g2 scat p=0.03: 93.07% -> 99.38%. g3 scat p=0.03: 93.88% ->
   98.63%. g4 scat p=0.03: 69.50% -> 83.01%. This answers shortlist
   #3's control question: at short blocks the BCH *decoder* was the
   limit. (Caveat: GRAND's guess budget explodes with n; see #7.)
2. **The BCH-poly swap buys nothing under an ML decoder.** CRC+GRAND
   vs BCH+GRAND at the same (n,k,r): within +/-0.35 points at n<=32
   (g2 scat p=0.03: CRC 99.47% vs BCH 99.38%; burst L8 BER 0.03: CRC
   97.48% vs BCH 91.78% is GRAND-MO, not GRAND). At (64,48,16) scat
   p=0.03 the searched CRC is WORSE: 79.96% vs BCH 83.01% (-3.05
   points, ~7 sigma). Phase 1's d_min edge (7 vs 6) does not survive
   the repair-rate test: d_min is a weak predictor; the weight
   spectrum decides. Task (a) is therefore a negative result: do not
   swap the poly on distance grounds.
3. **GRAND-MO is the burst winner, and a liability on iid errors.**
   Burst models: g1 L8 BER 0.03: BM 89.94% -> GRAND-MO 95.62%.
   g2 L8 BER 0.03: 89.78% -> 97.48%. g4 L8 BER 0.03: 81.23% ->
   93.92% (+12.7). g4 L8 BER 0.01: 93.30% -> 98.30%. But on iid
   errors GRAND-MO LOSES to plain GRAND by up to 13 points (g4 scat
   p=0.03: 70.00% vs 83.01%; g1 scat p=0.03: 81.49% vs 92.11%) --
   burst-first ordering miscorrects scattered errors. A practical
   decoder needs channel-matched ordering / model selection.
4. **RLCs do not beat searched CRCs.** Under GRAND-MO on bursts RLC
   ties CRC within +/-0.1 points everywhere (g2 L8 BER 0.03: RLC
   97.43% vs CRC 97.48%). On iid errors RLC is clearly worse (g5
   scat p=0.03: RLC 87.50% vs CRC+GRAND 98.71%; g2 scat p=0.03: RLC
   95.20% vs CRC+GRAND 99.47%) -- its low-weight codewords
   miscorrect. Shortlist #2 is a negative result at these sizes.
5. **eBCH (+1 parity bit) buys nothing measurable.** g2 scat p=0.01:
   99.99% vs 99.99%; p=0.03: 99.34% vs 99.38% (BCH+GRAND). Burst
   L8 BER 0.01: 97.35% vs 97.23%. The extra parity bit is spent on
   the overall-parity check, which ML decoding barely uses.
6. **Blob: one big BCH block beats 24 short blocks at equal parity,
   on all 6 models.** 384 data bits + 384 parity bits. Scat p=0.03:
   big-BCH+BM 96.78% vs CRC-blocks+GRAND-MO 46.26% vs RLC-blocks
   30.92% vs BCH-blocks+BM 17.00%. Burst L8 BER 0.01: 96.38% vs
   83.92% vs 83.92% vs 48.04%. Burst L32 BER 0.01: 91.74% vs 85.14%.
   Mix: 94.36% vs 84.62%. Short blocks fragment the parity budget
   (all 24 must survive: 0.97^24 ~= 0.48) and a burst landing inside
   one 32-bit block overwhelms it, while the big block pools t=32
   across the whole blob. The deployed big-block structure is right;
   a short-block architecture is a dead end at equal overhead.
   (Note: GRAND-MO still rescues the short blocks relative to
   short-block BM: 56.56% vs 9.36% at burst L8 BER 0.03.)
7. **GRAND is infeasible at deployed sizes.** Matching BM's t=32 at
   n=32768 (D=4096, t=8: m=16, r=128) would need enumerating
   weight<=8 patterns, C(32768,8) ~ 1e33 guesses. GRAND/GRAND-MO
   are viable only at n <= ~128. Any GRAND adoption in lzply would
   need a short-block format change, which #6 rules out on
   repair-rate grounds at equal overhead.

## Milestone 1 results — CUDA mass search

`cuda_dmin.cu`: one block per candidate; weight<=t syndromes into a
per-block epoch-tagged hash table (no clearing between candidates).
GPU vs CPU cross-check: 0 mismatches at (64,16), (128,24), (96,32).
Measured speedups, same (n,r,t), GPU vs sort-based CPU reference:
(64,16,t=2) 160x (1.48M vs 9.2k cands/s); (64,32,t=3) 166x (61k vs
367/s); (96,24,t=2) 30x (116k vs 3.8k/s); (96,32,t=3) 96x (8.5k vs
88/s); (128,24,t=2) 39x (78k vs 2.0k/s). 7M+ valid candidates swept.

Sweeps, 10^6 random cyclic candidates each (pass = d_min certified):
| n | r | t | pass rate | d_min |
|---|---|---|-----------|-------|
| 64 | 16 | 2 | 40.28% | >=5 |
| 64 | 32 | 3 | 99.72% | >=7 |
| 96 | 24 | 2 | 97.96% | >=5 |
| 96 | 32 | 3 | 97.64% | >=7 |
| 128 | 24 | 2 | 95.32% | >=5 |
| 128 | 16 | 2 | 0.97% | >=5 |
| 128 | 32 | 3 | 90.20% | >=7 |
| 128 | 16 | 3 | 0 / 10^6 | >=7 none |

Exact d_min probes (first 20 survivors, CPU t=3/t=4 certification):
(128,112,16) t=2 survivors: 0/20 pass t=3 -- all d_min exactly 5,
no d_min-6 code at (128,112,16) in the sample; BCH m8t2's d_min 5
is not beaten at the same parity at n=128. (96,64,32) and
(128,96,32) t=3 survivors: 0/20 pass t=4 -- all d_min exactly 7.
Good codes are common at r=24/32 and n<=128; the ceiling in the
samples is d_min 7 at r=32, d_min 5 at (128,112,16).

Bugs caught: (1) 64-bit shift overflow in single-bit syndrome
computation for n>64 (`(1ULL<<j)<<r` with j+r>=64) silently
duplicated syndromes and failed every candidate -- invalidated the
first round of n>64 sweeps; fixed with an x^m mod g linear
recurrency, regression-checked (same seeds reproduce the valid n=64
rates: 40.28%, 99.72%). (2) Blob buffer overflow in p2.c
(`enc[80]` for an 88-byte BCH block) corrupted the model name in
the log and made scheme-A blob numbers unreliable; fixed (D=48,
buffers 128) and reran. (3) OOM: 6 concurrent sweeps x 2.15 GB
pool > 12 GB -- run at most 5 concurrently.

## Not started

- RaptorQ outer layer (file-level experiment, shortlist #4 alt).
- Short LDPC protograph (conditional on a manufactured reliability
  signal; none built yet).
- GRAND-MO with a burst model fitted to real lzply damage (current
  models are assumed Gilbert parameters, not fitted).
- No article: per instructions, the user reviews before any publish.
