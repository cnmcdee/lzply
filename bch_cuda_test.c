/* bch_cuda_test.c - verification + benchmark for the CUDA BCH path.
 *
 * 1. Correctness: for t in {1,2,4,8,16,32} and a spread of blob sizes
 *    (1 B .. 1 MiB, incl. chunk and block boundaries), GPU encode must
 *    be byte-identical to a CPU reference encode built block-by-block
 *    from the INDEPENDENT brute-force remainder (bit-by-bit long
 *    division -- no table LFSR, no dispatch, so the comparison cannot
 *    be circular: for len >= 1MB bch_encode itself dispatches to the
 *    GPU). GPU decode of a CPU-encoded blob (clean, and with up to t
 *    flipped bits in one block) must match a per-block CPU decode via
 *    bch_decode_block; a t+1-bit flip must make GPU and CPU decode
 *    agree.
 * 2. Benchmark: GPU encode/decode MB/s at 1/4/50 MB for t=8/32
 *    (median of 5), via the direct CUDA entry points and via the
 *    bch_encode/bch_decode dispatch (they must agree -- dispatch
 *    overhead ~0). The first CUDA call (table build + context init)
 *    is timed separately from steady state. True CPU numbers come
 *    from bch_bench_cpu (built without bch_cuda.o); compare against
 *    those in the report.
 *
 * Usage: bch_cuda_test [datafile]
 *   datafile: blob for the benchmark (default: generated 50 MiB).
 * Exit 0 only if every check passes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "bch.h"
#include "bch_cuda.h"

static int fails = 0;
static int checks = 0;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } \
} while (0)

static uint64_t rng_state = 0x12345678abcdefULL;
static uint64_t xr(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

static void rand_bytes(uint8_t *buf, size_t n)
{
    for (size_t i = 0; i < n; i++)
        buf[i] = (uint8_t)(xr() & 0xff);
}

static void flip_bits(uint8_t *buf, size_t nbits, int k)
{
    size_t *pos = malloc(sizeof(size_t) * (size_t)(k > 0 ? k : 1));
    int got = 0;
    while (got < k) {
        size_t p = (size_t)(xr() % nbits);
        int dup = 0;
        for (int i = 0; i < got; i++)
            if (pos[i] == p)
                dup = 1;
        if (!dup)
            pos[got++] = p;
    }
    for (int i = 0; i < k; i++)
        buf[pos[i] / 8] ^= (uint8_t)(1u << (7 - (pos[i] % 8)));
    free(pos);
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec * 1e-9;
}

static int cmp_dbl(const void *a, const void *b)
{
    double x = *(const double *)a, y = *(const double *)b;
    return (x > y) - (x < y);
}

static double median(double *v, int n)
{
    qsort(v, (size_t)n, sizeof(double), cmp_dbl);
    return v[n / 2];
}

static int t_index(int t)
{
    switch (t) {
    case 1:  return 0;
    case 2:  return 1;
    case 4:  return 2;
    case 8:  return 3;
    case 16: return 4;
    case 32: return 5;
    default: return -1;
    }
}

/* Same selection as lzply_lib: auto-pick, else largest m for the t. */
static const bch_poly_t *test_poly(size_t len, int t)
{
    const bch_poly_t *p = bch_poly_for_data(len, t);
    if (p)
        return p;
    int ti = t_index(t);
    if (ti < 0)
        return NULL;
    for (int m = BCH_MAX_M; m >= BCH_MIN_M; m--) {
        uint16_t id = bch_poly_by_mt[m - BCH_MIN_M][ti];
        if (id)
            return bch_poly_by_id(id);
    }
    return NULL;
}

/* CPU reference encode: block-by-block, brute-force remainder. */
static void ref_encode(const uint8_t *data, size_t len,
                       const bch_poly_t *p, uint8_t *out)
{
    size_t maxd = bch_max_data(p);
    size_t off = 0, woff = 0;
    if (len == 0) {
        if (bch_remainder_bruteforce(data, 0, p, out) != 0) {
            printf("ref_encode: bruteforce failed\n");
            exit(1);
        }
        return;
    }
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > maxd)
            chunk = maxd;
        size_t nb = bch_block_stored_len(chunk, p) - chunk;
        uint8_t *rem = malloc(nb);
        if (bch_remainder_bruteforce(data + off, chunk, p, rem) != 0) {
            printf("ref_encode: bruteforce failed\n");
            exit(1);
        }
        memcpy(out + woff, data + off, chunk);
        memcpy(out + woff + chunk, rem, nb);
        free(rem);
        woff += bch_block_stored_len(chunk, p);
        off += chunk;
    }
}

/* CPU reference decode: block-by-block via bch_decode_block.
 * Returns 0 ok, -1 uncorrectable. */
