/* chase_cuda.cu - CUDA Chase-1 scan for deep repair (t=8, -e4).
 *
 * GPU mirror of bch_chase1_block (bch.c). One thread per trial
 * position runs Berlekamp-Massey + the lambda-splits test. Two
 * facts make the GPU version exactly equivalent to the CPU:
 *
 *  1. The CPU splits test is gcd(lambda, x^(2^m)-x) of degree L.
 *     x^(2^m)-x is squarefree, so that gcd has degree L iff lambda
 *     divides x^(2^m)-x iff x^(2^m) mod lambda == x. The kernel
 *     therefore computes h = x^(2^m) mod lambda by m repeated
 *     squarings and passes iff h == x, with no gcd at all.
 *     L <= 1 always splits, matching the CPU.
 *  2. BM's L is non-decreasing, so a trial whose L exceeds t at any
 *     point is doomed; the kernel exits early, and never writes C
 *     beyond index t. That is exactly equivalent: any such write
 *     would only raise the degree past t, and the final L would
 *     still exceed t (deg(C) after an update equals the new L).
 *
 * After the scan, a second kernel runs the Chien search in parallel
 * for the (few) positions that passed: one thread per (position,
 * codeword bit) evaluates lambda at that bit by Horner. The host
 * then verifies each survivor by the syndrome-zero check: the
 * syndrome of the corrected word is S ^ col(trial) ^
 * XOR col(root), and syndrome zero iff remainder zero (the
 * syndrome's roots close under conjugation to the generator, so a
 * degree-<r binary remainder with all 2t syndrome roots is 0).
 *
 * GF arithmetic on the device is shift-and-XOR in registers (like
 * gf_mul_slow); division uses log/exp tables (only ~12 divs per
 * trial, and the BM early exit usually fires before many).
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <cuda_runtime.h>
extern "C" {
#include "bch.h"
}
#include "chase_cuda.h"

/* Only t=8 (-e4) is implemented: the benchmark case. */
#define CT 8
#define CT2 (2 * CT)

#define CHASE_CUDA_MAX_PASS 1048576u /* 1M passing positions (expect ~135) */

/* ---- GF(2^m) device helpers ---- */

/* Shift-and-XOR multiply (identical to gf_mul_slow in bch.c). */
__device__ __forceinline__ uint32_t cu_gf_mul(uint32_t a, uint32_t b, uint32_t P, int m)
{
    uint32_t r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        b >>= 1;
        a <<= 1;
        if (a & (1u << m))
            a ^= P;
    }
    return r;
}

/* Division via log/exp tables (identical to gf_div_tab; b != 0 by
 * construction - a previous discrepancy). */
__device__ __forceinline__ uint32_t cu_gf_div_tab(uint32_t a, uint32_t b,
                                                  const uint32_t *d_log,
                                                  const uint32_t *d_exp,
                                                  uint32_t N)
{
    if (!a)
        return 0;
    int d = (int)d_log[a] - (int)d_log[b];
    if (d < 0)
        d += (int)N;
    return d_exp[d];
}

/* Berlekamp-Massey on 2*CT syndromes. Returns L (0..CT) with
 * lambda[0..L] filled, or -1 if L exceeds CT at any point (trial
 * doomed: L never decreases, so the CPU would reject it too). */
__device__ int cu_bm(const uint32_t *S, const uint32_t *d_log,
                     const uint32_t *d_exp, uint32_t N, uint32_t P, int m,
                     uint32_t *lambda)
{
    uint32_t C[CT + 1], B[CT + 1], Tm[CT + 1];
#pragma unroll
    for (int i = 0; i <= CT; i++)
        C[i] = B[i] = 0;
    C[0] = B[0] = 1;
    int L = 0, shift = 1;
    uint32_t b = 1;
    for (int n = 0; n < CT2; n++) {
        uint32_t d = S[n];
#pragma unroll
        for (int i = 1; i <= CT; i++)
            if (i <= L && C[i] && n - i >= 0)
                d ^= cu_gf_mul(C[i], S[n - i], P, m);
        if (d == 0) {
            shift++;
            continue;
        }
#pragma unroll
        for (int i = 0; i <= CT; i++)
            Tm[i] = C[i];
        uint32_t coef = cu_gf_div_tab(d, b, d_log, d_exp, N);
        int lim = CT - shift;
#pragma unroll
        for (int i = 0; i <= CT; i++)
            if (i <= lim && B[i])
                C[i + shift] ^= cu_gf_mul(coef, B[i], P, m);
        if (2 * L <= n) {
            L = n + 1 - L;
            if (L > CT)
                return -1;
#pragma unroll
            for (int i = 0; i <= CT; i++)
                B[i] = Tm[i];
            b = d;
            shift = 1;
        } else {
            shift++;
        }
    }
#pragma unroll
    for (int i = 0; i <= L; i++)
        lambda[i] = C[i];
    return L;
}

