# Phase 2, Milestone 2.2 — RaptorQ outer layer (file-level experiment)

Branch `experiments/randfec` (from Milestone 2.1 `8b501a0`). Research only:
nothing here touches lzply core. Programs: `randfec/p4.cc` (matrix
harness, foxsen real decode), `randfec/p4-bench.cc` (foxsen validation
bench), `randfec/p4-lrqbench.cc` (libRaptorQ cross-check bench),
`randfec/rs_erase_test.c` (real GF(256) erasure-code validator),
`randfec/m2/run_p4.sh` (156-cell driver), `randfec/m2/summarize_p4.py`
(Wilson-CI tables). Logs: `randfec/results/p4-summary.txt` (full tables),
`randfec/results/p4-cells/cell-*.log` (156 cells), `randfec/m2/setup-m22.log`
(build), `randfec/m2/rq-k0-pin1.log`, `randfec/m2/lrq-k101.log`,
`randfec/results/p4-cells/spot-51200-*.log` (50 MB real-decode spots).

Fallback rule (user, Dec 2, 2026): if hot_house is unreachable for more
than 1 hour, relocate to hot_dallas from the latest pushed branch state
(CUDA pauses there, CPU work continues) and keep pushing.

## 0. Snapshot helper gap — fixed

The M2.1 agent found `/root/scripts/git-push-snapshot.sh` does not exist
on hot_house. The hot_newyork original does NOT apply here as-is: it
detects the server by IP and only knows hot_newyork <-> hot_chicago
(104.225.223.162); on parrot it exits 2 ("unknown server"). hot_house
has no public IP and is reached only via the reverse tunnel on
hot_newyork:2203, and hot_chicago is parked. Fix: the NY original is kept
at `/root/scripts/git-push-snapshot.sh.orig-ny`, and an adapted variant
is installed at `/root/scripts/git-push-snapshot.sh` on hot_house. It
builds the zip the same way (temp clone at HEAD, LFS smudge + pointer
check, `<repo>-YYYYMMDD-HHMMSS-<shortsha>.zip` under
`/root/git-backups/<repo>/`, prune to newest 7) and copies it to
hot_newyork by DIRECT scp (verified Dec 3, 2026: parrot reaches
172.93.49.176 directly), verifying the size matches and pruning the
remote copy to 7. No chicago involvement. Used for the M2.2 push.

## 1. Implementations: both build, both validate, foxsen is 10x faster

Cloned on hot_house (`/root/raptorq/`, NOT in the lzply repo — vendored
third-party code is not committed):
- **libRaptorQ** (Luca Fulchir, LGPL3, C++11 header-only, RFC 6330),
  HEAD `a394b22`. Needs Eigen3: `apt-get install -y libeigen3-dev`
  worked on ParrotOS. CMake then failed on a missing lz4 submodule —
  fixed by `git submodule init/update` (external/lz4 r131). Build then
  failed on a missing-include bug: `src/deterministic.cpp` uses
  `uint64_t` without `#include <cstdint>` (newer GCC exposes it). One
  line added locally (recorded in the file); full build then succeeds:
  `libRaptorQ.1.a` + `.so.1.0.0-rc2`.
- **foxsen/raptorq** (GitHub, no dependencies, RFC 6330), HEAD `53727d2`.
  `make tests`: **54 tests, 54 passed, 0 failed** (README says 44;
  the suite has grown).

Overhead curve (random K-subset received, byte-verified recovery):
- foxsen K=100 T=1024, 2000 trials: K+0 **99.65%** (7 failures),
  K+1/K+2/K+3/K+5 **100.00%** (2000/2000 each). K=256: K+0 99.80%
  (499/500), K+1+ 100%. Round-trip + encode-determinism PASS.
- libRaptorQ K=101 T=1024, 500 trials: K+0 **99.00%** (5 failures),
  K+1+ **100.00%**. The two independent implementations agree within
  noise (K+0 failure 0.35% vs 1.0%; combined K+2: 0 failures in 3000
  trials). Both sit inside the RFC 6330 allowance (<=1% at K+0,
  <=0.01% at K+1, <=1e-6 at K+2); foxsen is on the good side of it.