static int ref_decode(const uint8_t *in, size_t len, size_t orig_len,
                      const bch_poly_t *p, uint8_t *out, int *corrected)
{
    if (corrected)
        *corrected = 0;
    size_t maxd = bch_max_data(p);
    size_t off = 0, roff = 0;
    int total = 0;
    if (orig_len == 0) {
        if (len != bch_block_stored_len(0, p))
            return -1;
        int c1 = 0;
        if (bch_decode_block(in, len, 0, p, out, &c1) != 0)
            return -1;
        if (corrected)
            *corrected = c1;
        return 0;
    }
    while (off < orig_len) {
        size_t chunk = orig_len - off;
        if (chunk > maxd)
            chunk = maxd;
        size_t slen = bch_block_stored_len(chunk, p);
        if (roff + slen > len)
            return -1;
        int c1 = 0;
        if (bch_decode_block(in + roff, slen, chunk, p, out + off, &c1) != 0)
            return -1;
        total += c1;
        roff += slen;
        off += chunk;
    }
    if (corrected)
        *corrected = total;
    return 0;
}

static void correctness_case(const uint8_t *data, size_t len, int t)
{
    const bch_poly_t *p = test_poly(len, t);
    if (!p) {
        printf("SKIP t=%d len=%zu: no poly\n", t, len);
        return;
    }
    size_t eclen = bch_encoded_len(len, p);
    uint8_t *enc_cpu = malloc(eclen ? eclen : 1);
    uint8_t *enc_gpu = malloc(eclen ? eclen : 1);
    uint8_t *dec = malloc(len ? len : 1);
    uint8_t *dec2 = malloc(len ? len : 1);
    uint8_t *work = malloc(eclen ? eclen : 1);
    if (!enc_cpu || !enc_gpu || !dec || !dec2 || !work) {
        printf("OOM\n");
        exit(1);
    }
    ref_encode(data, len, p, enc_cpu);
    size_t gn = bch_cuda_encode(data, len, p, enc_gpu);
    CHECK(gn == eclen, "t=%d len=%zu gpu encode len %zu != %zu",
          t, len, gn, eclen);
    CHECK(gn == eclen && memcmp(enc_cpu, enc_gpu, eclen) == 0,
          "t=%d len=%zu poly 0x%04x m=%d gpu encode != cpu(bruteforce) encode",
          t, len, p->id, p->m);
    /* clean decode both ways */
    int cc = -1, gc = -1;
    CHECK(ref_decode(enc_cpu, eclen, len, p, dec, &cc) == 0 &&
              memcmp(dec, data, len) == 0,
          "t=%d len=%zu cpu decode of cpu encode", t, len);
    CHECK(bch_cuda_decode(enc_cpu, eclen, len, p, dec2, &gc) == 0 &&
              memcmp(dec2, data, len) == 0 && gc == 0,
          "t=%d len=%zu gpu decode of cpu encode (gc=%d)", t, len, gc);
    CHECK(ref_decode(enc_gpu, eclen, len, p, dec, &cc) == 0 &&
              memcmp(dec, data, len) == 0,
          "t=%d len=%zu cpu decode of gpu encode", t, len);
    CHECK(bch_cuda_decode(enc_gpu, eclen, len, p, dec2, &gc) == 0 &&
              memcmp(dec2, data, len) == 0 && gc == 0,
          "t=%d len=%zu gpu decode of gpu encode", t, len);
    /* dirty decode: flip k<=t bits in the first block. */
    if (len > 0) {
        size_t first = len < bch_max_data(p) ? len : bch_max_data(p);
        size_t nbits = (size_t)8 * first + p->r;
        int k = t < 3 ? t : 3;
        memcpy(work, enc_cpu, eclen);
        flip_bits(work, nbits, k);
        int rc_cpu = ref_decode(work, eclen, len, p, dec, &cc);
        int rc_gpu = bch_cuda_decode(work, eclen, len, p, dec2, &gc);
        CHECK(rc_cpu == rc_gpu,
              "t=%d len=%zu %d-bit flip: cpu rc=%d gpu rc=%d",
              t, len, k, rc_cpu, rc_gpu);
        if (rc_cpu == 0)
            CHECK(memcmp(dec, dec2, len) == 0 && cc == gc,
                  "t=%d len=%zu %d-bit flip: decoded bytes/corr differ (cc=%d gc=%d)",
                  t, len, k, cc, gc);
        /* t+1 bits in one block: GPU and CPU decode must agree. */
        memcpy(work, enc_cpu, eclen);
        flip_bits(work, nbits, t + 1);
        rc_cpu = ref_decode(work, eclen, len, p, dec, &cc);
        rc_gpu = bch_cuda_decode(work, eclen, len, p, dec2, &gc);
        CHECK(rc_cpu == rc_gpu,
              "t=%d len=%zu %d-bit flip: cpu rc=%d gpu rc=%d (must agree)",
              t, len, t + 1, rc_cpu, rc_gpu);
        if (rc_cpu == 0)
            CHECK(memcmp(dec, dec2, len) == 0,
                  "t=%d len=%zu %d-bit flip: both decoded but differ",
                  t, len, t + 1);
    }
    free(enc_cpu);
    free(enc_gpu);
    free(dec);
    free(dec2);
    free(work);
}

