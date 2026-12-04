# Deep repair — past the BCH limit t

Deep repair recovers archive entries whose bit errors exceed
the BCH correction limit t, in escalating levels, reporting
per-level timing ("time of arrival": how long each level took and
at which level the repair landed). It is built into the main tool
(`lzply -r archive`, same levels and options as the standalone
`lzply_deep_repair` binary, which is still shipped). The CRC16
is the oracle: every beyond-t candidate is CRC-verified before
acceptance, then decompressed and SHA-256-checked.

## The levels

- **L0 — standard decode to t.** The normal BCH (and RS, for LZRS)
  decode. If it succeeds, the entry is recovered at L0.
- **L1 — Chase-1.** Single-bit trial flips: the suspect positions
  first, then an exhaustive scan of every codeword bit position.
  For each trial flip the syndrome is updated by XOR-ing the
  flipped bit's syndrome column, Berlekamp-Massey runs on the
  trial syndrome, and a candidate is kept only if the locator
  splits completely over GF(2^m) (a gcd test against x^(2^m)−x),
  the Chien search finds all its roots at in-range positions, and
  the corrected word has zero remainder. Recovering t+1 is a
  theorem, not luck: flipping any one true error leaves t errors,
  which BM corrects. Chase-1 can never recover t+2 (one flip plus
  at most t Chien corrections cannot span t+2 errors — also a
  theorem).
- **L2 — Chase-2.** Two-bit trial flips: pairs within the suspect
  set, then pairs (first element, any position) where the first
  element ranges over a bounded list — the suspects, then ascending
  bit positions, at most 128 entries in total
  (`BCH_CHASE2_FIRST_MAX`). At most 128·nbits trials, plus a
  wall-clock deadline. The recovery rate scales with the list
  size: roughly 1 − (1 − (t+2)/nbits)^F for F first elements on a
  weight-(t+2) pattern.
- **L3 — cross-block list decoding.** Two failing blocks varied at
  once from retained per-block candidate pools (at most 256 blob
  tries, `DEEP_MAX_BLOB_CANDS`). Lands when each of two blocks
  holds its true data in the pool but neither single-block
  variation passes the CRC.

## The CUDA Chase-1 scan (L1 on the GPU)

On a CUDA build (nvcc present at build time -- `make` links
`chase_cuda.o` into `lzply` and `lzply_deep_repair` automatically;
without nvcc the build is CPU-only and nothing changes), the L1
Chase-1 scan runs on the GPU when a CUDA device is present. The
dispatch is automatic: there is no flag. The scan is the same
algorithm as the CPU one (one thread per trial position:
Berlekamp-Massey + the lambda-splits test, Chien search in
parallel for survivors, host syndrome-zero verification), and
produces the same candidates in the same order -- verified
bit-identical across the 5-pattern validation and a 24-pattern
sweep (10/10 CPU/CUDA hash agreements, zero mismatches).

Measured on hot_house (RTX 3080 Ti), one 524 KiB block (m=22,
t=8, -e4), 4,194,296 trials: **171.571 s CPU -> 0.335-0.379 s
CUDA (453-512x on the timed scan, ~190x end to end)**; the
extended sweep runs 453-562x. A beyond-t repair of a 524 KiB
block that took ~8 minutes at L1 now lands in under a second.
`-v` marks the L1 line `(CUDA)` when the GPU scan ran.

Fallback: the CPU scan runs whenever the GPU scan cannot -- no
CUDA device, a CPU-only build, a non-t=8 poly (the kernel is
t=8 only), a CUDA failure, or a deadline already past when the
scan would start. The symbols are referenced weakly, so a
CPU-only build links and runs unchanged.

Limits: the kernel is t=8 only; Chase-2 is not ported (L2 stays
on the CPU). The GPU scan has no deadline -- it runs the full
scan, then truncates at `BCH_CHASE_MAX_CANDS` (the CPU scan
stops early at the cap when the budget hits); the candidate set
still matches. On small blocks the ~0.115 s CUDA first-touch
cost dominates -- a 512-byte block repairs in ~0.11 s on the GPU
vs ~0.04 s on the CPU -- so the win is on large blocks.

Full write-up: https://www.lzply.com/cuda-chase-500x-deep-repair/

## Why the suspect set does not help Chase-2 (much)

With hard-decision input there is no channel reliability, so
"least-reliable bits" come from the decoder itself: the Chien
roots of the failed decode, the residual-BM difference set, and
their neighbours. For Chase-1 the suspects only order the scan
(the exhaustive scan covers everything anyway). For Chase-2 the
suspects head the first-element list — but they provably do NOT
overlap the true errors for random patterns: the failed decode's
root set and the true error set have the same syndrome, so they
differ by a codeword of weight ≥ 2t+1, which forces zero overlap
when the failed decode returns a full root set. A suspect is
therefore no more likely than any other position to be a true
error, and Chase-2's rate comes from the size of the
first-element list (the positional prefix does the work), not
from the suspects. The list is what buys the rate. (Measured:
in `bch_test` phase 8 the suspect set was empty in 15 of 30
trials — when the failed decode's locator has no in-range roots
there is nothing to suspect — and Chase-2 still runs, on the
positional prefix alone.)