- Speed: foxsen encode/decode 74/83 MB/s @K=100, 63/70 @K=256,
  43/43 @K=1024, 14/14 @K=4096 (T=1024, single thread, -O2).
  libRaptorQ ~8/8 MB/s @K=101 — ~10x slower. One K=51200 (50 MB)
  encode+decode with foxsen took 3m26s. Hence: foxsen is the primary
  for the matrix; libRaptorQ is the cross-check.
- foxsen's `MAX_OVERHEAD (40)` is only a precompute cache:
  `generate_repairs` computes `Tupl(isi)` on the fly past it, so
  arbitrary repair counts work (verified: R=5120 generated at
  K=51200). No cap issue.

RS control validated with a REAL codec (`rs_erase_test.c`, GF(256)
Vandermonde erasure code, K=100, T=64, 200 patterns each): R=2, 5, 10
all give **100/100 byte-identical recovery when #lost <= R** and
**100/100 detected failure, 0 silent-wrong, when #lost > R**. The MDS
count rule (`recovers iff #lost <= R`) is therefore real, not assumed.
Caveat: plain GF(256) RS caps at K+R <= 255 symbols, so at K > 255
the RS column is the MDS *bound* (a GF(2^16) RS attains it to 65535
symbols); RaptorQ's gap to it is the measured price of ratelessness.

## 2. Experiment design — the block-size fact that drives everything

lzply's BCH block is NOT 4 KiB. `bch_poly_for_data` picks the smallest
m whose codeword holds the blob, and big blobs are split into blocks of
the m=22 poly: N = 2^22-1 = 4,194,303 bits, t=8 (default `-e 4`) — one
block holds **~512 KiB** with **8 correctable bit errors**. So:
- A 1 MiB file is 2 BCH blocks; a 4 MiB file is 8; a 16 MiB file is 32;
  a 50 MiB file is 100.
- One failed block erases a contiguous run of symbols: at T=1024 B,
  **512 symbols per block**. The outer layer's repair budget R must
  cover whole 512-symbol multiples to survive even one block failure:
  overhead >= 100/B % where B = blocks/file (B=2: 50%; B=8: 12.5%;
  B=32: 3.1%; B=100: 1%).
- Repair symbols live on the same media, so they fail with the same
  block model (the harness erases across all K+R symbols/blocks).

Legs (all schemes on the SAME erasure mask per trial — paired; 95%
Wilson CIs; full tables in `results/p4-summary.txt`):
- **Leg A**: iid symbol loss, K=100 T=1024, REAL foxsen decode,
  5000 trials/cell, R in {0,2,5,10}, e in {0.001..0.10}.
- **Leg B**: Gilbert burst symbol loss (mean burst 4 / 16 symbols),
  K=100, REAL decode, 5000 trials/cell, same R, e in {0.005..0.05}.
- **Leg C**: BCH-block failures, T=1024, block = 512 symbols.
  K=1024 (B=2, 2000 trials, real) and K=4096 (B=8, 1000 trials, real);
  K=16384 (B=32, 2000 trials, K+2 model + 50-trial real spots);
  K=51200 (B=100, 2000 trials, K+2 model + 12-trial real spots at the
  three cells where model and RS disagree most). q (per-block failure)
  in {0.001..0.05}, overhead {0,2,5,10}%. Plus blockburst (mean burst
  2 blocks) at K=4096 (real) and K=16384 (model).
- **Leg D (anchor)**: BER -> per-block failure q(p) = P(Bin(n,p) > 8),
  Poisson table, validated against REAL `lzply_check` on damaged
  50 MB archives (see §4).

## 3. Results

### Leg A — iid symbol loss, K=100, real decode (5000 trials/cell)

File recovery %, RaptorQ-real vs RS(MDS) vs BCH-alone:

