/* bch_cuda.cu - CUDA BCH remainder for lzply.
 *
 * See bch_cuda.h for the design. Remainder recap (bch.c): the state
 * is an r-bit value, left-aligned in nb = (r+7)/8 bytes; feeding a
 * byte is  rem = shift8(rem) XOR T[rem[0] XOR b],  where T is the
 * 256*nb table built from the generator. That step is GF(2)-linear
 * in (rem, b), so feeding a chunk from zero state gives a partial
 * remainder, and concatenating chunks is partial-combining with an
 * advance-by-k-bytes map Adv_k (itself linear, so it is a table:
 * Adv_k(S) = XOR over bytes j of Adv_k[j][S[j]]).
 *
 * Host-side table building duplicates bch.c exactly (glow, T, and
 * Adv_1); the 12 squarings Adv_1 -> Adv_4096 run on the device.
 * Bit-identity vs the CPU remainder is verified by bch_cuda_test
 * (GPU encode output byte-identical to CPU encode, all 82 polys
 * via the (t, size) grid, plus decode agreement on dirty blocks).
 */
#include <stdlib.h>
#include <string.h>
#include <stdio.h>
#include <cuda_runtime.h>

extern "C" {
#include "bch.h"
}
#include "bch_cuda.h"

/* Debug prints on failure paths, enabled by BCH_CUDA_DEBUG=1. */
static int cu_debug(void)
{
    static int d = -1;
    if (d < 0)
        d = getenv("BCH_CUDA_DEBUG") ? 1 : 0;
    return d;
}
#define CU_DBG(...) do { if (cu_debug()) { fprintf(stderr, "bch_cuda %s:%d: ", __func__, __LINE__); fprintf(stderr, __VA_ARGS__); fprintf(stderr, "\n"); } } while (0)

#define BCH_CUDA_CHUNK 4096
#define BCH_CUDA_MAX_NB 88 /* r max = 32*22 = 704 bits -> nb = 88 */
#define BCH_CUDA_MAX_POLYS 8

/* ------------------------------------------------------------------ */
/* host-side LFSR helpers: bit-identical copies of bch.c               */
/* ------------------------------------------------------------------ */

static void cu_rem_set_bit(uint8_t *rem, int r, int i)
{
    int byte = (r - 1 - i) / 8;
    int bit = 7 - ((r - 1 - i) % 8);
    rem[byte] |= (uint8_t)(1u << bit);
}

static void cu_rem_shl1(uint8_t *rem, int nb)
{
    for (int i = 0; i < nb; i++)
        rem[i] = (uint8_t)((rem[i] << 1) | (i + 1 < nb ? (rem[i + 1] >> 7) : 0));
}

static void cu_rem_bitstep(uint8_t *rem, int m, const uint8_t *glow, int nb)
{
    int fb = ((rem[0] >> 7) & 1) ^ (m & 1);
    cu_rem_shl1(rem, nb);
    if (fb)
        for (int i = 0; i < nb; i++)
            rem[i] ^= glow[i];
}

/* One table-driven byte step, given an explicit table. */
static void cu_rem_feed_byte(uint8_t *rem, uint8_t b,
                             const uint8_t *table, int nb)
{
    int idx = rem[0] ^ b;
    const uint8_t *t = table + (size_t)idx * nb;
    for (int i = 0; i < nb - 1; i++)
        rem[i] = rem[i + 1] ^ t[i];
    rem[nb - 1] = t[nb - 1];
}

static int cu_rem_is_zero(const uint8_t *rem, int nb)
{
    for (int i = 0; i < nb; i++)
        if (rem[i])
            return 0;
    return 1;
}

/* ------------------------------------------------------------------ */
/* device availability                                                 */
/* ------------------------------------------------------------------ */

extern "C" int bch_cuda_available(void)
{
    static int cached = -1;
    if (cached < 0) {
        int n = 0;
        cudaError_t err = cudaGetDeviceCount(&n);
        cached = (err == cudaSuccess && n > 0) ? 1 : 0;
    }
    return cached;
}

