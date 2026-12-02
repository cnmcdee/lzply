# LZRS v1 — lzip + BCH + Reed-Solomon archives

`lz_rs` is `lzply` plus a Reed-Solomon layer: the same archive
pipeline, the same modes (`-c -d -l -t -a -i -tr`, selectors, date
filters), but the LZRS v1 format (magic `LZRS`) and one more layer
of error correction. The BCH layer is unchanged (same 82
polynomials, same `-e` levels, same two-pass hash-gated repair);
RS is layered on the outside of it.

## Why two layers

BCH corrects scattered bit errors cheaply: for the same
correction power it needs 39–42% less parity than Reed-Solomon
(see the BCH study in the README). But BCH is a *bit* code — one
bad byte with 8 flipped bits costs 8 of its t, and a burst that
wipes a run of bytes costs far more. Reed-Solomon is a *symbol*
code: one bad byte costs 1 of its t no matter how many bits in
that byte flipped, so a burst of N bad bytes costs N. RS is the
right tool for byte damage and bursts; BCH stays the right tool
for scattered bit rot. Stacked, the archive survives both.

## Pipeline

Per entry, on write:

```
raw bytes -> lzip compress (or store, level 0) -> BCH encode -> RS encode
```

On read, the layers run in reverse:

```
RS decode -> BCH decode (two-pass, hash-gated) -> lzip decompress -> SHA-256 check
```

`blob_size` in the header is the compressed stream length before
BCH and RS parity was added. Every layer length is reconstructible
from the header alone: the BCH length from `blob_size` + the poly
id, the RS length from the BCH length + the parity. A truncated or
mis-sized entry fails the length check before any decoding.

The SHA-256 check at the end is the oracle for the whole stack:
no data is ever returned unless it hashes correctly. A
bounded-distance decoder can miscorrect when damage exceeds the
level limit, and the hash is what catches it — the same guarantee
lzply makes for BCH alone.

## RS parameters (`rs.c`, `rs.h`)

* Code: RS(255, 255-p) over GF(2^8), systematic (data first,
  parity after), first byte = highest-degree coefficient.
* Field: primitive polynomial `0x11D`, primitive element
  alpha = 2, first consecutive root fcr = 0, so the generator is
  `g(x) = prod_{i=0}^{p-1} (x - alpha^i)`.
* Block: 255 symbols. A block corrects up to `p/2` symbol (byte)
  errors.
* Shortening: the last block of an entry holds fewer than
  `k = 255-p` data bytes. It is encoded as if zero-padded to `k`
  bytes, but only the data bytes present plus the `p` parity bytes
  are stored. The decoder reconstructs the zero pad (those symbols
  were never stored, so they cannot be corrupt) and, after
  correction, checks the pad is still zero — a miscorrection that
  flips a pad symbol is rejected outright.
* Decode: syndromes → Berlekamp-Massey (error-locator polynomial)
  → Chien search (error positions) → Forney (error magnitudes) →
  re-check the syndromes. Anything that does not come back clean
  is a loud failure, never a silent wrong answer at this layer.

## The `-r` levels

| level | parity symbols per 255-byte block | corrects per block | overhead on incompressible data |
|-------|-----------------------------------|--------------------|----------------------------------|
| 0     | 0 (no RS)                         | 0                  | 0%                               |
| 1     | 8                                 | 4 byte errors      | ~3.2%                            |
| 2     | 16                                | 8 byte errors      | ~6.7%                            |
| 3     | 24                                | 12 byte errors     | ~10.4%                           |
| 4     | 32                                | 16 byte errors     | ~14.3%                           |

Default is `-r 2` (16 parity symbols, 8 correctable byte errors
per block). `-r 0` behaves like plain lzply: the stored bytes are
byte-identical to what `lzply -e 0` writes for the same input
(verified by the test suite — only the headers differ).

## Format (LZRS v1; all integers little-endian)