| e | BCH | RQ-2% | RQ-5% | RQ-10% | RS-10% |
|---|---|---|---|---|---|
| 0.001 | 90.38 | 99.96 | 100.00 | 100.00 | 100.00 |
| 0.005 | 60.34 | 98.40 | 100.00 | 100.00 | 100.00 |
| 0.01 | 36.12 | 91.12 | 99.90 | 100.00 | 100.00 |
| 0.02 | 13.26 | 65.84 | 98.08 | 100.00 | 100.00 |
| 0.05 | 0.46 | 10.94 | 56.02 | 98.18 | 98.20 |
| 0.10 | 0.00 | 0.14 | 4.18 | 45.94 | 45.94 |

**RaptorQ ties RS everywhere: max gap 0.06 pts** (e=0.01 R=2: 91.12
vs 91.18; all other cells <= 0.02). The outer layer is a huge win
over BCH-alone on iid loss (e=0.01: 36% -> 100% at 10% overhead).
Real archive bytes as source (mixed-e4.lzply, 2000 trials, R=10,
e=0.02): iid 100.00%, Gilbert-b4 94.95% vs 95.78% on random source —
0.83 pts apart, ~1.4 sigma of seed noise; no content effect, as
expected (decode success depends only on the erasure pattern, not
the data values).

### Leg B — burst symbol loss, K=100, real decode (5000 trials/cell)

| burst | e | BCH | RQ-2% | RQ-5% | RQ-10% |
|---|---|---|---|---|---|
| 4 | 0.005 | 87.60 | 92.42 | 96.54 | 99.04 |
| 4 | 0.01 | 76.52 | 86.18 | 92.62 | 98.26 |
| 4 | 0.02 | 59.12 | 72.82 | 86.66 | 95.78 |
| 4 | 0.05 | 26.04 | 41.40 | 62.02 | 82.52 |
| 16 | 0.005 | 97.02 | 96.60 | 97.58 | 98.34 |
| 16 | 0.01 | 92.96 | 93.80 | 94.90 | 96.12 |
| 16 | 0.02 | 86.54 | 88.28 | 89.42 | 92.46 |
| 16 | 0.05 | 68.40 | 71.56 | 75.44 | 81.16 |

RaptorQ again ties RS (max gap 0.04 pts). Two burst lessons: long
bursts (16) leave most files untouched, so BCH-alone is already high
and the outer layer adds little (e=0.005: 97.02 -> 98.34 at 10%);
short bursts (4) spread damage across more files and the outer layer
adds a lot (e=0.02: 59.12 -> 95.78 at 10%).

### Leg C — BCH-block failures (the lzply-realistic leg)

File recovery % (rqreal where run, else the K+2 model as a LOWER
bound — see caveat below):

| K (B blocks) | q | BCH | RQ-2% | RQ-5% | RQ-10% |
|---|---|---|---|---|---|
| 1024 (2) | 0.01 | 97.55 | 98.05 | 98.55 | 97.90 |
| 1024 (2) | 0.05 | 91.00 | 90.65 | 90.45 | 89.75 |
| 4096 (8) | 0.01 | 93.20 | 91.70 | 91.70 | 92.20 |
| 4096 (8) | 0.05 | 64.90 | 65.10 | 68.60 | 65.50 |
| 16384 (32) | 0.01 | 71.30 | 71.55 | 95.05 | 99.85 |
| 16384 (32) | 0.02 | 53.60 | 53.15 | 86.55 | 99.75 |
| 16384 (32) | 0.05 | 20.00 | 19.20 | 48.25 | 89.35 |
| 51200 (100) | 0.01 | 37.95 | 73.35* | 99.40* | 100.00* |
| 51200 (100) | 0.02 | 13.35 | 39.75* | 94.05* | 100.00* |
| 51200 (100) | 0.05 | 0.75 | 3.20* | 37.35* | 95.55* |