/* ------------------------------------------------------------------ */
/* kernels                                                             */
/* ------------------------------------------------------------------ */

/* One thread per chunk: serial table LFSR over the chunk, zero state.
 * Templated on NB so the remainder stays in registers; the generic
 * version covers any other nb (local-memory remainder). */
template <int NB>
__global__ void partial_kernel_t(const uint8_t *__restrict__ in,
                                 const int *__restrict__ chunk_off,
                                 const int *__restrict__ chunk_len,
                                 const uint8_t *__restrict__ table,
                                 uint8_t *__restrict__ part, int nchunks)
{
    int c = blockIdx.x * blockDim.x + threadIdx.x;
    if (c >= nchunks)
        return;
    const uint8_t *src = in + chunk_off[c];
    int len = chunk_len[c];
    uint8_t rem[NB];
#pragma unroll
    for (int i = 0; i < NB; i++)
        rem[i] = 0;
    for (int k = 0; k < len; k++) {
        int idx = rem[0] ^ src[k];
        const uint8_t *t = table + (size_t)idx * NB;
#pragma unroll
        for (int i = 0; i < NB - 1; i++)
            rem[i] = rem[i + 1] ^ t[i];
        rem[NB - 1] = t[NB - 1];
    }
    uint8_t *dst = part + (size_t)c * NB;
#pragma unroll
    for (int i = 0; i < NB; i++)
        dst[i] = rem[i];
}

__global__ void partial_kernel_g(const uint8_t *__restrict__ in,
                                 const int *__restrict__ chunk_off,
                                 const int *__restrict__ chunk_len,
                                 const uint8_t *__restrict__ table,
                                 uint8_t *__restrict__ part, int nchunks,
                                 int nb)
{
    int c = blockIdx.x * blockDim.x + threadIdx.x;
    if (c >= nchunks)
        return;
    const uint8_t *src = in + chunk_off[c];
    int len = chunk_len[c];
    uint8_t rem[BCH_CUDA_MAX_NB];
    for (int i = 0; i < nb; i++)
        rem[i] = 0;
    for (int k = 0; k < len; k++) {
        int idx = rem[0] ^ src[k];
        const uint8_t *t = table + (size_t)idx * nb;
        for (int i = 0; i < nb - 1; i++)
            rem[i] = rem[i + 1] ^ t[i];
        rem[nb - 1] = t[nb - 1];
    }
    uint8_t *dst = part + (size_t)c * nb;
    for (int i = 0; i < nb; i++)
        dst[i] = rem[i];
}

/* One thread per block: combine that block's chunk partials.
 * acc = P_first; then acc = Adv_CHUNK(acc) XOR P_k for each later
 * (full) chunk. adv is the nb*256*nb advance table. */
template <int NB>
__global__ void combine_kernel_t(const uint8_t *__restrict__ part,
                                 const int *__restrict__ block_first,
                                 const int *__restrict__ block_nchunk,
                                 const uint8_t *__restrict__ adv,
                                 uint8_t *__restrict__ rem_out, int nblocks)
{
    int b = blockIdx.x * blockDim.x + threadIdx.x;
    if (b >= nblocks)
        return;
    uint8_t acc[NB];
    const uint8_t *p0 = part + (size_t)block_first[b] * NB;
#pragma unroll
    for (int i = 0; i < NB; i++)
        acc[i] = p0[i];
    for (int k = 1; k < block_nchunk[b]; k++) {
        uint8_t nxt[NB];
#pragma unroll
        for (int i = 0; i < NB; i++)
            nxt[i] = 0;
#pragma unroll
        for (int j = 0; j < NB; j++) {
            const uint8_t *a = adv + ((size_t)j * 256 + acc[j]) * NB;
#pragma unroll
            for (int i = 0; i < NB; i++)
                nxt[i] ^= a[i];
        }
        const uint8_t *pk = part + (size_t)(block_first[b] + k) * NB;
#pragma unroll
        for (int i = 0; i < NB; i++)
            acc[i] = nxt[i] ^ pk[i];
    }
    uint8_t *dst = rem_out + (size_t)b * NB;
#pragma unroll
    for (int i = 0; i < NB; i++)
        dst[i] = acc[i];
}