## Bounds (all enforced)

| bound | value | where |
|---|---|---|
| chase1 trials | ≤ nbits (one per codeword bit) | `bch_chase1_block` |
| chase2 trials | ≤ 128·nbits + 496 | `bch_chase2_block` |
| candidates per chase call | ≤ 64 distinct blocks | `BCH_CHASE_MAX_CANDS` |
| candidates retained per block (L3 pool) | ≤ 64 (2× `DEEP_MAX_BLOCK_CANDS`) | `deep_repair.h` |
| L3 blob tries | ≤ 256 | `DEEP_MAX_BLOB_CANDS` |
| retained pool memory | ≤ 128 MiB | `DEEP_MAX_POOL_BYTES` |
| time budget | default 120 s per entry (`--time-budget`) | CLI |
| max level | 0..3 (`-l`) | CLI |

A deadline stops a scan early; the stats report `partial=1` and
how many trials ran, so a budget-limited run is honest about its
coverage. The tool exits 0 when every entry recovered, 3 when
any failed, 1 on usage errors, 2 on I/O errors.

## The oracle and the false-accept rate

Every candidate blob is CRC16-checked before decompression; only
CRC-passing candidates go to decompress + SHA-256. Expected
residual false-accept is ~2^-16 per candidate at the CRC stage
(the SHA-256 stage then gates acceptance). Measured across the
corruption matrix (see below): 1,162 candidates CRC-checked,
1,024 rejected by CRC, 0 false accepts. The strongest stress is
at small t: at t=4 there are hundreds of codewords within t+2 of
a random word, so Chase-2 returns ~66 wrong-but-valid candidates
per trial and the CRC rejects all of them; at t=8 there are
almost none, so the chase returns few wrong candidates at all.
(The far-past-t cases produce no codewords: the chase finds
nothing to offer the CRC.)

## CLI

```
lzply_deep_repair [-l max-level 0..3] [--time-budget seconds] [-v]
                  [-o outdir] [--entry name] archive
```

The same repair is built into the main tool:

```
lzply -r [--level 0..3] [--time-budget seconds] [-v]
         [-o outdir] [--entry name] archive [outdir]
```

`-r` takes the same levels, budget, and output options
(`--level` in place of `-l`, which is the list mode in `lzply`).

Per-entry output:

```
path: RECOVERED at L1 in 0.070s (L0 0.000s, L1 0.069s, L2 0.000s, L3 0.000s) cands 1 crc-rejects 0 sha-rejects 0 bch-corrected 9
```

or `path: FAILED (stage nocand) after 3.048s, cands 0 crc-rejects 0 ...`.
`-v` adds per-level trial/split/codeword counts and the failed
block count. The summary line gives per-level landing counts.
Output files are written under `-o` (default `./repaired`),
preserving stored paths; directory entries are recreated.
Overwrites existing output files.

## Measured corruption matrix

`tests/run_deep_repair_tests.sh` (hot_newyork). Scattered errors
are `corrupt_bits` over the whole blob; burst errors are
`corrupt_run` (1 byte = 8 bit errors, 2 bytes = 16). All files
use `-e 4` (t=8) unless noted. Recovery means the extracted bytes
are bit-identical to the original; a RECOVERED entry whose bytes
differ is a false accept and fails the suite.

<!-- MATRIX TABLE: filled in from the suite run -->

| cell | n | recovered | level | mean time | mean cands |
|---|---|---|---|---|---|
| r512, -e 4 (t=8), scatter 0 | 10 | 10 | L0 | 0.00 s | 1 |
| r512, -e 4, scatter 4 | 10 | 10 | L0 | 0.00 s | 1 |
| r512, -e 4, scatter 8 (= t) | 10 | 10 | L0 | 0.00 s | 1 |
| r512, -e 4, scatter 9 (= t+1) | 10 | 10 | L1 | 0.04 s | 1 |
| r512, -e 4, scatter 10 (= t+2) | 10 | 3 | L2 | 4.37 s | 0 |
| r512, -e 4, scatter 11 | 10 | 0 | — | 4.38 s | 0 |
| r512, -e 4, scatter 12 | 10 | 0 | — | 4.38 s | 0 |
| r512, -e 4, burst 1 byte (8 bits) | 3 | 3 | L0 | 0.00 s | 1 |
| r512, -e 4, burst 2 bytes (16 bits) | 3 | 0 | — | 4.34 s | 0 |
| r512, -e 3 (t=4), scatter 0/2/4 | 10 each | 10 | L0 | 0.00 s | 1 |
| r512, -e 3, scatter 5 (= t+1) | 10 | 10 | L1 | 0.04 s | 3 |
| r512, -e 3, scatter 6/7/8 | 5 each | 0 | — | 1.0–1.3 s | 66 |
| r2048, -e 4, scatter 0/8 | 5 each | 5 | L0 | 0.00 s | 1 |
| r2048, -e 4, scatter 9 (= t+1) | 5 | 5 | L1 | 0.17 s | 1 |
| r2048, -e 4, scatter 10 (= t+2) | 5 | 0 | — | 20.75 s | 0 |
| text 2 KiB, -e 4, scatter 0/8 | 5 each | 5 | L0 | 0.00 s | 1 |
| text 2 KiB, -e 4, scatter 9 (= t+1) | 5 | 5 | L1 | 0.04 s | 1 |
| big600, -e 4, scatter 8 | 2 | 2 | L0 | 0.66 s | 1 |
| big600 pinned poly 001a, 9 in block 1 | 2 | 2 | L1 | 0.13 s | 1 |
| big600 pinned poly 001a, 9+9 in blocks 1+2 | 2 | 2 | L3 | 16.67 s | 8 |
| lz_rs -r 0, r512, scatter 9 | 3 | 3 | L1 | 0.04 s | 1 |
| lz_rs -r 2, r512, scatter 9 | 3 | 3 | L0 | 0.00 s | 1 |

