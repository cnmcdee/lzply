/* chase_bench.c - CPU vs CUDA Chase-1 benchmark for deep repair.
 *
 * Reproduces the GPU-day baseline: Chase-1 exhaustive scan of one
 * 524265-byte BCH block (m=22, t=8, -e4), 9 errors, nbits=4,194,296
 * trials, ~181 s single-core (~23,200 trials/s).
 *
 * Usage: chase_bench --cpu | --cuda [--nerr N] [--seed S]
 *   --cpu   : time bch_chase1_block (CPU reference)
 *   --cuda  : time the CUDA Chase-1 scan (chase_cuda.cu)
 * Prints: trials, split_pass, codewords, candidates, seconds,
 * trials/s, and whether the original data is among the candidates.
 * Exit 0 iff the original data is among the candidates.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include "bch.h"

#ifdef HAVE_CUDA
#include "chase_cuda.h"
#endif

#define DFLT_D 524265
#define DFLT_T 8
#define DFLT_NERR 9

static uint64_t rng_state;
static uint64_t xr(void)
{
    uint64_t x = rng_state;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    rng_state = x;
    return x * 0x2545F4914F6CDD1DULL;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static void flip_bit(uint8_t *buf, size_t pos)
{
    buf[pos >> 3] ^= (uint8_t)(1u << (7 - (pos & 7)));
}

/* FNV-1a hash over the candidate set, in order, for CPU/CUDA comparison. */
static uint64_t cands_hash(const uint8_t *cands, int nc, size_t D)
{
    uint64_t h = 0xcbf29ce484222325ULL;
    for (int i = 0; i < nc; i++) {
        const uint8_t *c = cands + (size_t)i * D;
        for (size_t j = 0; j < D; j++) {
            h ^= c[j];
            h *= 0x100000001b3ULL;
        }
    }
    return h;
}

int main(int argc, char **argv)
{
    int use_cuda = 0;
    int nerr = DFLT_NERR;
    uint64_t seed = 12345;
    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--cuda"))
            use_cuda = 1;
        else if (!strcmp(argv[i], "--cpu"))
            use_cuda = 0;
        else if (!strcmp(argv[i], "--nerr") && i + 1 < argc)
            nerr = atoi(argv[++i]);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            seed = strtoull(argv[++i], NULL, 10);
        else {
            fprintf(stderr, "usage: %s [--cpu|--cuda] [--nerr N] [--seed S]\n",
                    argv[0]);
            return 2;
        }
    }
    size_t D = DFLT_D;
    int t = DFLT_T;
    const bch_poly_t *p = bch_poly_for_data(D, t);
    if (!p) {
        fprintf(stderr, "no poly for D=%zu t=%d\n", D, t);
        return 1;
    }
    size_t slen = bch_block_stored_len(D, p);
    size_t nbits = (size_t)8 * D + (size_t)p->r;
    printf("poly: m=%d t=%d r=%d id=%04x D=%zu stored=%zu nbits=%zu\n",
           p->m, p->t, p->r, p->id, D, slen, nbits);
    fflush(stdout);
    uint8_t *data = malloc(D), *enc = malloc(slen), *dec = malloc(D);
    uint8_t *cands = malloc((size_t)BCH_CHASE_MAX_CANDS * D);
    if (!data || !enc || !dec || !cands)
        return 1;
    rng_state = seed;
    for (size_t i = 0; i < D; i++)
        data[i] = (uint8_t)xr();
    if (bch_encode_block(data, D, p, enc) != 0) {
        fprintf(stderr, "encode failed\n");
        return 1;
    }
    /* flip nerr distinct bit positions, deterministic */
    rng_state = seed ^ 0x9e3779b97f4a7c15ULL;
    size_t *errpos = malloc(sizeof(size_t) * (size_t)nerr);
    for (int i = 0; i < nerr; i++) {
        size_t pos;
        int dup;
        do {
            pos = (size_t)(xr() % nbits);
            dup = 0;
            for (int j = 0; j < i; j++)
                if (errpos[j] == pos)
                    dup = 1;
        } while (dup);
        errpos[i] = pos;
        flip_bit(enc, pos);
    }
    printf("flipped %d bits at:", nerr);
    for (int i = 0; i < nerr; i++)
        printf(" %zu", errpos[i]);
    printf("\n");
    fflush(stdout);
    /* control: standard decode must fail */
    if (bch_decode_block(enc, slen, D, p, dec, NULL) == 0) {
        fprintf(stderr,
                "control FAILED: standard decode succeeded on %d-error word\n",
                nerr);
        return 1;
    }
    printf("control: standard decode fails as expected\n");
    fflush(stdout);
    size_t *susp = malloc(sizeof(size_t) * BCH_CHASE_MAX_SUSPECTS);
    int ns = bch_suspect_positions(enc, slen, D, p, susp, BCH_CHASE_MAX_SUSPECTS);
    printf("suspects: %d\n", ns);
    fflush(stdout);

    double t0 = now_s();
    long trials = 0, split_pass = 0, codewords = 0;
    int nc = 0;
    if (!use_cuda) {
        bch_chase_stats_t cs;
        nc = bch_chase1_block(enc, slen, D, p, cands, BCH_CHASE_MAX_CANDS,
                              susp, ns, &cs, -1);
        trials = cs.trials;
        split_pass = cs.split_pass;
        codewords = cs.codewords;
        printf("cpu: nc=%d partial=%d\n", nc, cs.partial);
    } else {
#ifdef HAVE_CUDA
        nc = chase_cuda_scan1(enc, slen, D, p, cands, BCH_CHASE_MAX_CANDS,
                              susp, ns, &trials, &split_pass, &codewords);
        printf("cuda: nc=%d\n", nc);
#else
        fprintf(stderr, "built without CUDA support\n");
        return 1;
#endif
    }
    double dt = now_s() - t0;
    if (nc < 0) {
        fprintf(stderr, "scan failed\n");
        return 1;
    }
    printf("trials=%ld split_pass=%ld codewords=%ld candidates=%d\n",
           trials, split_pass, codewords, nc);
    printf("time=%.3f s  rate=%.0f trials/s\n", dt, trials / dt);
    printf("cands_hash=0x%016llx\n",
           (unsigned long long)cands_hash(cands, nc, D));
    int found = 0;
    for (int i = 0; i < nc; i++)
        if (memcmp(cands + (size_t)i * D, data, D) == 0)
            found = 1;
    printf("original among candidates: %s\n", found ? "YES" : "NO");
    return found ? 0 : 1;
}