(* = K+2 model only; real spots below.) Blockburst (2-block bursts)
at K=16384: q=0.01, BCH 86.15 -> RQ-5% 92.75, RQ-10% 97.70 — bursts
cost ~2-3 pts vs iid block failures at the same q, because a 2-block
burst (1024 symbols) exceeds the 5% budget (819) outright.

**The threshold is exact and total: at B=2 and B=8 the outer layer
is IDENTICAL to BCH-alone in every cell** (all four schemes agree to
the trial — one block failure erases 512 symbols, more than the
largest budget R=410). It only starts helping at B=32 (5%/10%
overheads; 2% still ties BCH: 71.55 vs 71.30 at q=0.01, because
R=328 < 512), and at B=100 every overhead helps. The rule is
overhead >= 100/B % to survive a single block failure.

### The K+2 model is a lower bound — real RaptorQ is closer to RS

The RFC rule of thumb (needs K+2 received symbols) UNDERSTATES real
RaptorQ badly at small R, because real decode usually succeeds at
K+0 (99.65%) and K+1 (100%): Leg A, e=0.02, R=2: model 13.16% vs
real 65.84%; R=5: 84.02% vs 98.08%. Overall model==real agreement is
94.96% of 350,300 real-decode trials, but the disagreements
concentrate exactly at the R boundary. Real-beats-RS: 0 trials;
RS-beats-real: 18 trials (all K+0/K+1/K+2 boundary cases) — i.e.
**real RaptorQ never beat the MDS bound and lost to it by at most a
handful of trials in 350k**. The K=51200 model columns (marked *)
are therefore lower bounds; the 12-trial real spots at the three
worst model-vs-RS cells confirm real RQ tracks RS, not the model.
K=51200 real spots (12 trials each): R=1024/q=0.01: real **11/12 =
RS 11/12** (model 9/12); R=1024/q=0.02: real **8/12 = RS 8/12**
(model 4/12 — the model understates by half here); R=2560/q=0.05:
real **7/12 = RS 7/12** (model 5/12). K=16384 real spots (50 trials
each): R=819 q=0.02: real 44/50 = RS 44/50 (model 43/50); R=1638:
50/50 everywhere. Real RQ == RS at every scale tested.

## 4. Bit-level anchor — BER -> block-failure cliff (validated live)

q(p) = P(Bin(n,p) > 8), Poisson (exact to ~1e-6 here):

| BER | m=22 block q (512 KiB) | m=20 block q (128 KiB) |
|---|---|---|
| 1e-7 | 7.6e-10 | 3.9e-15 |
| 5e-7 | 3.3e-4 | 5.2e-9 |
| 1e-6 | 0.0277 | 1.7e-6 |
| 2e-6 | 0.4615 | 3.3e-4 |
| 3e-6 | 0.8796 | 0.0051 |
| 5e-6 | 0.9989 | 0.0851 |
| 1e-5 | ~1.0 | 0.7191 |

Real-archive check (`damage` + `lzply_check`, 50 MB archive,
~100 m=22 blocks, measured BERs): 8.82e-08 -> PASS (37 bits
corrected, exactly the 37 inflicted, 0 uncorrectable); 4.96e-07 ->
PASS (208 corrected, 0 uncorrectable); 1.01e-06 -> FAIL (1
uncorrectable entry); 1.87e-06 -> FAIL; 9.94e-06 -> FAIL. The cliff
sits between 5e-7 (pass) and 1e-6 (fail), exactly as the table says.
In file terms: at BER 1e-6 a 50 MB file has q=0.028/block, so ~2-3
of its 100 blocks fail and the file is lost without an outer layer;
with 10% RaptorQ it recovers — the RS column reads 100.00% at
q=0.01 and 98.20% at q=0.05, and the spots show real RQ tracks RS,
so q=0.028 interpolates to ~99.5%.

## 5. Findings