__global__ void combine_kernel_g(const uint8_t *__restrict__ part,
                                 const int *__restrict__ block_first,
                                 const int *__restrict__ block_nchunk,
                                 const uint8_t *__restrict__ adv,
                                 uint8_t *__restrict__ rem_out, int nblocks,
                                 int nb)
{
    int b = blockIdx.x * blockDim.x + threadIdx.x;
    if (b >= nblocks)
        return;
    uint8_t acc[BCH_CUDA_MAX_NB];
    const uint8_t *p0 = part + (size_t)block_first[b] * nb;
    for (int i = 0; i < nb; i++)
        acc[i] = p0[i];
    for (int k = 1; k < block_nchunk[b]; k++) {
        uint8_t nxt[BCH_CUDA_MAX_NB];
        for (int i = 0; i < nb; i++)
            nxt[i] = 0;
        for (int j = 0; j < nb; j++) {
            const uint8_t *a = adv + ((size_t)j * 256 + acc[j]) * nb;
            for (int i = 0; i < nb; i++)
                nxt[i] ^= a[i];
        }
        const uint8_t *pk = part + (size_t)(block_first[b] + k) * nb;
        for (int i = 0; i < nb; i++)
            acc[i] = nxt[i] ^ pk[i];
    }
    uint8_t *dst = rem_out + (size_t)b * nb;
    for (int i = 0; i < nb; i++)
        dst[i] = acc[i];
}

/* Advance-table squaring: one thread per (byte j, value v) entry.
 * out[j][v] = Adv(Adv[j][v]), i.e. Adv_{2k} from Adv_k. */
__global__ void adv_square_kernel(const uint8_t *__restrict__ adv_in,
                                  uint8_t *__restrict__ adv_out, int nb)
{
    int e = blockIdx.x * blockDim.x + threadIdx.x;
    if (e >= nb * 256)
        return;
    uint8_t v[BCH_CUDA_MAX_NB];
    const uint8_t *src = adv_in + (size_t)e * nb;
    for (int i = 0; i < nb; i++)
        v[i] = src[i];
    uint8_t out[BCH_CUDA_MAX_NB];
    for (int i = 0; i < nb; i++)
        out[i] = 0;
    for (int j = 0; j < nb; j++) {
        const uint8_t *row = adv_in + ((size_t)j * 256 + v[j]) * nb;
        for (int i = 0; i < nb; i++)
            out[i] ^= row[i];
    }
    uint8_t *dst = adv_out + (size_t)e * nb;
    for (int i = 0; i < nb; i++)
        dst[i] = out[i];
}

/* ------------------------------------------------------------------ */
/* per-poly cached device state                                        */
/* ------------------------------------------------------------------ */

typedef struct {
    uint16_t id;
    int nb;
    int r;
    uint8_t glow[BCH_CUDA_MAX_NB];
    uint8_t *d_table; /* 256*nb */
    uint8_t *d_adv;   /* nb*256*nb, advance by BCH_CUDA_CHUNK */
    uint8_t *d_adv2;  /* scratch for squaring */
} cu_poly_t;

static cu_poly_t g_polys[BCH_CUDA_MAX_POLYS];
static int g_npolys = 0;

static void cu_poly_cleanup_partial(cu_poly_t *cp)
{
    if (cp->d_table) { cudaFree(cp->d_table); cp->d_table = NULL; }
    if (cp->d_adv) { cudaFree(cp->d_adv); cp->d_adv = NULL; }
    if (cp->d_adv2) { cudaFree(cp->d_adv2); cp->d_adv2 = NULL; }
}