```
global header (16 bytes):
  magic "LZRS", version u8 (=1), flags u8, entry_count u32, reserved u64
entries, each:
  u16 path_len, u8 level, u8 rs_level, u8 flags, u8 reserved,
  u64 orig_size, u64 stored_size, u64 blob_size, u8 sha256[32],
  u32 mode, u64 mtime, u16 bch_poly_id, u16 crc16, u32 header_crc32,
  path[path_len], data[stored_size]
end marker: u16 path_len == 0
```

The entry header is 82 bytes. `header_crc32` covers the 78 bytes
before it. Level is the lzip level (1..9) of the blob, or 0 for a
stored (uncompressed) entry, exactly as in lzply v4. Flags: bit 1
= directory, bit 2 = BCH mode (same bits as v4; bit 0 is unused).
`rs_level` is the RS level (0..4). `bch_poly_id` is the BCH
polynomial id (0 when the entry has no BCH layer); it needed its
own field because `rs_level` no longer carries the low byte of
the poly id the way v4 does.

There is no legacy support: LZRS v1 is the only LZRS format.
`lz_rs` rejects lzply v4 archives (`LZPL` magic) outright, and
`lzply` rejects `.lzrs` archives (`LZRS` magic) outright — the
test suite checks both directions. The `LZRS` magic is the same
four bytes the original unreleased v1 Reed-Solomon format used
(the README notes it as an old rejected magic); no archive from
that v1 is known to exist, and one would fail the entry-header
CRC here in any case, since the v1 entry layout differs from the
82-byte layout above — it is rejected, never misread.

## CRC16 (implemented; the deep-repair oracle)

The `crc16` field in the entry header is CRC-16/CCITT-FALSE
(polynomial 0x1021, init 0xFFFF, no reflection, xorout 0x0000;
check value CRC16("123456789") == 0x29B1) of the **blob** — the
compressed stream before BCH/RS parity was added (for a stored
entry the blob is the raw bytes; for a directory entry the blob is
empty, so crc16 == 0xFFFF). Writers compute and store it; readers
verify it after error-correction decoding and before
decompression. A mismatch is a clean failure, never a misdecode:
the SHA-256 check remains the final oracle.

A stored crc16 of 0x0000 with a computed value that differs means
the archive predates the CRC16 migration (old writers wrote 0):
it is rejected with a message telling the user to re-create it.
(An old archive whose blob CRC happens to be 0x0000, probability
2^-16, would pass the CRC gate — but the SHA-256 check still gates
the data, so it cannot misdecode.)

The CRC16 is the fast oracle for deep repair
(`docs/deep-repair.md`): candidate blobs are CRC-checked before
the expensive decompress + SHA-256 step, so most wrong candidates
are rejected cheaply. Expected residual false-accept is ~2^-16
per candidate at the CRC stage (the SHA-256 stage then gates
acceptance). Measured: 1,162 candidates CRC-checked across the
deep-repair corruption matrix, 1,024 rejected by CRC, 0 false
accepts (see `tests/run_deep_repair_tests.sh`, matrix-results.txt).

## Usage

`lz_rs` takes the same arguments as `lzply`, plus `-r`:

```
lz_rs -c -r 2 photos/ photos.lzrs      # default RS level
lz_rs -c -r 4 -e 5 -9 docs/ backup.lzrs
lz_rs -c -r 0 docs/ no-rs.lzrs        # no RS parity, like plain lzply
lz_rs -c -r2 file.txt                  # attached form also works
lz_rs -c --rs-level 3 file.txt         # long form
lz_rs -d backup.lzrs out/              # extract (RS+BCH repair automatic)
lz_rs -t backup.lzrs                   # test (decode and verify)
lz_rs -i backup.lzrs                   # inspect: shows "BCH 001a r2"
lz_rs -l backup.lzrs                   # list
lz_rs -tr backup.lzrs                  # tree
lz_rs -a backup.lzrs more/             # append (new entries use the same -r)
```

Exit codes are the same as lzply: 0 ok, 1 usage, 2 I/O error,
3 corrupt/unrecoverable. On extract/test, a repaired entry prints
what was fixed, e.g. `file OK (RS corrected 8 symbols)` or
`file OK (RS corrected 3 symbols, BCH corrected 5 bits)`.

## Benchmarks (measured on hot_newyork, 8 cores)

