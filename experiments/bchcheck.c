/* bchcheck.c - BCH end-to-end corruption test for experiment blobs.
 * Takes a compressed blob, BCH-encodes it (t=8 by default, the lzply
 * -e 4 level; largest t=8 poly if the blob exceeds one m=22 block),
 * flips N random bits (seeded), decodes, and writes the recovered
 * blob. Exit 0 if the recovered blob is byte-identical to the input,
 * 1 if decode failed or the blob differs, 2 on usage/IO error.
 * Usage: bchcheck blob nflips seed out [t]
 * The caller then decompresses `out` with the prototype and checks
 * the sha256 round-trip, proving the compressed stream survives BCH.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "bch.h"

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz ? (size_t)sz : 1);
    if (!b) exit(2);
    if (sz && fread(b, 1, (size_t)sz, f) != (size_t)sz) exit(2);
    fclose(f);
    *n = (size_t)sz;
    return b;
}

/* Largest-capacity poly with the requested t (m=22 wins). */
static const bch_poly_t *largest_t_poly(int t) {
    const bch_poly_t *best = NULL;
    size_t bestcap = 0;
    for (uint16_t id = 0x0001; id <= 0x0052; id++) {
        const bch_poly_t *p = bch_poly_by_id(id);
        if (!p || p->t != t) continue;
        size_t cap = bch_max_data(p);
        if (cap > bestcap) { bestcap = cap; best = p; }
    }
    return best;
}

int main(int argc, char **argv) {
    if (argc < 5 || argc > 6) {
        fprintf(stderr, "usage: %s blob nflips seed out [t]\n", argv[0]);
        return 2;
    }
    int t = argc == 6 ? atoi(argv[5]) : 8;
    long nflips = atol(argv[2]);
    unsigned seed = (unsigned)atoi(argv[3]);
    size_t n;
    uint8_t *blob = slurp(argv[1], &n);
    const bch_poly_t *poly = bch_poly_for_data(n, t);
    if (!poly) poly = largest_t_poly(t);
    if (!poly) { fprintf(stderr, "bchcheck: no poly for t=%d\n", t); return 2; }
    size_t slen = bch_encoded_len(n, poly);
    uint8_t *stored = malloc(slen ? slen : 1);
    uint8_t *rec = malloc(n ? n : 1);
    if (!stored || !rec) return 2;
    if (bch_encode(blob, n, poly, stored) != slen) {
        fprintf(stderr, "bchcheck: encode failed\n");
        return 2;
    }
    /* xorshift64 PRNG for flip positions (seeded, deterministic) */
    uint64_t xs = (uint64_t)seed * 0x9E3779B97F4A7C15ULL + 0x123456789ULL;
    for (long k = 0; k < nflips; k++) {
        xs ^= xs << 13; xs ^= xs >> 7; xs ^= xs << 17;
        size_t bit = (size_t)(xs % (uint64_t)(slen * 8));
        stored[bit / 8] ^= (uint8_t)(0x80u >> (bit % 8));
    }
    int corrected = 0;
    int rc = bch_decode(stored, slen, n, poly, rec, &corrected);
    fprintf(stderr, "bchcheck: poly=%04x blob=%zu stored=%zu overhead=%.1f%% "
            "flips=%ld corrected=%d decode=%s\n",
            poly->id, n, slen, 100.0 * (double)(slen - n) / (double)n,
            nflips, corrected, rc == 0 ? "OK" : "FAIL");
    if (rc != 0) return 1;
    FILE *f = fopen(argv[4], "wb");
    if (!f) { perror(argv[4]); return 2; }
    if (n && fwrite(rec, 1, n, f) != n) return 2;
    fclose(f);
    if (memcmp(blob, rec, n) != 0) {
        fprintf(stderr, "bchcheck: recovered blob DIFFERS\n");
        return 1;
    }
    return 0;
}