/* out = a^2 mod mod (mod monic of degree L, 1 <= L <= CT). */
__device__ void cu_square_mod(const uint32_t *a, int L, const uint32_t *mod,
                              uint32_t P, int m, uint32_t *out)
{
    uint32_t prod[2 * CT + 1];
#pragma unroll
    for (int i = 0; i <= 2 * CT; i++)
        prod[i] = 0;
#pragma unroll
    for (int i = 0; i < CT; i++)
        if (i < L && a[i])
            prod[2 * i] ^= cu_gf_mul(a[i], a[i], P, m);
    for (int k = 2 * L - 2; k >= L; k--) {
        uint32_t c = prod[k];
        if (!c)
            continue;
        prod[k] = 0;
#pragma unroll
        for (int j = 0; j < CT; j++)
            if (j < L && mod[j])
                prod[k - L + j] ^= cu_gf_mul(c, mod[j], P, m);
    }
#pragma unroll
    for (int i = 0; i <= CT; i++)
        out[i] = (i < L) ? prod[i] : 0;
}

/* Splits test: h = x^(2^m) mod lambda; splits iff h == x (see the
 * header comment for why this is exactly the CPU's gcd test). */
__device__ int cu_lambda_splits(const uint32_t *lambda, int L, int m, uint32_t P)
{
    if (L <= 1)
        return 1;
    uint32_t cur[CT + 1], nxt[CT + 1];
#pragma unroll
    for (int i = 0; i <= CT; i++)
        cur[i] = nxt[i] = 0;
    cur[1] = 1;
    for (int i = 0; i < m; i++) {
        cu_square_mod(cur, L, lambda, P, m, nxt);
#pragma unroll
        for (int j = 0; j <= CT; j++)
            cur[j] = nxt[j];
    }
    cur[1] ^= 1; /* h = cur - x */
#pragma unroll
    for (int j = 0; j < CT; j++)
        if (j < L && cur[j])
            return 0;
    return 1;
}

/* ---- kernel 1: BM + splits scan, one thread per trial position ---- */
__global__ void chase1_scan_kernel(const uint32_t *d_S, const uint32_t *d_exp,
                                   const uint32_t *d_log, uint32_t N, uint32_t P,
                                   int m, size_t nbits, uint32_t *d_pass,
                                   uint32_t *d_pass_lambda, uint32_t *d_pass_L,
                                   unsigned int *d_npass, unsigned long long *d_split_pass)
{
    size_t pp = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    if (pp >= nbits)
        return;
    uint32_t K = (uint32_t)(nbits - 1 - pp);
    uint32_t Sp[CT2];
#pragma unroll
    for (int j = 1; j <= CT2; j++) {
        uint32_t e = (uint32_t)(((uint64_t)j * K) % N);
        Sp[j - 1] = d_S[j - 1] ^ d_exp[e];
    }
    uint32_t lambda[CT + 1];
    int L = cu_bm(Sp, d_log, d_exp, N, P, m, lambda);
    if (L < 0)
        return;
    uint32_t inv = cu_gf_div_tab(1, lambda[L], d_log, d_exp, N);
    uint32_t mono[CT + 1];
#pragma unroll
    for (int i = 0; i <= L; i++)
        mono[i] = cu_gf_mul(lambda[i], inv, P, m);
    if (!cu_lambda_splits(mono, L, m, P))
        return;
    atomicAdd(d_split_pass, 1ULL);
    unsigned int idx = atomicAdd(d_npass, 1u);
    if (idx >= CHASE_CUDA_MAX_PASS)
        return;
    d_pass[idx] = (uint32_t)pp;
    d_pass_L[idx] = (uint32_t)L;
#pragma unroll
    for (int i = 0; i <= CT; i++)
        d_pass_lambda[(size_t)idx * (CT + 1) + i] = (i <= L) ? mono[i] : 0;
}