testdata/mixed: 2,387,757 bytes in, 13 entries, default `-e 4 -6`:

| -r | archive bytes | compress | extract |
|----|--------------:|---------:|--------:|
| 0  | 1,065,039     | 772 ms   | 92 ms   |
| 1  | 1,099,551     | 754 ms   | 143 ms  |
| 2  | 1,136,367     | 811 ms   | 191 ms  |
| 3  | 1,175,727     | 819 ms   | 252 ms  |
| 4  | 1,217,903     | 872 ms   | 307 ms  |

random.bin: 1,048,576 bytes of incompressible data:

| -r | archive bytes | compress | test |
|----|--------------:|---------:|-----:|
| 0  | 1,048,752     | 515 ms   | 49 ms |
| 1  | 1,082,720     | 555 ms   | 106 ms |
| 2  | 1,118,960     | 512 ms   | 158 ms |
| 3  | 1,157,712     | 565 ms   | 218 ms |
| 4  | 1,199,248     | 545 ms   | 271 ms |

RS overhead on incompressible data is +33,968 / +36,240 / +38,752 /
+41,536 bytes per level step — about 3.2–3.9% of the data per step.
Compress time is flat across levels (lzip + BCH dominate); decode
time grows about 50 ms per level per MiB (Berlekamp-Massey + Chien
search per block). Small compressible files cost almost nothing:
text.txt (218,800 bytes) archives to 644 bytes at `-r 0` and 740
at `-r 4` (+24 bytes per level).

## Tests

* `rs_test` (unit): 6,243 checks, 0 failures. Covers the
  level→parity mapping, encoded lengths, clean round-trips at
  every parity for 15 buffer lengths (including shortened last
  blocks and empty input), determinism, an independent
  re-implementation cross-check of the encoder (own GF tables,
  own generator build, own polynomial division — 200 random blocks
  per parity), a syndrome-zero check on every encoded block, and
  corruption recovery: random symbol errors and burst errors up
  to t per block must decode back to the exact original, while
  t+1 errors in one block must never decode back to the original.
  Parity-byte-only errors and shortened-last-block errors are
  covered explicitly.
* `tests/run_rs_tests.sh` (shell, wired into `make test`): 59
  checks, 0 failures. Covers round-trips at every `-r` level,
  `-e 0` / `-e 7` / `-0` combinations, determinism, `-r2` and
  `--rs-level` forms, `-r 5` rejection, `-l` / `-tr` / `-i`,
  selectors, empty and one-byte files, append + duplicate
  replacement, byte-identical stored data for `-r 0` vs
  `lzply -e 0`, and the corruption matrix on a 1 MiB random file
  at every level: t scattered byte errors recovered, t errors in
  one block recovered, burst of t recovered, burst of 2t over a
  block boundary recovered, t+1 in one block fails with exit 3,
  burst of t+1 fails with exit 3, 8 scattered bit errors
  recovered (BCH layer under RS), `-i` still works on corrupted
  data. Also `-e 0 -r 2` (RS alone) recovers 8 and fails 9, both
  formats reject each other, and a truncated archive fails.

## Notes and differences from lzply

* `lz_rs.c` is derived from `lzply.c`: same modes, same
  helpers, same append/selectors/date-filter logic, with the
  format calls swapped (82-byte LZRS headers, `lzrs_entry_encode`
  / `lzrs_entry_decode`, `-r` option). The shared core
  (`lzply_lib.c`, `bch.c`, `sha256.c`) is untouched — no
  regression risk to the existing tools. `lzply_mount`,
  `lzply_stat`, `lzply_heal`, `lzply_check` and `lzply_refresh`
  do not read LZRS archives; that is out of scope for this job.
* Temp files created during append still use the shared
  `.lzply-tmp-XXXXXX` name from `lzply_lib.c` (cosmetic only).
* Directory entries carry `rs_level` 0 in the header (they hold
  no data), so `-i` shows them as `RS r0`.
* The RS codec is self-contained (`rs.c`, no external library):
  encoder and decoder share the same generator, so no outside RS
  implementation is needed or assumed.