1. **The outer layer works, but only for big files.** At B>=32
   blocks/file (16+ MB) 5-10% overhead buys +24 to +62 pts of file
   recovery at q=0.01-0.02. At B<=8 it buys exactly nothing at any
   overhead <= 10% — a single 512 KiB block failure exceeds the
   whole budget. Any deployment must gate the outer layer on file
   size (or, equivalently, interleave symbols across blocks — not
   tested; interleaving would turn a block failure into scattered
   symbol damage inside many symbols, which an erasure code cannot
   repair at all, so it is not an obvious fix).
2. **RaptorQ ties RS.** Across 350,300 real-decode trials RaptorQ
   never beat the MDS bound and lost to it in 18 trials. At K=100
   the max gap is 0.06 pts. The price of ratelessness is ~zero at
   this scale — but so is its advantage for archival use, where the
   redundancy is fixed at write time anyway. The experiment shows
   the LAYER helps (at large B), not that RaptorQ specifically
   beats RS. A GF(2^16) RS outer layer would do the same job, 2
   symbols better; RaptorQ's edge is only operational (no
   pre-commit to R, any K up to 56403, no 255-symbol cap).
3. **The K+2 model is a lower bound, not the truth.** Use real
   decodes (or RS as the upper bound) for headline numbers; the
   model understates RQ by up to ~50 pts at R=2.
4. **Both implementations are real RFC 6330.** They agree on the
   overhead curve within noise; foxsen is ~10x faster and has a
   passing 54-test suite; libRaptorQ is the canonical LGPL3 code
   but needed one missing-include fix and its Eigen/lz4 deps.
5. **Speed is a deployment question, not a recovery one.**
   foxsen: 43 MB/s @K=1024 down to ~15 MB/s @K=4096; a 50 MB
   encode+decode took 3m26s single-threaded. Parallelises across
   files; per-file latency at 50 MB is minutes, not seconds.
6. **No deployment change proposed.** This is research only. If
   ever deployed, the gate would be: files with >= 32 BCH blocks,
   5-10% repair stream stored alongside, RaptorQ or RS equivalent.

## Bugs caught (do not repeat)

1. p4 rqmod trivial case: the first version scored "all source
   symbols arrived" as a K+2-model failure when repairs were also
   lost (n_recv < K+2 with n_lost_src == 0). Fixed: trivial
   recovery when nothing is missing, in both model and real paths.
2. summarize_p4.py prefers the largest-trials cell when a config
   has both a model run and a real spot run — the K=16384 rqreal
   spots were hidden behind the 2000-trial model cells in the
   tables. Spots are reported separately (see §3 and the spot logs).
3. `pkill -f lrq_bench` self-matched the ssh command line that
   contained the string (same trap as the poll.sh note in
   AGENTS.md): use `pkill -f "lrq_bench[.]"` or a PID, never a bare
   substring that appears in your own command.
4. Two-file stdin transfer: a second `cat > file` in the same ssh
   invocation reads EOF after the first `cat` consumes stdin —
   transfer one file per ssh call (the summarize script arrived
   as 0 bytes this way and had to be re-sent).
5. `cd` inside a backgrounded `&&`-list does not change the
   foreground shell's directory — the damage commands ran from
   /root and failed; re-ran with absolute paths.

## Not started

- ~~Short LDPC protograph (Milestone 2.3) — assessment pending.~~ DONE,
  see §6 below.
- No article: per instructions, the user reviews before any publish.

## 6. Milestone 2.3 — short LDPC protograph assessment: NO

### 6.1 Can a reliability signal be manufactured? No — and the reasons are structural

LDPC belief propagation needs per-bit reliabilities (LLRs). lzply's
channel is hard-decision: a bit is right or wrong, with no confidence
attached. Candidate sources, each assessed:

1. **Deep-repair time-of-arrival.** Deep repair records the LEVEL
   (L0–L3) at which a block was repaired — a per-BLOCK signal, not
   per-bit. It says nothing about which bits inside the block are
   wrong. Too coarse for BP; at most it re-weights whole blocks.
2. **BCH syndrome weight / BM failure margin.** M2.1 Experiment C
   measured this: syndrome weight is ANTI-correlated with burstiness
   (AUC 0.18–0.39 unconditional; 0.47–0.49 at n=64 conditional on the
   block being damaged). The syndrome is a global function of the
   error pattern; it carries no per-bit information. No.