/* ---- kernel 2: parallel Chien search for the survivors ----
 * One thread per (survivor, codeword bit): evaluates lambda at
 * x_p = alpha^(p-(n-1)) by Horner and records p if it is a root. */
__global__ void chase1_chien_kernel(const uint32_t *d_pass_lambda,
                                    const uint32_t *d_pass_L,
                                    const uint32_t *d_exp, uint32_t N,
                                    uint32_t P, int m, size_t nbits,
                                    unsigned int npass, uint32_t *d_roots,
                                    uint32_t *d_nroots)
{
    size_t tid = (size_t)blockIdx.x * blockDim.x + threadIdx.x;
    size_t total = (size_t)npass * nbits;
    if (tid >= total)
        return;
    unsigned int pi = (unsigned int)(tid / nbits);
    size_t p = tid % nbits;
    uint32_t L = d_pass_L[pi];
    const uint32_t *lam = d_pass_lambda + (size_t)pi * (CT + 1);
    long long off = (long long)p - (long long)(nbits - 1);
    long long em = off % (long long)N;
    if (em < 0)
        em += (long long)N;
    uint32_t x = d_exp[em];
    uint32_t v = lam[L];
    for (int j = (int)L - 1; j >= 0; j--)
        v = cu_gf_mul(v, x, P, m) ^ lam[j];
    if (v == 0) {
        unsigned int idx = atomicAdd(&d_nroots[pi], 1u);
        if (idx < (unsigned int)CT)
            d_roots[(size_t)pi * CT + idx] = (uint32_t)p;
    }
}

/* ---- host side ---- */

int chase_cuda_available(void)
{
    int n = 0;
    if (cudaGetDeviceCount(&n) != cudaSuccess)
        return 0;
    return n > 0;
}

/* GF(2^m) exp/log tables, built once per m and cached (host + device). */
typedef struct {
    int m;
    uint32_t N, P;
    uint32_t *h_exp; /* host copy, for the syndrome-zero check */
    uint32_t *d_exp, *d_log;
} cu_tables_t;
static cu_tables_t g_tab;

static uint32_t gf_mul_alpha_h(uint32_t x, uint32_t P, int m)
{
    uint32_t top = (x >> (m - 1)) & 1u;
    x <<= 1;
    if (top)
        x ^= P;
    return x & ((1u << m) - 1);
}

static int cu_tables_for(int m)
{
    if (g_tab.m == m && g_tab.d_exp)
        return 0;
    uint32_t P = bch_prim_poly[m];
    uint32_t N = (1u << m) - 1;
    uint32_t *exp = (uint32_t *)malloc((size_t)(N + 1) * sizeof(uint32_t));
    uint32_t *log = (uint32_t *)malloc((size_t)(N + 1) * sizeof(uint32_t));
    if (!exp || !log) {
        free(exp);
        free(log);
        return -1;
    }
    uint32_t x = 1;
    for (uint32_t i = 0; i <= N; i++) {
        exp[i] = x;
        log[x] = i;
        x = gf_mul_alpha_h(x, P, m);
    }
    log[0] = 0;
    uint32_t *d_exp = NULL, *d_log = NULL;
    if (cudaMalloc(&d_exp, (size_t)(N + 1) * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&d_log, (size_t)(N + 1) * sizeof(uint32_t)) != cudaSuccess ||
        cudaMemcpy(d_exp, exp, (size_t)(N + 1) * sizeof(uint32_t),
                   cudaMemcpyHostToDevice) != cudaSuccess ||
        cudaMemcpy(d_log, log, (size_t)(N + 1) * sizeof(uint32_t),
                   cudaMemcpyHostToDevice) != cudaSuccess) {
        cudaFree(d_exp);
        cudaFree(d_log);
        free(exp);
        free(log);
        return -1;
    }
    free(g_tab.h_exp);
    g_tab.m = m;
    g_tab.N = N;
    g_tab.P = P;
    g_tab.h_exp = exp;
    g_tab.d_exp = d_exp;
    g_tab.d_log = d_log;
    free(log); /* device copy kept; host log not needed */
    return 0;
}

