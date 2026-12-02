/* rs_test.c - unit tests for the Reed-Solomon codec (rs.c).
 *
 * Covers: level -> parity mapping, encoded lengths, clean
 * round-trips at every parity for many buffer lengths (including
 * shortened last blocks and empty input), determinism, an
 * independent re-implementation cross-check of the encoder (own
 * GF tables, own generator build, own polynomial division), a
 * syndrome-zero check on every encoded block, and corruption
 * recovery: random symbol errors and burst errors up to t = p/2
 * per block must decode back to the exact original, while t+1
 * errors in one block must never decode back to the original
 * (it must fail loudly, or -- far worse -- miscorrect, which
 * this test treats as a failure).
 *
 * Deterministic: fixed PRNG seeds, no wall-clock or random device.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "rs.h"

static int fails = 0;
static int checks = 0;

#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { \
        fails++; \
        printf("FAIL: "); \
        printf(__VA_ARGS__); \
        printf("\n"); \
    } \
} while (0)

/* xorshift32, deterministic. */
static uint32_t rng_state = 0x12345678u;
static uint32_t rnd32(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 17;
    rng_state ^= rng_state << 5;
    return rng_state;
}

static void rnd_bytes(uint8_t *p, size_t n)
{
    size_t i;
    for (i = 0; i < n; i++)
        p[i] = (uint8_t)(rnd32() & 0xff);
}

/* ------------------------------------------------------------------ */
/* Independent GF(2^8) tables and encoder, written separately from    */
/* rs.c so the cross-check is meaningful.                             */
/* ------------------------------------------------------------------ */

static uint8_t t_exp[512];
static uint8_t t_log[256];

static void t_init(void)
{
    int i, x = 1;
    for (i = 0; i < 255; i++) {
        t_exp[i] = (uint8_t)x;
        t_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100)
            x ^= 0x11D;
    }
    for (i = 255; i < 512; i++)
        t_exp[i] = t_exp[i - 255];
}

static uint8_t t_mul(uint8_t a, uint8_t b)
{
    if (a == 0 || b == 0)
        return 0;
    return t_exp[t_log[a] + t_log[b]];
}

/* Generator coefficients in increasing-degree order, built by
 * multiplying out prod (x + alpha^i). */
static void t_generator(int parity, uint8_t *gen)
{
    int i, j, deg = 0;
    memset(gen, 0, (size_t)(parity + 1));
    gen[0] = 1;
    for (i = 0; i < parity; i++) {
        uint8_t ng[33];
        uint8_t root = t_exp[i];
        memset(ng, 0, sizeof ng);
        for (j = 0; j <= deg; j++) {
            ng[j] ^= t_mul(gen[j], root);
            ng[j + 1] ^= gen[j];
        }
        deg++;
        memcpy(gen, ng, (size_t)(deg + 1));
    }
}

/* Independent systematic encode of one block: remainder of
 * data(x) * x^parity divided by g(x), computed by explicit
 * coefficient elimination on the full-length array. */
static void t_encode_block(const uint8_t *data, size_t data_len,
                           int parity, uint8_t *out)
{
    uint8_t gen[33];
    uint8_t w[255];
    int k = 255 - parity;
    int i, j;
    t_generator(parity, gen);
    memset(w, 0, sizeof w);
    memcpy(w, data, data_len);
    for (i = 0; i < k; i++) {
        uint8_t coef = w[i];
        if (coef == 0)
            continue;
        for (j = 0; j <= parity; j++)
            w[i + j] ^= t_mul(gen[parity - j], coef);
    }
    memcpy(out, data, data_len);
    memcpy(out + data_len, w + k, (size_t)parity);
}

/* Syndromes of a codeword (first byte = highest degree): all must
 * be zero for a valid codeword. Returns 1 when clean. */
static int t_syndromes_zero(const uint8_t *cw, int n, int parity)
{
    int i, j;
    for (i = 0; i < parity; i++) {
        uint8_t x = t_exp[i];
        uint8_t r = 0;
        for (j = 0; j < n; j++)
            r = (uint8_t)(t_mul(r, x) ^ cw[j]);
        if (r != 0)
            return 0;
    }
    return 1;
}

static void test_levels(void)
{
    CHECK(rs_parity_for_level(0) == 0, "level 0 parity");
    CHECK(rs_parity_for_level(1) == 8, "level 1 parity");
    CHECK(rs_parity_for_level(2) == 16, "level 2 parity");
    CHECK(rs_parity_for_level(3) == 24, "level 3 parity");
    CHECK(rs_parity_for_level(4) == 32, "level 4 parity");
    CHECK(rs_parity_for_level(5) == -1, "level 5 rejected");
    CHECK(rs_parity_for_level(-1) == -1, "level -1 rejected");
    CHECK(rs_data_per_block(32) == 223, "k for p=32");
    CHECK(rs_data_per_block(8) == 247, "k for p=8");
    CHECK(rs_data_per_block(0) == 255, "k for p=0");
    CHECK(rs_encoded_len(0, 32) == 0, "empty encodes to 0");
    CHECK(rs_encoded_len(223, 32) == 255, "223 bytes -> one full block");
    CHECK(rs_encoded_len(224, 32) == 255 + 1 + 32, "224 bytes -> full + short");
    CHECK(rs_encoded_len(446, 32) == 510, "446 bytes -> two full blocks");
    CHECK(rs_encoded_len(100, 0) == 100, "parity 0 is passthrough");
}

