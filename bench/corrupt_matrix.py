#!/usr/bin/env python3
"""Corruption-matrix harness for lzply baseline (experiments/baseline).

Builds a single-entry archive of a 1 MiB text slice (default -6 -e 4),
then for each setting runs N trials: copy the archive, corrupt ONLY the
stored-data region (headers untouched), run `lzply -t`, and on success
also extract + verify SHA-256 of the recovered file. Reports
recovered / failed-loud / silent-bad counts per setting.

Settings:
  scattered N bits: N in {1,2,4,8,9,16,32} random distinct bit positions
  burst L bytes:    L in {1,2,4,8,16} consecutive bytes replaced with
                    random bytes at a random offset (up to 8*L bit errors)

Usage: corrupt_matrix.py <lzply> <archive> <trials> [seed]
Archive must have exactly one file entry; data offset is parsed from
the v4 headers (global 16 + entry 78 + path_len).
Env: MATRIX_WORKDIR (default /tmp/lzply-matrix), MATRIX_ONLY
(comma list of kinds to run, default "bits,burst") — used to run
the burst settings as a second concurrent process with its own
workdir and seed while the bits run continues.
"""
import hashlib
import os
import random
import shutil
import struct
import subprocess
import sys

LZPLY, ARCHIVE, TRIALS = sys.argv[1], sys.argv[2], int(sys.argv[3])
SEED = int(sys.argv[4]) if len(sys.argv) > 4 else 20261202

with open(ARCHIVE, "rb") as f:
    raw = f.read()
assert raw[:4] == b"LZPL", "not an LZPL archive"
assert raw[4] == 4, "not v4"
path_len = struct.unpack_from("<H", raw, 16)[0]
data_off = 16 + 78 + path_len
# entry header (78 bytes from offset 16): path_len u16, level/rs_level/
# flags/reserved u8 x4, orig_size u64 @22, stored_size u64 @30,
# blob_size u64 @38, sha256[32] @46, mode u32, mtime u64, header_crc32 u32
orig_size, stored_size, blob_size = struct.unpack_from("<QQQ", raw, 22)
sha = raw[46:78].hex()
print("archive: %s data_off=%d stored=%d blob=%d orig=%d sha256=%s..."
      % (ARCHIVE, data_off, stored_size, blob_size, orig_size, sha[:16]),
      flush=True)
data_end = data_off + stored_size
assert data_end <= len(raw), "stored data overruns file"

work = os.environ.get("MATRIX_WORKDIR", "/tmp/lzply-matrix")
shutil.rmtree(work, ignore_errors=True)
os.makedirs(work)


def trial(rng, kind, n):
    p = os.path.join(work, "t.lzply")
    buf = bytearray(raw)
    if kind == "bits":
        positions = rng.sample(range(data_off * 8, data_end * 8), n)
        for pos in positions:
            buf[pos // 8] ^= 1 << (pos % 8)
    else:  # burst: n consecutive bytes -> random bytes
        start = rng.randrange(data_off, data_end - n + 1)
        for i in range(n):
            buf[start + i] = rng.randrange(256)
    with open(p, "wb") as f:
        f.write(buf)
    r = subprocess.run([LZPLY, "-t", p], capture_output=True)
    if r.returncode != 0:
        return "failed-loud"
    # -t passed: extract and verify content hash to catch silent damage
    outdir = os.path.join(work, "out")
    shutil.rmtree(outdir, ignore_errors=True)
    r2 = subprocess.run([LZPLY, "-d", "-y", p, outdir],
                        capture_output=True)
    if r2.returncode != 0:
        return "failed-loud"
    got = None
    for root, _, files in os.walk(outdir):
        for fn in files:
            with open(os.path.join(root, fn), "rb") as f:
                got = hashlib.sha256(f.read()).hexdigest()
    return "recovered" if got == sha else "SILENT-BAD"


rng = random.Random(SEED)
results = {}
only = os.environ.get("MATRIX_ONLY", "bits,burst").split(",")
for kind, sizes in (("bits", [1, 2, 4, 8, 9, 16, 32]),
                    ("burst", [1, 2, 4, 8, 16])):
    if kind not in only:
        continue
    for n in sizes:
        counts = {"recovered": 0, "failed-loud": 0, "SILENT-BAD": 0}
        for _ in range(TRIALS):
            counts[trial(rng, kind, n)] += 1
        results[(kind, n)] = counts
        print("%-5s n=%-3d: recovered %3d/%d failed-loud %3d silent-bad %d"
              % (kind, n, counts["recovered"], TRIALS,
                 counts["failed-loud"], counts["SILENT-BAD"]), flush=True)
bad = sum(c["SILENT-BAD"] for c in results.values())
print("TOTAL silent-bad: %d (must be 0)" % bad)
sys.exit(1 if bad else 0)