static void flip_bit(uint8_t *buf, size_t pos)
{
    buf[pos >> 3] ^= (uint8_t)(1u << (7 - (pos & 7)));
}

int chase_cuda_scan1(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     long *trials_out, long *split_pass_out,
                     long *codewords_out)
{
    if (!in || !p || !cands || max_cands <= 0 || !trials_out ||
        !split_pass_out || !codewords_out)
        return -1;
    if (p->t != CT)
        return -2; /* only t=8 implemented */
    if (!chase_cuda_available())
        return -2;
    size_t stored = bch_block_stored_len(data_len, p);
    if (in_len != stored)
        return -1;
    int r = p->r, m = p->m;
    uint32_t N = (1u << m) - 1;
    uint32_t P = bch_prim_poly[m];
    size_t nbits = (size_t)8 * data_len + (size_t)r;

    /* syndrome; also the clean-word early out (same as chase_setup) */
    uint32_t S[CT2];
    int src = bch_block_syndrome(in, in_len, data_len, p, S);
    if (src < 0)
        return -1;
    if (src == 1) {
        *trials_out = 0;
        *split_pass_out = 0;
        *codewords_out = 0;
        return 0;
    }
    if (cu_tables_for(m) != 0)
        return -2;

    uint32_t *d_S = NULL, *d_pass = NULL, *d_pass_lambda = NULL,
             *d_pass_L = NULL, *d_roots = NULL, *d_nroots = NULL;
    unsigned int *d_npass = NULL;
    unsigned long long *d_split_pass = NULL;
    unsigned int npass = 0;
    unsigned long long split_pass = 0;
    int rc = -2;
    long codewords = 0;
    int nc = 0;
    uint32_t *h_pass = NULL, *h_pass_L = NULL, *h_roots = NULL, *h_nroots = NULL;

    if (cudaMalloc(&d_S, CT2 * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&d_pass, CHASE_CUDA_MAX_PASS * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&d_pass_lambda, (size_t)CHASE_CUDA_MAX_PASS * (CT + 1) * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&d_pass_L, CHASE_CUDA_MAX_PASS * sizeof(uint32_t)) != cudaSuccess ||
        cudaMalloc(&d_npass, sizeof(unsigned int)) != cudaSuccess ||
        cudaMalloc(&d_split_pass, sizeof(unsigned long long)) != cudaSuccess)
        goto out;
    if (cudaMemcpy(d_S, S, CT2 * sizeof(uint32_t), cudaMemcpyHostToDevice) != cudaSuccess)
        goto out;
    if (cudaMemset(d_npass, 0, sizeof(unsigned int)) != cudaSuccess ||
        cudaMemset(d_split_pass, 0, sizeof(unsigned long long)) != cudaSuccess)
        goto out;

    /* kernel 1: BM + splits scan */
    {
        int block = 256;
        size_t grid = (nbits + (size_t)block - 1) / (size_t)block;
        chase1_scan_kernel<<<grid, block>>>(d_S, g_tab.d_exp, g_tab.d_log, N, P, m,
                                            nbits, d_pass, d_pass_lambda, d_pass_L,
                                            d_npass, d_split_pass);
        if (cudaDeviceSynchronize() != cudaSuccess)
            goto out;
    }
    if (cudaMemcpy(&npass, d_npass, sizeof(unsigned int), cudaMemcpyDeviceToHost) != cudaSuccess ||
        cudaMemcpy(&split_pass, d_split_pass, sizeof(unsigned long long), cudaMemcpyDeviceToHost) != cudaSuccess)
        goto out;
    *split_pass_out = (long)split_pass;
    *trials_out = (long)nbits;
    if (npass > CHASE_CUDA_MAX_PASS)
        npass = CHASE_CUDA_MAX_PASS; /* truncated; not expected (~135) */

    if (npass > 0) {
        h_pass = (uint32_t *)malloc((size_t)npass * sizeof(uint32_t));
        h_pass_L = (uint32_t *)malloc((size_t)npass * sizeof(uint32_t));
        h_roots = (uint32_t *)malloc((size_t)npass * CT * sizeof(uint32_t));
        h_nroots = (uint32_t *)malloc((size_t)npass * sizeof(uint32_t));
        if (!h_pass || !h_pass_L || !h_roots || !h_nroots)
            goto out;
        if (cudaMemcpy(h_pass, d_pass, (size_t)npass * sizeof(uint32_t),
                       cudaMemcpyDeviceToHost) != cudaSuccess ||
            cudaMemcpy(h_pass_L, d_pass_L, (size_t)npass * sizeof(uint32_t),
                       cudaMemcpyDeviceToHost) != cudaSuccess)
            goto out;
        if (cudaMalloc(&d_roots, (size_t)npass * CT * sizeof(uint32_t)) != cudaSuccess ||
            cudaMalloc(&d_nroots, (size_t)npass * sizeof(uint32_t)) != cudaSuccess)
            goto out;
        if (cudaMemset(d_nroots, 0, (size_t)npass * sizeof(uint32_t)) != cudaSuccess)
            goto out;
        /* kernel 2: parallel Chien search for the survivors */
        {
            int block = 256;
            size_t total = (size_t)npass * nbits;
            size_t grid = (total + (size_t)block - 1) / (size_t)block;
            chase1_chien_kernel<<<grid, block>>>(d_pass_lambda, d_pass_L,
                                                 g_tab.d_exp, N, P, m, nbits,
                                                 npass, d_roots, d_nroots);
            if (cudaDeviceSynchronize() != cudaSuccess)
                goto out;
        }
        if (cudaMemcpy(h_roots, d_roots, (size_t)npass * CT * sizeof(uint32_t),
                       cudaMemcpyDeviceToHost) != cudaSuccess ||
            cudaMemcpy(h_nroots, d_nroots, (size_t)npass * sizeof(uint32_t),
                       cudaMemcpyDeviceToHost) != cudaSuccess)
            goto out;
        /* sort survivors by position ascending: the kernel's
         * atomic-append order is nondeterministic, but the CPU
         * scans ascending, so candidate order must be sorted. */
        for (unsigned int i = 0; i < npass; i++) {
            for (unsigned int j = i + 1; j < npass; j++) {
                if (h_pass[j] < h_pass[i]) {
                    uint32_t t;
                    t = h_pass[i]; h_pass[i] = h_pass[j]; h_pass[j] = t;
                    t = h_pass_L[i]; h_pass_L[i] = h_pass_L[j]; h_pass_L[j] = t;
                    t = h_nroots[i]; h_nroots[i] = h_nroots[j]; h_nroots[j] = t;
                    for (int k = 0; k < CT; k++) {
                        t = h_roots[(size_t)i * CT + k];
                        h_roots[(size_t)i * CT + k] = h_roots[(size_t)j * CT + k];
                        h_roots[(size_t)j * CT + k] = t;
                    }
                }
            }
        }
    }

    /* host verification, in CPU order: suspects first in order, then
     * ascending positions skipping suspects. For each survivor with
     * a full root set, the corrected word's syndrome is
     * S ^ col(trial) ^ XOR col(root); it is a codeword iff that is
     * zero. Identical to the CPU's zero-remainder check. */
    {
        uint8_t *seen = (uint8_t *)malloc((size_t)max_cands * data_len);
        uint32_t *syn = (uint32_t *)malloc(CT2 * sizeof(uint32_t));
        if (!seen || !syn) {
            free(seen);
            free(syn);
            goto out;
        }
        /* order: suspects (that passed) first, then the rest ascending */
        unsigned char *is_susp = (unsigned char *)calloc(npass, 1);
        if (!is_susp) {
            free(seen);
            free(syn);
            goto out;
        }
        for (int s = 0; s < nsuspects && nc < max_cands; s++) {
            for (unsigned int pi = 0; pi < npass; pi++) {
                if (is_susp[pi] || h_pass[pi] != (uint32_t)suspects[s])
                    continue;
                is_susp[pi] = 1;
                /* verify survivor pi */
                if (h_nroots[pi] != h_pass_L[pi])
                    break;
                uint32_t K = (uint32_t)(nbits - 1 - h_pass[pi]);
                for (int j = 1; j <= CT2; j++) {
                    uint32_t e = (uint32_t)(((uint64_t)j * K) % N);
                    syn[j - 1] = S[j - 1] ^ g_tab.h_exp[e];
                }
                for (uint32_t ri = 0; ri < h_nroots[pi]; ri++) {
                    uint32_t Kr = (uint32_t)(nbits - 1 - h_roots[(size_t)pi * CT + ri]);
                    for (int j = 1; j <= CT2; j++) {
                        uint32_t e = (uint32_t)(((uint64_t)j * Kr) % N);
                        syn[j - 1] ^= g_tab.h_exp[e];
                    }
                }
                int zero = 1;
                for (int j = 0; j < CT2; j++)
                    if (syn[j]) {
                        zero = 0;
                        break;
                    }
                if (!zero)
                    break;
                codewords++;
                /* build the candidate data bytes and dedup */
                uint8_t *work = (uint8_t *)malloc(in_len);
                if (!work) {
                    free(seen);
                    free(syn);
                    free(is_susp);
                    goto out;
                }
                memcpy(work, in, in_len);
                flip_bit(work, h_pass[pi]);
                for (uint32_t ri = 0; ri < h_nroots[pi]; ri++)
                    flip_bit(work, h_roots[(size_t)pi * CT + ri]);
                int dup = 0;
                for (int c = 0; c < nc; c++)
                    if (memcmp(seen + (size_t)c * data_len, work, data_len) == 0) {
                        dup = 1;
                        break;
                    }
                if (!dup) {
                    memcpy(cands + (size_t)nc * data_len, work, data_len);
                    memcpy(seen + (size_t)nc * data_len, work, data_len);
                    nc++;
                }
                free(work);
                break;
            }
        }
        for (unsigned int pi = 0; pi < npass && nc < max_cands; pi++) {
            if (is_susp[pi])
                continue;
            /* verify survivor pi (same as above, ascending order) */
            if (h_nroots[pi] != h_pass_L[pi])
                continue;
            uint32_t K = (uint32_t)(nbits - 1 - h_pass[pi]);
            for (int j = 1; j <= CT2; j++) {
                uint32_t e = (uint32_t)(((uint64_t)j * K) % N);
                syn[j - 1] = S[j - 1] ^ g_tab.h_exp[e];
            }
            for (uint32_t ri = 0; ri < h_nroots[pi]; ri++) {
                uint32_t Kr = (uint32_t)(nbits - 1 - h_roots[(size_t)pi * CT + ri]);
                for (int j = 1; j <= CT2; j++) {
                    uint32_t e = (uint32_t)(((uint64_t)j * Kr) % N);
                    syn[j - 1] ^= g_tab.h_exp[e];
                }
            }
            int zero = 1;
            for (int j = 0; j < CT2; j++)
                if (syn[j]) {
                    zero = 0;
                    break;
                }
            if (!zero)
                continue;
            codewords++;
            uint8_t *work = (uint8_t *)malloc(in_len);
            if (!work) {
                free(seen);
                free(syn);
                free(is_susp);
                goto out;
            }
            memcpy(work, in, in_len);
            flip_bit(work, h_pass[pi]);
            for (uint32_t ri = 0; ri < h_nroots[pi]; ri++)
                flip_bit(work, h_roots[(size_t)pi * CT + ri]);
            int dup = 0;
            for (int c = 0; c < nc; c++)
                if (memcmp(seen + (size_t)c * data_len, work, data_len) == 0) {
                    dup = 1;
                    break;
                }
            if (!dup) {
                memcpy(cands + (size_t)nc * data_len, work, data_len);
                memcpy(seen + (size_t)nc * data_len, work, data_len);
                nc++;
            }
            free(work);
        }
        free(seen);
        free(syn);
        free(is_susp);
    }
    *codewords_out = codewords;
    rc = nc;

out:
    cudaFree(d_S);
    cudaFree(d_pass);
    cudaFree(d_pass_lambda);
    cudaFree(d_pass_L);
    cudaFree(d_npass);
    cudaFree(d_split_pass);
    cudaFree(d_roots);
    cudaFree(d_nroots);
    free(h_pass);
    free(h_pass_L);
    free(h_roots);
    free(h_nroots);
    return rc;
}
