/* ldpc_diag.c - diagnostic for the LDPC codec (NOT part of bench).
 * Encodes one fixed block, flips exactly k bits (k = 0..KMAX), decodes,
 * and reports the failure count per k. This separates "decoder bug"
 * (fails even at k=1..3) from "code weakness" (fails only near the
 * expected threshold). Usage: ldpc_diag <r90|r95> [kmax] [trials]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ecc_iface.h"

ecc_codec_t *ldpc_new(int rate_pct);

static uint64_t rs = 0xabcdef1234567ULL;
static inline uint64_t xr(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

int main(int argc, char **argv)
{
    int rate = 90;
    int kmax = 24, trials = 100;
    if (argc > 1)
        rate = atoi(argv[1] + 1); /* "r90" -> 90 */
    if (argc > 2)
        kmax = atoi(argv[2]);
    if (argc > 3)
        trials = atoi(argv[3]);
    ecc_codec_t *c = ldpc_new(rate);
    if (!c) {
        fprintf(stderr, "ldpc_new failed\n");
        return 2;
    }
    size_t dlen = c->block_data;
    uint8_t *data = (uint8_t *)malloc(dlen);
    uint8_t *out = (uint8_t *)malloc(dlen);
    for (size_t i = 0; i < dlen; i++)
        data[i] = (uint8_t)(xr() & 0xff);
    uint8_t *stored = NULL;
    size_t slen = c->encode(c, data, dlen, &stored);
    if (!slen) {
        fprintf(stderr, "encode failed\n");
        return 2;
    }
    printf("rate=%d block_data=%zu stored=%zu overhead=%.2f%%\n", rate,
           dlen, slen, c->overhead * 100.0);
    uint8_t *rx = (uint8_t *)malloc(slen);
    for (int k = 0; k <= kmax; k++) {
        int fails = 0;
        for (int t = 0; t < trials; t++) {
            memcpy(rx, stored, slen);
            /* flip k distinct random bits */
            for (int f = 0; f < k; f++) {
                size_t p = (size_t)(xr() % (slen * 8));
                rx[p / 8] ^= (uint8_t)(1u << (7 - (p % 8)));
            }
            long corr = -1;
            int rc = c->decode(c, rx, slen, dlen, out, &corr);
            if (rc != 0 || memcmp(out, data, dlen) != 0)
                fails++;
        }
        printf("k=%2d fails=%d/%d\n", k, fails, trials);
        fflush(stdout);
    }
    return 0;
}