static cu_poly_t *cu_poly_get(const bch_poly_t *p)
{
    for (int i = 0; i < g_npolys; i++)
        if (g_polys[i].id == p->id && g_polys[i].d_table)
            return &g_polys[i];
    if (g_npolys >= BCH_CUDA_MAX_POLYS) {
        /* Evict everything (rebuilds are ~ms: the squaring runs on
         * the device). One lzply process normally uses 1-2 polys. */
        for (int i = 0; i < g_npolys; i++)
            cu_poly_cleanup_partial(&g_polys[i]);
        memset(g_polys, 0, sizeof(g_polys));
        g_npolys = 0;
        CU_DBG("poly cache evicted");
    }
    cu_poly_t *cp = &g_polys[g_npolys];
    memset(cp, 0, sizeof(*cp));
    cp->id = p->id;
    cp->r = p->r;
    cp->nb = (p->r + 7) / 8;
    int nb = cp->nb;
    uint8_t *table = NULL;
    uint8_t *adv1 = NULL;

    /* glow + T on the host (same construction as bch_ctx_new). */
    const uint8_t *gen = bch_poly_bytes + p->off;
    for (int i = 0; i < p->r; i++)
        if ((gen[i / 8] >> (i % 8)) & 1)
            cu_rem_set_bit(cp->glow, p->r, i);
    table = (uint8_t *)malloc((size_t)256 * nb);
    if (!table)
        goto fail;
    for (int u = 0; u < 256; u++) {
        uint8_t *t = table + (size_t)u * nb;
        memset(t, 0, nb);
        for (int b = 7; b >= 0; b--)
            cu_rem_bitstep(t, (u >> b) & 1, cp->glow, nb);
    }
    /* Adv_1 on the host: one zero byte fed from each single-byte state. */
    adv1 = (uint8_t *)malloc((size_t)nb * 256 * nb);
    if (!adv1) {
        free(table);
        goto fail;
    }
    for (int j = 0; j < nb; j++) {
        for (int v = 0; v < 256; v++) {
            uint8_t *s = adv1 + ((size_t)j * 256 + v) * nb;
            memset(s, 0, nb);
            s[j] = (uint8_t)v;
            cu_rem_feed_byte(s, 0, table, nb);
        }
    }
    {
        cudaError_t err;
        err = cudaMalloc(&cp->d_table, (size_t)256 * nb);
        if (err != cudaSuccess) { free(table); free(adv1); CU_DBG("poly 0x%04x d_table malloc: %s", p->id, cudaGetErrorString(err)); goto fail; }
        err = cudaMemcpy(cp->d_table, table, (size_t)256 * nb,
                         cudaMemcpyHostToDevice);
        if (err != cudaSuccess) { free(table); free(adv1); CU_DBG("poly 0x%04x d_table copy: %s", p->id, cudaGetErrorString(err)); goto fail; }
        err = cudaMalloc(&cp->d_adv, (size_t)nb * 256 * nb);
        if (err != cudaSuccess) { free(table); free(adv1); CU_DBG("poly 0x%04x d_adv malloc: %s", p->id, cudaGetErrorString(err)); goto fail; }
        err = cudaMalloc(&cp->d_adv2, (size_t)nb * 256 * nb);
        if (err != cudaSuccess) { free(table); free(adv1); CU_DBG("poly 0x%04x d_adv2 malloc: %s", p->id, cudaGetErrorString(err)); goto fail; }
        err = cudaMemcpy(cp->d_adv, adv1, (size_t)nb * 256 * nb,
                         cudaMemcpyHostToDevice);
        free(table);
        free(adv1);
        if (err != cudaSuccess) { CU_DBG("poly 0x%04x d_adv copy: %s", p->id, cudaGetErrorString(err)); goto fail; }

        /* Square on the device: Adv_1 -> Adv_CHUNK (CHUNK is a power of 2). */
        int steps = 0;
        while ((1 << steps) < BCH_CUDA_CHUNK)
            steps++;
        uint8_t *cur = cp->d_adv, *nxt = cp->d_adv2;
        int nentries = nb * 256;
        for (int s = 0; s < steps; s++) {
            adv_square_kernel<<<(nentries + 255) / 256, 256>>>(cur, nxt, nb);
            err = cudaGetLastError();
            if (err != cudaSuccess) { CU_DBG("poly 0x%04x square %d launch: %s", p->id, s, cudaGetErrorString(err)); goto fail; }
            err = cudaDeviceSynchronize();
            if (err != cudaSuccess) { CU_DBG("poly 0x%04x square %d sync: %s", p->id, s, cudaGetErrorString(err)); goto fail; }
            uint8_t *tmp = cur;
            cur = nxt;
            nxt = tmp;
        }
        if (cur != cp->d_adv) {
            err = cudaMemcpy(cp->d_adv, cur, (size_t)nb * 256 * nb,
                             cudaMemcpyDeviceToDevice);
            if (err != cudaSuccess) { CU_DBG("poly 0x%04x adv copyback: %s", p->id, cudaGetErrorString(err)); goto fail; }
        }
    }
    g_npolys++;
    return cp;
fail:
    /* Leave no poisoned slot behind: a retry rebuilds from scratch. */
    cu_poly_cleanup_partial(cp);
    memset(cp, 0, sizeof(*cp));
    return NULL;
}

