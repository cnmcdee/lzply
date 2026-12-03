/* bch_bench.c - micro-benchmark for the BCH layer (encode/decode).
 *
 * Times bch_encode / bch_decode on an in-memory blob (no LZMA, SHA or
 * I/O), so the numbers isolate the remainder + memcpy cost. Also times
 * a plain memcpy of the same size for reference, and verifies the
 * round-trip plus 1-bit-flip correction. The same binary measures the
 * CUDA path when linked with bch_cuda.o (dispatch lives inside
 * bch_encode/bch_decode); without it, it measures the CPU path.
 *
 * Usage: bch_bench [file] [reps]
 *   file: input blob (default: deterministic 50 MiB generated in RAM)
 *   reps: timed repetitions per case (default 5, median reported)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "bch.h"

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

/* Deterministic filler: xorshift64, fast and incompressible-ish. */
static void fill_pattern(uint8_t *buf, size_t len)
{
    uint64_t s = 0x9e3779b97f4a7c15ULL;
    size_t i = 0;
    while (i + 8 <= len) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        memcpy(buf + i, &s, 8);
        i += 8;
    }
    while (i < len) {
        s ^= s << 13; s ^= s >> 7; s ^= s << 17;
        buf[i++] = (uint8_t)s;
    }
}

static const bch_poly_t *poly_for(size_t len, int t)
{
    /* bch_poly_for_data(524000, t) returns the m=22 poly for that t:
     * 8*524000 + t*22 < 2^22-1, while m=21 (N=2^21-1) is too small. */
    const bch_poly_t *p = bch_poly_for_data(524000, t);
    (void)len;
    return p;
}

int main(int argc, char **argv)
{
    const char *path = argc > 1 ? argv[1] : NULL;
    int reps = argc > 2 ? atoi(argv[2]) : 5;
    if (reps < 1) reps = 1;
    if (reps > 21) reps = 21;

    uint8_t *data = NULL;
    size_t len = 0;
    if (path) {
        FILE *f = fopen(path, "rb");
        if (!f) { perror("fopen"); return 1; }
        fseek(f, 0, SEEK_END);
        long n = ftell(f);
        fseek(f, 0, SEEK_SET);
        if (n < 0) { fprintf(stderr, "ftell failed\n"); return 1; }
        len = (size_t)n;
        data = malloc(len ? len : 1);
        if (fread(data, 1, len, f) != len) { fprintf(stderr, "short read\n"); return 1; }
        fclose(f);
    } else {
        len = 50u << 20;
        data = malloc(len);
        fill_pattern(data, len);
    }
    printf("blob %zu bytes (%.3f MiB), reps %d\n", len,
           (double)len / 1048576.0, reps);

    double *ts = malloc(sizeof(double) * (size_t)reps);
    double s, e;

    /* memcpy reference */
    uint8_t *tmp = malloc(len ? len : 1);
    for (int i = 0; i < reps; i++) {
        s = now_s();
        memcpy(tmp, data, len);
        e = now_s();
        ts[i] = e - s;
    }
    printf("memcpy        : median %.4f s  %8.1f MB/s\n", median(ts, reps),
           (double)len / 1048576.0 / median(ts, reps));

    for (int ti = 0; ti < 2; ti++) {
        int t = ti == 0 ? 8 : 32;
        const bch_poly_t *p = poly_for(len, t);
        if (!p) { printf("t=%d: no poly\n", t); continue; }
        size_t maxd = bch_max_data(p);
        size_t blocks = (len + maxd - 1) / maxd;
        size_t eclen = bch_encoded_len(len, p);
        uint8_t *enc = malloc(eclen ? eclen : 1);
        uint8_t *dec = malloc(len ? len : 1);
        printf("t=%-2d poly id 0x%04x m=%d r=%d maxdata=%zu blocks=%zu stored=%zu (+%.2f%%)\n",
               t, p->id, p->m, p->r, maxd, blocks, eclen,
               100.0 * (double)(eclen - len) / (double)len);

        /* warmup + verify round-trip once */
        if (bch_encode(data, len, p, enc) != eclen) {
            printf("t=%d: encode failed\n", t); return 1;
        }
        int corr = 0;
        if (bch_decode(enc, eclen, len, p, dec, &corr) != 0 ||
            memcmp(dec, data, len) != 0) {
            printf("t=%d: round-trip FAILED\n", t); return 1;
        }
        /* 1-bit flip in the first block must still decode. */
        enc[0] ^= 0x01;
        corr = 0;
        if (bch_decode(enc, eclen, len, p, dec, &corr) != 0 ||
            memcmp(dec, data, len) != 0 || corr != 1) {
            printf("t=%d: 1-bit-flip decode FAILED (corr=%d)\n", t, corr);
            return 1;
        }
        enc[0] ^= 0x01;
        printf("t=%d: round-trip ok, 1-bit flip corrected (corr=1)\n", t);

        for (int i = 0; i < reps; i++) {
            s = now_s();
            if (bch_encode(data, len, p, enc) != eclen) { printf("encode fail\n"); return 1; }
            e = now_s();
            ts[i] = e - s;
        }
        double med = median(ts, reps);
        printf("t=%-2d encode   : median %.4f s  %8.1f MB/s\n", t, med,
               (double)len / 1048576.0 / med);
        for (int i = 0; i < reps; i++) {
            s = now_s();
            if (bch_decode(enc, eclen, len, p, dec, &corr) != 0) { printf("decode fail\n"); return 1; }
            e = now_s();
            ts[i] = e - s;
        }
        med = median(ts, reps);
        printf("t=%-2d decode   : median %.4f s  %8.1f MB/s (corr=%d)\n", t, med,
               (double)len / 1048576.0 / med, corr);
        free(enc);
        free(dec);
    }
    free(tmp);
    free(data);
    free(ts);
    printf("ALL OK\n");
    return 0;
}