static void bench_case(const uint8_t *data, size_t len, int t)
{
    const bch_poly_t *p = test_poly(len, t);
    if (!p) {
        printf("SKIP bench t=%d len=%zu: no poly\n", t, len);
        return;
    }
    size_t eclen = bch_encoded_len(len, p);
    uint8_t *enc = malloc(eclen);
    uint8_t *enc2 = malloc(eclen);
    uint8_t *dec = malloc(len);
    double ts[5];
    double s, e;
    int corr = 0;

    /* first-call timing (table build + context init) */
    s = now_s();
    size_t gn = bch_cuda_encode(data, len, p, enc2);
    e = now_s();
    printf("t=%-2d len=%8zu first-gpu-encode %7.4f s (%7.1f MB/s, incl table build)\n",
           t, len, e - s, (double)len / 1048576.0 / (e - s));
    if (gn != eclen) { printf("gpu enc fail\n"); exit(1); }
    /* steady-state GPU direct */
    for (int i = 0; i < 5; i++) {
        s = now_s();
        gn = bch_cuda_encode(data, len, p, enc2);
        e = now_s();
        ts[i] = e - s;
        if (gn != eclen) { printf("gpu enc fail\n"); exit(1); }
    }
    double gpu_enc = median(ts, 5);
    /* dispatch path (bch_encode): must match GPU direct */
    for (int i = 0; i < 5; i++) {
        s = now_s();
        if (bch_encode(data, len, p, enc) != eclen) { printf("disp enc fail\n"); exit(1); }
        e = now_s();
        ts[i] = e - s;
    }
    double disp_enc = median(ts, 5);
    printf("t=%-2d len=%8zu ENCODE gpu-direct %7.4f s %8.1f MB/s | dispatch %7.4f s %8.1f MB/s | equal=%d\n",
           t, len, gpu_enc, (double)len / 1048576.0 / gpu_enc,
           disp_enc, (double)len / 1048576.0 / disp_enc,
           memcmp(enc, enc2, eclen) == 0);
    for (int i = 0; i < 5; i++) {
        s = now_s();
        if (bch_cuda_decode(enc, eclen, len, p, dec, &corr) != 0) { printf("gpu dec fail\n"); exit(1); }
        e = now_s();
        ts[i] = e - s;
    }
    double gpu_dec = median(ts, 5);
    for (int i = 0; i < 5; i++) {
        s = now_s();
        if (bch_decode(enc, eclen, len, p, dec, &corr) != 0) { printf("disp dec fail\n"); exit(1); }
        e = now_s();
        ts[i] = e - s;
    }
    double disp_dec = median(ts, 5);
    printf("t=%-2d len=%8zu DECODE gpu-direct %7.4f s %8.1f MB/s | dispatch %7.4f s %8.1f MB/s\n",
           t, len, gpu_dec, (double)len / 1048576.0 / gpu_dec,
           disp_dec, (double)len / 1048576.0 / disp_dec);
    CHECK(memcmp(dec, data, len) == 0, "t=%d len=%zu bench round-trip", t, len);
    free(enc);
    free(enc2);
    free(dec);
}

int main(int argc, char **argv)
{
    printf("CUDA available: %d\n", bch_cuda_available());
    if (!bch_cuda_available()) {
        printf("NO CUDA DEVICE -- cannot test\n");
        return 1;
    }
    /* correctness grid */
    static const size_t sizes[] = { 1, 2, 100, 4095, 4096, 4097, 8192,
                                    65536, 524265, 524266, 1048576 };
    static const int ts_[] = { 1, 2, 4, 8, 16, 32 };
    size_t maxlen = 1048576;
    uint8_t *buf = malloc(maxlen);
    if (!buf) return 1;
    rand_bytes(buf, maxlen);
    for (size_t si = 0; si < sizeof(sizes) / sizeof(sizes[0]); si++) {
        for (size_t ti = 0; ti < sizeof(ts_) / sizeof(ts_[0]); ti++) {
            correctness_case(buf, sizes[si], ts_[ti]);
        }
    }
    printf("correctness: %d checks, %d failures\n", checks, fails);
    if (fails) {
        printf("CORRECTNESS FAILED\n");
        return 1;
    }
    /* benchmark data */
    uint8_t *big = NULL;
    size_t biglen = 0;
    if (argc > 1) {
        FILE *f = fopen(argv[1], "rb");
        if (!f) { perror("fopen"); return 1; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        biglen = (size_t)n;
        big = malloc(biglen);
        if (fread(big, 1, biglen, f) != biglen) { printf("short read\n"); return 1; }
        fclose(f);
    } else {
        biglen = 50u << 20;
        big = malloc(biglen);
        rand_bytes(big, biglen);
    }
    printf("bench blob %zu bytes (%.1f MiB)\n", biglen,
           (double)biglen / 1048576.0);
    for (size_t bi = 0; bi < 3; bi++) {
        size_t L = bi == 0 ? (1u << 20) : bi == 1 ? (4u << 20) : biglen;
        if (L > biglen)
            L = biglen;
        bench_case(big, L, 8);
        bench_case(big, L, 32);
    }
    free(buf);
    free(big);
    printf("checks=%d fails=%d %s\n", checks, fails,
           fails ? "FAILED" : "ALL OK");
    return fails ? 1 : 0;
}