/* ------------------------------------------------------------------ */
/* cached device scratch buffers                                       */
/* ------------------------------------------------------------------ */

static uint8_t *g_d_in = NULL;
static size_t g_d_in_cap = 0;
static uint8_t *g_d_part = NULL;
static size_t g_d_part_cap = 0;
static uint8_t *g_d_rem = NULL;
static size_t g_d_rem_cap = 0;
static int *g_d_coff = NULL, *g_d_clen = NULL;
static int *g_d_bfirst = NULL, *g_d_bnc = NULL;
static size_t g_d_coff_cap = 0;
static size_t g_d_clen_cap = 0;
static size_t g_d_bfirst_cap = 0;
static size_t g_d_bnc_cap = 0;

static int cu_ensure_u8(uint8_t **ptr, size_t *cap, size_t need)
{
    if (*cap >= need)
        return 0;
    if (*ptr)
        cudaFree(*ptr);
    size_t ncap = *cap ? *cap : (1u << 20);
    while (ncap < need)
        ncap *= 2;
    if (cudaMalloc(ptr, ncap) != cudaSuccess) {
        *ptr = NULL;
        *cap = 0;
        return -1;
    }
    *cap = ncap;
    return 0;
}

static int cu_ensure_int(int **ptr, size_t *cap, size_t need)
{
    if (*cap >= need)
        return 0;
    if (*ptr)
        cudaFree(*ptr);
    size_t ncap = *cap ? *cap : 4096;
    while (ncap < need)
        ncap *= 2;
    if (cudaMalloc((void **)ptr, ncap * sizeof(int)) != cudaSuccess) {
        *ptr = NULL;
        *cap = 0;
        return -1;
    }
    *cap = ncap;
    return 0;
}

/* ------------------------------------------------------------------ */
/* chunk plan + remainder runner                                       */
/* ------------------------------------------------------------------ */

/* Blocks are byte strings [bstart[b], bstart[b]+blen[b]).
 * Chunk 0 of each block is short (len - (n-1)*CHUNK), the rest are
 * full CHUNK bytes, so every combine step advances by exactly CHUNK. */
static int cu_plan(const size_t *bstart, const size_t *blen, int nblocks,
                   int *coff, int *clen, int *bfirst, int *bnc)
{
    int nc = 0;
    for (int b = 0; b < nblocks; b++) {
        size_t L = blen[b];
        int n = (int)((L + BCH_CUDA_CHUNK - 1) / BCH_CUDA_CHUNK);
        if (n < 1)
            n = 1;
        bfirst[b] = nc;
        bnc[b] = n;
        size_t first = L - (size_t)(n - 1) * BCH_CUDA_CHUNK;
        for (int k = 0; k < n; k++) {
            coff[nc] = (int)(bstart[b] +
                             (k == 0 ? 0 : first + (size_t)(k - 1) * BCH_CUDA_CHUNK));
            clen[nc] = (int)(k == 0 ? first : BCH_CUDA_CHUNK);
            nc++;
        }
    }
    return nc;
}

