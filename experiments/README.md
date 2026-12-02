# lzply compression experiments (branch experiments/comp)

Prototypes for open-ended compression research. Each tool is standalone:
`tool c|o in out`, `tool d in out`. Shared rANS core in rans.[ch].
`bench.py <name> <enc> <dec> [corpora...]` times (best of 3), sizes,
and sha256-verifies round-trips; CSVs land in results/.

## Corpora (built by mkcorpora.py, deterministic per machine)
- text: 8 MiB UTF-8 docs from /usr/share/doc + common-licenses
- code: 8 MiB C headers (/usr/include) + this repo's sources
- bin: 8 MiB ELF binaries from /bin + /usr/bin
- mixed: 8 MiB round-robin 64 KiB chunks of text+code+bin
- rand: 4 MiB /dev/urandom (seed 1234), incompressible control
Corpora are NOT committed (regenerate with mkcorpora.py).

## Baseline (lzip, the current lzply stage; same liblz, same levels)
- lzip -6: text 3.56%, code 9.38%, bin 32.61%, mixed 17.41%, rand 101.36%
  enc 0.9-2.3 MB/s, dec 20-71 MB/s
- lzip -9: text 3.44%, code 9.05%, bin 32.53%, mixed 17.17%
- lzip -1: text 6.22%, code 15.13%, bin 37.83%, mixed 21.58%
- References: xz -6 ~= lzip -6; zstd -19 text 3.63% / code 9.48%;
  gzip -9 text 23.48%; bzip2 -9 text 9.25%, dec only 5-9 MB/s.

## ANS: rANS order-0 (rans_tool)
Static per-file freqs, 12-bit probs. Very fast (enc 30-38 MB/s,
dec 47-62 MB/s) but no LZ stage: text 64.40%, code 67.62%,
bin 77.14%, mixed 78.11%, rand 100.46%. REJECT as a standalone
compressor; KEEP the core as infrastructure (it is the entropy
stage for the BWT and LZ prototypes below).

## LZ77 + rANS (lzrans): lazy (`c`) and optimal-parse (`o`) modes
Hash-chain finder, 1 MiB window, deflate-style length codes,
log2 distance codes, litlen/dist rANS streams + raw extra bits.
- lazy: text 6.26%, code 13.52%, bin 41.84%, mixed 23.15%,
  rand 100.48%; enc 0.5-4.4 MB/s, dec 26-73 MB/s
- optimal: text 6.19%, code 13.05%; enc 0.4-1.0 MB/s
  (DP over match costs; per candidate only its full length)
VERDICT: REJECT as a lzip replacement. Optimal parsing recovers
only ~1-3% relative, so the gap is not parsing: it is LZMA's
adaptive context entropy model plus deeper match search and a
larger dictionary. A static-table rANS cannot close a ~75%
relative gap on text. All round-trips bit-identical (sha256).

## TODO (in progress)
- BWT + MTF + rANS (bwt): classic bzip2-style pipeline.
- PPM order-2 + arithmetic coding (ppm): context mixing family.
- Dictionary transform + lzip (dict): word dictionary preprocessor.
- BCH corruption test (bchcheck) for any winner.