False-accept measurement (same run): t+2 cases 10/20 recovered at
L2 with 10 candidates CRC-checked and 0 accepts; 24- and
40-error cases 0/10 with 1 candidate CRC-checked (rejected) and
0 accepts. **Matrix-wide: 1,162 candidates CRC-checked, 1,024
rejected by CRC, 0 false accepts.** The dedicated false-accept
cells are weak at t=8 (almost no codewords within t+2 of a random
word, so the chase returns few wrong candidates); the strong
evidence is the -e 3 (t=4) t+2 cells, where Chase-2 returns ~66
wrong-but-valid candidates per trial and the CRC rejects all
~992 of them.

## Limits, measured honestly

- **Chase scans are O(nbits) trials.** On m=22 blocks the trial
  rate is ~8,900/s (the GF(2^22) log/exp tables are 16 MiB each
  and stop fitting in cache; the multiply dispatches to the
  shift-and-xor path at m ≥ 17, which is ~3.5× faster than the
  cache-missing table lookup and arithmetically identical —
  `bch_test` 7,975 checks still pass). A full Chase-1 scan of a
  524 KiB block (4,194,296 trials) takes **471.9 s** (measured,
  probe5: RECOVERED at L1 in 471.918 s, trials 4,194,296,
  split 126, codewords 126). On a CUDA build the same scan runs
  on the GPU in ~0.35 s (see the CUDA section above); 471.9 s is
  the CPU scan. The tool scans fully before trying
  candidates (the chase layer has no oracle), so the landing time
  is the full-scan time, not the time to the lowest true error.
  At the default 120 s budget a beyond-t repair of a 524 KiB
  block reports partial coverage and does not land. Small blocks
  are fast: a 512-byte block scans in ~0.07 s.
- **L2's rate collapses on large blocks.** The recovery
  probability is roughly 1 − (1 − (t+2)/nbits)^128: ~26% on a
  512-byte block (measured 3/10 at t+2), ~7.5% on a 2 KiB block
  (measured 0/5), ~0.03% on a 524 KiB block. L2 is a small-block
  tool.
- **L3 needs per-block candidates.** It can only combine what L1
  and L2 retained in the pools. On pinned small blocks it lands
  (measured: 9+9 errors in two blocks recovered at L3 in 2/2
  trials, mean 16.67 s — the L2 phase dominates at 17.7 s, the L3
  combine itself is 0.014 s); on large blocks the pools stay empty
  because L1/L2 cannot finish a scan in budget.
- **Pass-2 (the two-pass repair in `bch.c`) recovers 0/100 at
  t+1 and t+2 on 4 KiB blocks** (measured in `bch_test` phase 6):
  for random patterns the failed decode's roots do not overlap
  the true errors, so the residual step finds nothing. Chase-1
  is what actually recovers t+1. (Pass-2 still helps when the
  failed decode happens to overlap, e.g. clustered errors.)

## Bugs found by measurement (fixed)

1. **The trial flip was not applied to the reconstructed word.**
   `chase_trial` flipped only the Chien roots into the work copy,
   not the trial flip itself — so a good trial reconstructed the
   wrong word and failed the remainder check. Chase-1 recovered
   0/20 at t+1 before the fix, 20/20 after. (The trial flips are
   part of the correction, not just a syndrome tweak.)
2. **L1 pooled candidates before trying them.** The pool cap
   (16) truncated the candidate list, and the genuine candidate
   can arrive late in scan order (wrong-but-valid codewords
   accumulate at ~1 per 32K trials, so on a 4M-bit block the
   genuine candidate can be the 20th+ one returned). A 600 KiB
   file with 9 errors in one block failed at a 60 s budget before
   the fix; after the fix L1 tries Chase candidates directly in
   scan order (as L2 already did) and pools afterwards for L3 —
   it recovers at L1 in 471.9 s. The pool cap was also raised
   (`DEEP_MAX_BLOCK_CANDS` 8 → 32) so L3 retention keeps late
   genuine candidates.