static int cu_remainders(cu_poly_t *cp, int nchunks, int nblocks)
{
    int nb = cp->nb;
    dim3 pb(256);
    dim3 pg((unsigned)((nchunks + 255) / 256));
    switch (nb) {
    case 3:  partial_kernel_t<3><<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks); break;
    case 6:  partial_kernel_t<6><<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks); break;
    case 11: partial_kernel_t<11><<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks); break;
    case 22: partial_kernel_t<22><<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks); break;
    case 44: partial_kernel_t<44><<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks); break;
    case 88: partial_kernel_t<88><<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks); break;
    default: partial_kernel_g<<<pg, pb>>>(g_d_in, g_d_coff, g_d_clen, cp->d_table, g_d_part, nchunks, nb); break;
    }
    {
        cudaError_t err = cudaGetLastError();
        if (err != cudaSuccess) {
            CU_DBG("partial kernel: %s", cudaGetErrorString(err));
            return -1;
        }
    }
    dim3 cb(256);
    dim3 cg((unsigned)((nblocks + 255) / 256));
    switch (nb) {
    case 3:  combine_kernel_t<3><<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks); break;
    case 6:  combine_kernel_t<6><<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks); break;
    case 11: combine_kernel_t<11><<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks); break;
    case 22: combine_kernel_t<22><<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks); break;
    case 44: combine_kernel_t<44><<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks); break;
    case 88: combine_kernel_t<88><<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks); break;
    default: combine_kernel_g<<<cg, cb>>>(g_d_part, g_d_bfirst, g_d_bnc, cp->d_adv, g_d_rem, nblocks, nb); break;
    }
    {
        cudaError_t err = cudaGetLastError();
        if (err != cudaSuccess) {
            CU_DBG("combine kernel: %s", cudaGetErrorString(err));
            return -1;
        }
        err = cudaDeviceSynchronize();
        if (err != cudaSuccess) {
            CU_DBG("remainders sync: %s", cudaGetErrorString(err));
            return -1;
        }
    }
    return 0;
}