static void test_roundtrips(void)
{
    static const size_t lens[] = { 0, 1, 2, 100, 222, 223, 224, 225,
                                   255, 446, 447, 500, 1000, 4096, 65536 };
    static const int parities[] = { 0, 8, 16, 24, 32 };
    size_t li, pi;
    for (pi = 0; pi < sizeof parities / sizeof parities[0]; pi++) {
        int p = parities[pi];
        for (li = 0; li < sizeof lens / sizeof lens[0]; li++) {
            size_t len = lens[li];
            size_t elen = rs_encoded_len(len, p);
            uint8_t *data = malloc(len ? len : 1);
            uint8_t *enc = malloc(elen ? elen : 1);
            uint8_t *enc2 = malloc(elen ? elen : 1);
            uint8_t *dec = malloc(len ? len : 1);
            int corr = -1, rc;
            rnd_bytes(data, len);
            rc = (int)rs_encode(data, len, p, enc);
            CHECK(rc == (int)elen, "encode length len=%zu p=%d", len, p);
            rc = (int)rs_encode(data, len, p, enc2);
            CHECK(rc == (int)elen && memcmp(enc, enc2, elen) == 0,
                  "determinism len=%zu p=%d", len, p);
            rc = rs_decode(enc, elen, len, p, dec, &corr);
            CHECK(rc == 0 && corr == 0 && memcmp(data, dec, len) == 0,
                  "clean roundtrip len=%zu p=%d", len, p);
            free(data);
            free(enc);
            free(enc2);
            free(dec);
        }
    }
}

static void test_encoder_crosscheck(void)
{
    static const int parities[] = { 8, 16, 24, 32 };
    size_t pi, trial;
    t_init();
    for (pi = 0; pi < sizeof parities / sizeof parities[0]; pi++) {
        int p = parities[pi];
        int k = 255 - p;
        for (trial = 0; trial < 200; trial++) {
            /* Random block length: full blocks and shortened ones. */
            size_t dlen = 1 + (rnd32() % (uint32_t)k);
            uint8_t *data = malloc(dlen);
            uint8_t *mine = malloc(dlen + (size_t)p);
            uint8_t *ref = malloc(dlen + (size_t)p);
            uint8_t full[255];
            int rc;
            rnd_bytes(data, dlen);
            rc = rs_encode_block(data, dlen, p, mine);
            CHECK(rc == 0, "encode_block rc p=%d dlen=%zu", p, dlen);
            t_encode_block(data, dlen, p, ref);
            CHECK(memcmp(mine, ref, dlen + (size_t)p) == 0,
                  "encoder matches independent impl p=%d dlen=%zu", p, dlen);
            /* Syndrome-zero on the reconstructed full word. */
            memset(full, 0, sizeof full);
            memcpy(full, mine, dlen);
            memcpy(full + k, mine + dlen, (size_t)p);
            CHECK(t_syndromes_zero(full, 255, p),
                  "syndromes zero p=%d dlen=%zu", p, dlen);
            free(data);
            free(mine);
            free(ref);
        }
    }
}

/* Corrupt exactly nerr distinct symbols of buf (length n) at
 * pseudo-random positions, each XORed with a random nonzero byte.
 * Positions are returned in pos_out when non-NULL. */
static void corrupt_symbols(uint8_t *buf, size_t n, int nerr,
                            long *pos_out)
{
    long picked[64];
    int i;
    for (i = 0; i < nerr; i++) {
        long pos;
        int dup, q;
        do {
            pos = (long)(rnd32() % (uint32_t)n);
            dup = 0;
            for (q = 0; q < i; q++)
                if (picked[q] == pos)
                    dup = 1;
        } while (dup);
        picked[i] = pos;
        if (pos_out)
            pos_out[i] = pos;
        buf[pos] ^= (uint8_t)(1 + (rnd32() % 255));
    }
}

/* One corruption trial: encode data, corrupt the encoded buffer,
 * decode, and check the outcome. When recover is set, the decode
 * must succeed and return the exact original; otherwise it must
 * not return the original (rc != 0, or rc == 0 with wrong data,
 * which counts as a miscorrection and fails the test). */