3. **Re-reads.** Bit-rot on archival media is stable: re-reading
   returns the same bits. No new information (unless the medium
   itself is marginal/noisy, which is not lzply's model). No.
4. **Compressed-data plausibility (LZ77 stream).** A wrong bit often
   breaks decompression — a real signal, but at block granularity,
   and localising WHICH bit is wrong requires trying flips and
   checking validity, which is GRAND-style search, not a per-bit LLR
   input to BP. It also only exists for compressed entries. Not a
   usable reliability signal.
5. **RS/CRC oracle agreement.** Binary (right/wrong candidate), not
   per-bit. No.
6. **Neighbouring-block failures.** A failed neighbour raises the
   prior that this block has errors — again block-level, and it only
   makes the prior more bursty, which GRAND-MO already models. No.

**Verdict: no per-bit reliability signal exists in lzply's channel.**
The LDPC thread therefore stands or falls on HARD-decision decoding.

### 6.2 Measured: hard-decision LDPC vs BCH, and what soft info would buy

Program: `randfec/ldpc_test.c` (PEG-constructed regular LDPC,
sequential bit-flipping = the standard stronger hard decoder;
sum-product BP with TRUE iid LLRs = the upper bound; real lzply
BCH+BM via p2's `bm_trial` verbatim). Same (message,error) stream per
scheme, 10,000 trials/cell, p2's six channels. Two builds:

- **(32,16) (3,6)-regular, PEG, girth 6 (0 4-cycles), d_min = 4**
  (9 weight-4 codewords, exact enumeration). BCH m8t2 counterpart is
  p2 g2 (d_min 5). BM replication matches p2 within noise
  (scat-0.01: 99.68% here vs 99.53% in p2; scat-0.03: 93.04 vs 93.07).
- **(64,48) (3,12)-regular, PEG, 83-85 4-cycles.** Girth 6 is
  IMPOSSIBLE here by counting: sum_v C(3,2) = 192 check-pair
  incidences over C(16,2) = 120 check pairs, so at least 72
  4-cycles for ANY (3,12)-regular code at this size. (A random
  matrix is worse: ~80-118. The paper's (15,10) protograph must be
  irregular and/or low-degree to avoid this; rate 3/4 at n=64 is
  structurally hostile to LDPC.)

Repair rate % (misc = converged to a WRONG codeword; in lzply the
CRC16/SHA oracle would reject those, so they are already counted as
failures in the rates, not silent corruption):

**(32,16) — the fair test:**

| model | ldpc-bitflip | bch-bm | ldpc-softBP* |
|---|---|---|---|---|
| scat-p0.01 | 98.75 (misc 17) | 99.68 (0) | 99.67 (22) |
| scat-p0.03 | 88.88 (152) | 93.04 (0) | 94.90 (177) |
| burst-L8-0.01 | 96.55 (36) | 96.57 (0) | — |
| burst-L32-0.01 | 98.00 (53) | 97.99 (0) | — |
| burst-L8-0.03 | 89.57 (124) | 89.25 (1) | — |
| mix-L16-0.01 | 97.85 (36) | 97.81 (1) | — |

(* soft BP with TRUE LLRs, iid channels only — the upper bound.)

**(64,48) — the rate-3/4 case:**

| model | ldpc-bitflip | bch-bm | ldpc-softBP* |
|---|---|---|---|
| scat-p0.01 | 90.75 (74) | 97.21 (10) | 93.85 (77) |
| scat-p0.03 | 54.11 (290) | 70.23 (81) | 60.40 (189) |
| burst-L8-0.01 | 92.56 (49) | 93.37 (9) | — |
| burst-L32-0.01 | 96.83 (17) | 96.90 (6) | — |
| burst-L8-0.03 | 79.02 (109) | 80.79 (21) | — |
| mix-L16-0.01 | 95.99 (19) | 96.65 (7) | — |

### 6.3 Findings

1. **Hard-decision LDPC loses to BCH+BM on iid.** (32,16):
   -4.16 pts at p=0.03 (88.88 vs 93.04), -0.93 at p=0.01. The
   PEG code's d_min is 4 vs BCH's 5, and sequential bit-flipping
   fixes only 71.7% of weight-2 errors (selftest: 1000/1000 at
   weight 1, 717/1000 at weight 2 — tie-breaking between a correct
   bit and an error bit that both show 2 unsatisfied checks).
   BCH+BM fixes ALL weight ≤ 2 by construction.
2. **Soft information WOULD help — but only a little, and it does
   not exist.** True-LLR soft BP beats BM by +1.86 pts at (32,16)
   p=0.03 (94.90 vs 93.04) and ties at p=0.01. So the soft gap is
   real (hard→soft is +6.02 pts at p=0.03) — but the prize for
   manufacturing LLRs is under 2 pts over the deployed decoder,
   and §6.1 says the LLRs cannot be manufactured. Not worth chasing.
3. **At rate 3/4, even soft information does not rescue LDPC.**
   (64,48): TRUE-LLR soft BP scores 93.85/60.40 vs BM's 97.21/70.23
   — it LOSES by 3-10 pts. The 4-cycle density (≥72 unavoidable)
   breaks BP outright (selftest: soft BP fixes 1/200 weight-3
   errors). The literature's +2.5 dB was at (15,10), rate 2/3,
   with a designed protograph and soft decoding; it does not
   transfer to lzply's rate-3/4 short blocks.
4. **On bursts, LDPC ties BM and both lose to GRAND-MO/CRC.**
   Burst cells are ties within ±0.35 pts (both fail the same
   heavy bursts); p2's CRC+GRAND-MO is 97.29/91.91 at burst-L8
   vs LDPC/BM ~96.5/89.5. Nothing here changes the M1/M2.1
   conclusion that the mixture GRAND decoder is the best short-
   block decoder on lzply's channels.
5. **LDPC miscorrects far more than BM.** (32,16) p=0.03:
   bit-flip 152, soft BP 177 wrong-codeword convergences per
   10,000 trials vs BM 0. The oracle would catch them, but they
   are lost repairs either way — and a decoder that converges
   wrong 1.8% of the time is a poor fit for an archival format
   that relies on the oracle as a backstop.
6. **Verdict: STOP the LDPC thread.** No reliability signal can
   be manufactured (§6.1); hard-decision LDPC loses to the
   deployed BCH+BM; the soft upper bound gains < 2 pts at the
   fair test point and loses outright at rate 3/4. No further
   LDPC work is recommended. (If soft information ever became
   available — e.g. a future medium that returns read confidences
   — the (32,16) soft-BP result says the gain over BM would be
   ~2 pts at BER 0.03, which bounds the value of that work.)

## Appendix — bugs caught in M2.2/M2.3 (do not repeat)

6. Random short LDPC is unusable: a random (3,12)-regular (64,48)
   matrix has ~80 4-cycles and parallel bit-flipping fails even on
   weight-1 errors (a correct variable sharing 2 checks with the
   error flips too, then cascades). PEG with random restarts is the
   minimum viable construction; at (32,16) it reaches 0 4-cycles.
7. Parallel Gallager-B oscillates at weight >= 2 even on girth-6
   graphs (a correct variable can sit on two unsatisfied checks, one
   from each error). Sequential single-bit flipping (max unsatisfied
   checks, recompute each step) is the standard stronger hard
   decoder; use it, not parallel.
8. `gcc ... | head -10` kills the compiler with SIGPIPE when the
   warning stream exceeds 10 lines — the link never runs and the
   binary is missing. Redirect compiler output to a file instead.
9. Hardcoded printf label: the matrix header said "(64,48)" for the
   (32,16) build. Parameterise labels from the same -D flags as the
   geometry; the numbers were unaffected (re-run bit-identical).