/* Upload the chunk plan; returns 0 or -1. */
static int cu_upload_plan(const int *coff, const int *clen,
                          const int *bfirst, const int *bnc,
                          int nchunks, int nblocks)
{
    if (cu_ensure_int(&g_d_coff, &g_d_coff_cap, (size_t)nchunks) != 0)
        return -1;
    if (cu_ensure_int(&g_d_clen, &g_d_clen_cap, (size_t)nchunks) != 0)
        return -1;
    if (cu_ensure_int(&g_d_bfirst, &g_d_bfirst_cap, (size_t)nblocks) != 0)
        return -1;
    if (cu_ensure_int(&g_d_bnc, &g_d_bnc_cap, (size_t)nblocks) != 0)
        return -1;
    if (cudaMemcpy(g_d_coff, coff, (size_t)nchunks * sizeof(int),
                   cudaMemcpyHostToDevice) != cudaSuccess)
        return -1;
    if (cudaMemcpy(g_d_clen, clen, (size_t)nchunks * sizeof(int),
                   cudaMemcpyHostToDevice) != cudaSuccess)
        return -1;
    if (cudaMemcpy(g_d_bfirst, bfirst, (size_t)nblocks * sizeof(int),
                   cudaMemcpyHostToDevice) != cudaSuccess)
        return -1;
    if (cudaMemcpy(g_d_bnc, bnc, (size_t)nblocks * sizeof(int),
                   cudaMemcpyHostToDevice) != cudaSuccess)
        return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* public API                                                          */
/* ------------------------------------------------------------------ */

extern "C" size_t bch_cuda_encode(const uint8_t *data, size_t len,
                                  const bch_poly_t *p, uint8_t *out)
{
    if (!data || !out || !p || len == 0)
        return 0;
    if (!bch_cuda_available())
        return 0;
    cu_poly_t *cp = cu_poly_get(p);
    if (!cp)
        return 0;
    int nb = cp->nb;
    size_t maxd = bch_max_data(p);
    int nblocks = (int)((len + maxd - 1) / maxd);

    size_t *bstart = (size_t *)malloc(sizeof(size_t) * (size_t)nblocks);
    size_t *blen = (size_t *)malloc(sizeof(size_t) * (size_t)nblocks);
    int *coff = NULL, *clen = NULL, *bfirst = NULL, *bnc = NULL;
    uint8_t *rem = NULL;
    size_t ret = 0;
    if (!bstart || !blen)
        goto done;
    {
        size_t off = 0;
        for (int b = 0; b < nblocks; b++) {
            size_t chunk = len - off;
            if (chunk > maxd)
                chunk = maxd;
            bstart[b] = off;
            blen[b] = chunk;
            off += chunk;
        }
    }
    /* Worst-case chunk count: every block split at CHUNK + 1. */
    coff = (int *)malloc(sizeof(int) * (size_t)(nblocks * (maxd / BCH_CUDA_CHUNK + 2)));
    clen = (int *)malloc(sizeof(int) * (size_t)(nblocks * (maxd / BCH_CUDA_CHUNK + 2)));
    bfirst = (int *)malloc(sizeof(int) * (size_t)nblocks);
    bnc = (int *)malloc(sizeof(int) * (size_t)nblocks);
    if (!coff || !clen || !bfirst || !bnc)
        goto done;
    {
        int nchunks = cu_plan(bstart, blen, nblocks, coff, clen, bfirst, bnc);
        if (cu_ensure_u8(&g_d_in, &g_d_in_cap, len) != 0)
            goto done;
        if (cu_ensure_u8(&g_d_part, &g_d_part_cap, (size_t)nchunks * nb) != 0)
            goto done;
        if (cu_ensure_u8(&g_d_rem, &g_d_rem_cap, (size_t)nblocks * nb) != 0)
            goto done;
        if (cudaMemcpy(g_d_in, data, len, cudaMemcpyHostToDevice) != cudaSuccess)
            goto done;
        if (cu_upload_plan(coff, clen, bfirst, bnc, nchunks, nblocks) != 0)
            goto done;
        if (cu_remainders(cp, nchunks, nblocks) != 0)
            goto done;
        rem = (uint8_t *)malloc((size_t)nblocks * nb);
        if (!rem)
            goto done;
        if (cudaMemcpy(rem, g_d_rem, (size_t)nblocks * nb,
                       cudaMemcpyDeviceToHost) != cudaSuccess)
            goto done;
        size_t woff = 0;
        for (int b = 0; b < nblocks; b++) {
            memcpy(out + woff, data + bstart[b], blen[b]);
            memcpy(out + woff + blen[b], rem + (size_t)b * nb, nb);
            woff += blen[b] + nb;
        }
        ret = woff;
    }
done:
    free(bstart);
    free(blen);
    free(coff);
    free(clen);
    free(bfirst);
    free(bnc);
    free(rem);
    return ret;
}

extern "C" int bch_cuda_decode(const uint8_t *in, size_t len, size_t orig_len,
                               const bch_poly_t *p, uint8_t *out,
                               int *corrected)
{
    if (corrected)
        *corrected = 0;
    if (!in || !out || !p)
        return -2;
    if (orig_len == 0)
        return -2; /* CPU handles the empty-blob block */
    if (len != bch_encoded_len(orig_len, p))
        return -2; /* malformed length: let the CPU path report it */
    if (!bch_cuda_available())
        return -2;
    cu_poly_t *cp = cu_poly_get(p);
    if (!cp)
        return -2;
    int nb = cp->nb;
    int r = cp->r;
    size_t maxd = bch_max_data(p);
    int nblocks = (int)((orig_len + maxd - 1) / maxd);

    size_t *bstart = (size_t *)malloc(sizeof(size_t) * (size_t)nblocks);
    size_t *blen = (size_t *)malloc(sizeof(size_t) * (size_t)nblocks);
    size_t *dlen = (size_t *)malloc(sizeof(size_t) * (size_t)nblocks);
    size_t *doff = (size_t *)malloc(sizeof(size_t) * (size_t)nblocks);
    int *coff = NULL, *clen = NULL, *bfirst = NULL, *bnc = NULL;
    uint8_t *rem = NULL;
    int ret = -2;
    if (!bstart || !blen || !dlen || !doff)
        goto done;
    {
        size_t off = 0, roff = 0;
        for (int b = 0; b < nblocks; b++) {
            size_t chunk = orig_len - off;
            if (chunk > maxd)
                chunk = maxd;
            dlen[b] = chunk;
            doff[b] = off;
            bstart[b] = roff;                     /* stored offset */
            blen[b] = chunk + (size_t)(r / 8);    /* data + whole parity bytes */
            off += chunk;
            roff += chunk + nb;
        }
    }
    coff = (int *)malloc(sizeof(int) * (size_t)(nblocks * (maxd / BCH_CUDA_CHUNK + 2)));
    clen = (int *)malloc(sizeof(int) * (size_t)(nblocks * (maxd / BCH_CUDA_CHUNK + 2)));
    bfirst = (int *)malloc(sizeof(int) * (size_t)nblocks);
    bnc = (int *)malloc(sizeof(int) * (size_t)nblocks);
    if (!coff || !clen || !bfirst || !bnc)
        goto done;
    {
        int nchunks = cu_plan(bstart, blen, nblocks, coff, clen, bfirst, bnc);
        if (cu_ensure_u8(&g_d_in, &g_d_in_cap, len) != 0)
            goto done;
        if (cu_ensure_u8(&g_d_part, &g_d_part_cap, (size_t)nchunks * nb) != 0)
            goto done;
        if (cu_ensure_u8(&g_d_rem, &g_d_rem_cap, (size_t)nblocks * nb) != 0)
            goto done;
        if (cudaMemcpy(g_d_in, in, len, cudaMemcpyHostToDevice) != cudaSuccess)
            goto done;
        if (cu_upload_plan(coff, clen, bfirst, bnc, nchunks, nblocks) != 0)
            goto done;
        if (cu_remainders(cp, nchunks, nblocks) != 0)
            goto done;
        rem = (uint8_t *)malloc((size_t)nblocks * nb);
        if (!rem)
            goto done;
        if (cudaMemcpy(rem, g_d_rem, (size_t)nblocks * nb,
                       cudaMemcpyDeviceToHost) != cudaSuccess)
            goto done;
        int whole = r / 8;
        int total_corr = 0;
        for (int b = 0; b < nblocks; b++) {
            uint8_t *rb = rem + (size_t)b * nb;
            /* Feed the remaining (r%8) parity bits, MSB first, from
             * the final parity byte -- the same tail rem_of_codeword
             * feeds bit-by-bit. */
            const uint8_t *par = in + bstart[b] + dlen[b];
            for (int bit = 7; bit >= 8 - (r % 8) && (r % 8); bit--)
                cu_rem_bitstep(rb, (par[whole] >> bit) & 1, cp->glow, nb);
            if (cu_rem_is_zero(rb, nb)) {
                memcpy(out + doff[b], in + bstart[b], dlen[b]);
                continue;
            }
            /* Dirty block: CPU BM + Chien, identical to the CPU path. */
            int c1 = 0;
            if (bch_decode_block(in + bstart[b], dlen[b] + nb, dlen[b], p,
                                 out + doff[b], &c1) != 0) {
                ret = -1;
                goto done;
            }
            total_corr += c1;
        }
        if (corrected)
            *corrected = total_corr;
        ret = 0;
    }
done:
    free(bstart);
    free(blen);
    free(dlen);
    free(doff);
    free(coff);
    free(clen);
    free(bfirst);
    free(bnc);
    free(rem);
    return ret;
}
