# lzply ECC experiments (branch `experiments/ecc`)

Open-ended error-correction research on top of lzply's BCH baseline.
Each family implements `ecc_iface.h` (whole-blob encode/decode) and is
measured by `bench.c` on the same corpora, same corruption matrix, same
success criterion (exact recovery, memcmp + SHA-256).

## Families

| codec | what it is |
|---|---|
| `bch-t{2,4,8,16,32}` | Baseline: BCH exactly as lzply ships it (auto-pick poly for the whole blob; pass 2 via `recover_verified`). |
| `bch1k-t{8,16,32}` | Same BCH, forced m=13 blocks (971 data bytes/block) — the "spend real redundancy" point. |
| `intlv-d{D}-bch1k-t{T}` | Byte interleaver (depth D) over bch1k-t{T}. Zero extra parity; bursts spread across blocks. |
| `ldpc-r{90,95}` | Regular LDPC, min-sum belief propagation. |
| `polar-r{90,95}` | Polar code, successive-cancellation decoding. |
| `uep-c{C}-h{H}-l{L}` | Unequal error protection: first C bytes at BCH t=H, rest at t=L (small blocks). |

## Corpora (`mkcorpora.sh`, generated, not committed)

`text.lz` / `bin.lz` / `rand.lz` — lzip -9 of 4 MiB text, binaries,
seeded random bytes (the compressed blob is what lzply protects);
`text.raw` / `bin.raw` / `rand.raw` — the stored-entry case.

## Harness

```
./bench --codec bch-t32 --blob corpora/text.lz --size 65536 \
        --trials 200 --ber 1e-3 --nopass2 --out results/x.csv
./bench --codec ldpc-r90 --blob corpora/text.lz --burst 256,1 --trials 200
./bench --codec bch-t32 --blob corpora/text.lz --speed
```

Modes: `--ber X` (independent bit flips), `--burst LEN,COUNT`
(COUNT randomized-byte bursts of LEN bytes), `--clean`, `--speed`.
`--nopass2` skips the (slow) second-chance recovery hook so the matrix
stays fast; `run_pass2.sh` measures rescue rates separately.

## Drivers

- `run_matrix.sh <corpus> <size> <trials> <out.csv> <codec...>` — full
  matrix (5 BERs + 5 burst settings + clean), parallel over cores.
- `run_pass2.sh` — same, pass 2 on, few trials, BCH codecs only.

## Rules of this branch

- Never touch `main` or the other coordinator's branches/checkouts.
- No Reed-Solomon (the other job's territory).
- No legacy support; the format may change freely.
- Do not break the existing `-r` levels.
- Honest negatives count: a family that loses on every axis is killed
  early and its numbers recorded.
