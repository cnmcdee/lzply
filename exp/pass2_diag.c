/* pass2_diag.c - targeted test of BCH pass-2 (hash-gated candidates).
 * Encodes one bch1k block, flips exactly k bits (k around t), and
 * reports: pass-1 success, and pass-2 rescue (candidate verifies
 * against the SHA-256 of the original). This separates "pass 2 is
 * weak" from "the harness wiring is broken".
 * Usage: pass2_diag <t> [kmax] [trials]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "bch.h"
#include "bch_polys.h"
#include "sha256.h"

static uint64_t rs = 0xabcdef1234567ULL;
static inline uint64_t xr(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

static const bch_poly_t *poly_by_mt(int m, int t)
{
    for (int i = 0; i < BCH_NPOLYS; i++)
        if (bch_polys[i].m == m && bch_polys[i].t == t)
            return &bch_polys[i];
    return NULL;
}

int main(int argc, char **argv)
{
    int t = argc > 1 ? atoi(argv[1]) : 16;
    int kmax = argc > 2 ? atoi(argv[2]) : t + 8;
    int trials = argc > 3 ? atoi(argv[3]) : 50;
    const bch_poly_t *p = poly_by_mt(13, t);
    if (!p) {
        fprintf(stderr, "no poly m=13 t=%d\n", t);
        return 2;
    }
    size_t dlen = bch_max_data(p);
    size_t slen = bch_block_stored_len(dlen, p);
    uint8_t *data = (uint8_t *)malloc(dlen);
    uint8_t *stored = (uint8_t *)malloc(slen);
    uint8_t *rx = (uint8_t *)malloc(slen);
    uint8_t *out = (uint8_t *)malloc(dlen);
    uint8_t *cands = (uint8_t *)malloc((size_t)BCH_PASS2_MAX_CANDS * dlen);
    for (size_t i = 0; i < dlen; i++)
        data[i] = (uint8_t)(xr() & 0xff);
    if (bch_encode_block(data, dlen, p, stored) != 0) {
        fprintf(stderr, "encode failed\n");
        return 2;
    }
    uint8_t want[32];
    lzply_sha256(data, dlen, want);
    printf("t=%d block_data=%zu stored=%zu\n", t, dlen, slen);
    for (int k = t - 2; k <= kmax; k++) {
        int p1 = 0, rescued = 0;
        for (int tr = 0; tr < trials; tr++) {
            memcpy(rx, stored, slen);
            for (int f = 0; f < k; f++) {
                size_t pos = (size_t)(xr() % (slen * 8));
                rx[pos / 8] ^= (uint8_t)(1u << (7 - (pos % 8)));
            }
            int corr = -1;
            if (bch_decode_block(rx, slen, dlen, p, out, &corr) == 0 &&
                memcmp(out, data, dlen) == 0) {
                p1++;
                continue;
            }
            int nc = bch_decode_block_candidates(rx, slen, dlen, p, cands,
                                                 BCH_PASS2_MAX_CANDS);
            for (int i = 0; i < nc; i++) {
                uint8_t h[32];
                lzply_sha256(cands + (size_t)i * dlen, dlen, h);
                if (memcmp(h, want, 32) == 0) {
                    rescued++;
                    break;
                }
            }
        }
        printf("k=%2d pass1=%d/%d rescued=%d/%d\n", k, p1, trials, rescued,
               trials);
        fflush(stdout);
    }
    return 0;
}