static void corruption_trial(const uint8_t *data, size_t len, int p,
                             int nerr, int recover, int burst)
{
    size_t elen = rs_encoded_len(len, p);
    uint8_t *enc = malloc(elen ? elen : 1);
    uint8_t *dec = malloc(len ? len : 1);
    int corr = -1, rc, i;
    rs_encode(data, len, p, enc);
    if (burst) {
        /* One contiguous run of nerr bytes inside a single block:
         * start it at a random offset within the first block. */
        size_t start = (size_t)(rnd32() % 200);
        if (start + (size_t)nerr > elen)
            start = 0;
        for (i = 0; i < nerr; i++)
            enc[start + (size_t)i] ^= (uint8_t)(1 + (rnd32() % 255));
    } else {
        corrupt_symbols(enc, elen, nerr, NULL);
    }
    rc = rs_decode(enc, elen, len, p, dec, &corr);
    if (recover) {
        CHECK(rc == 0, "recover rc len=%zu p=%d nerr=%d burst=%d",
              len, p, nerr, burst);
        if (rc == 0) {
            CHECK(corr == nerr, "corrected count len=%zu p=%d nerr=%d",
                  len, p, nerr);
            CHECK(memcmp(data, dec, len) == 0,
                  "recover data len=%zu p=%d nerr=%d burst=%d",
                  len, p, nerr, burst);
        }
    } else {
        if (rc == 0 && memcmp(data, dec, len) == 0) {
            /* t+1 errors decoded back to the original: only
             * possible if the corruption cancelled itself out,
             * which cannot happen (every corrupted byte changed).
             * Treat as a hard failure. */
            CHECK(0, "t+1 errors decoded to original len=%zu p=%d nerr=%d",
                  len, p, nerr);
        } else if (rc == 0) {
            CHECK(0, "MIS_CORRECTION len=%zu p=%d nerr=%d burst=%d",
                  len, p, nerr, burst);
        }
    }
    free(enc);
    free(dec);
}

static void test_corruption(void)
{
    static const int parities[] = { 8, 16, 24, 32 };
    static const size_t lens[] = { 223, 224, 500, 1000, 5000 };
    size_t pi, li;
    int e, trial;
    for (pi = 0; pi < sizeof parities / sizeof parities[0]; pi++) {
        int p = parities[pi];
        int t = p / 2;
        for (li = 0; li < sizeof lens / sizeof lens[0]; li++) {
            size_t len = lens[li];
            uint8_t *data = malloc(len);
            rnd_bytes(data, len);
            /* Every error count up to t must recover, scattered
             * and burst, several trials each. */
            for (e = 1; e <= t; e++) {
                for (trial = 0; trial < 3; trial++)
                    corruption_trial(data, len, p, e, 1, 0);
                for (trial = 0; trial < 3; trial++)
                    corruption_trial(data, len, p, e, 1, 1);
            }
            /* t+1 errors in one block must not come back as the
             * original. Scattered t+1 across a multi-block buffer
             * may still recover (errors spread over blocks), so
             * only the single-block lens prove failure here. */
            if (len <= 223) {
                for (trial = 0; trial < 5; trial++)
                    corruption_trial(data, len, p, t + 1, 0, 0);
                for (trial = 0; trial < 5; trial++)
                    corruption_trial(data, len, p, t + 1, 0, 1);
            }
            free(data);
        }
    }
}

/* Errors concentrated in the parity bytes alone must also be
 * corrected, and errors in the shortened last block. */
static void test_targeted(void)
{
    uint8_t data[500];
    uint8_t enc[600];
    uint8_t dec[500];
    size_t elen;
    int p = 32, corr = -1, rc, i;
    rnd_bytes(data, sizeof data);
    elen = rs_encode(data, sizeof data, p, enc);
    /* Corrupt 16 parity bytes of the first block (bytes 223..254). */
    for (i = 0; i < 16; i++)
        enc[223 + i] ^= 0x5a;
    rc = rs_decode(enc, elen, sizeof data, p, dec, &corr);
    CHECK(rc == 0 && corr == 16 && memcmp(data, dec, sizeof data) == 0,
          "16 parity-byte errors corrected");
    /* Shortened last block: 500 bytes at p=32 is 223 + 223 + 54, so
     * the last block holds 54 data bytes. Corrupt 10 of them plus
     * 6 of its parity bytes. */
    elen = rs_encode(data, sizeof data, p, enc);
    for (i = 0; i < 10; i++)
        enc[510 + i] ^= 0xa5;
    for (i = 0; i < 6; i++)
        enc[510 + 54 + i] ^= 0x3c;
    rc = rs_decode(enc, elen, sizeof data, p, dec, &corr);
    CHECK(rc == 0 && corr == 16 && memcmp(data, dec, sizeof data) == 0,
          "shortened last block: 16 errors corrected");
    /* One byte too many in that last block: 17 errors, must fail. */
    elen = rs_encode(data, sizeof data, p, enc);
    for (i = 0; i < 17; i++)
        enc[510 + i] ^= 0x77;
    rc = rs_decode(enc, elen, sizeof data, p, dec, &corr);
    CHECK(rc != 0, "17 errors in one block rejected");
}

int main(void)
{
    test_levels();
    test_roundtrips();
    test_encoder_crosscheck();
    test_corruption();
    test_targeted();
    printf("rs_test: %d checks, %d failures\n", checks, fails);
    return fails ? 1 : 0;
}
