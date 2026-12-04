/* bch.c - binary BCH error correction for lzply.
 *
 * Systematic shortened primitive BCH over GF(2), using the 82
 * narrow-sense generators in bch_polys.h (m=7..22, t=1,2,4,8,16,32).
 *
 * ENCODER (remainder / CRC style). A block is D data bytes (k=8D bits)
 * plus r parity bits. The codeword polynomial C(x) = M(x)*x^r + P(x),
 * P(x) = (M(x)*x^r) mod g(x), so C(x) is divisible by g(x). The
 * remainder is computed by a table-driven LFSR (CRC-style): the register
 * is an r-bit value stored LEFT-ALIGNED in a byte array (top bit =
 * bit 7 of rem[0]); for each data byte b,
 *   rem = byteshift(rem) XOR T[rem[0] XOR b],
 * where T[u] = (u(x)*x^r) mod g(x). Feeding the data bytes alone yields
 * P(x) -- the LFSR inherently multiplies by x^r, so NO augmentation
 * (extra zero bits) is fed. The parity bytes ARE the remainder bytes
 * (the last byte's low bits are the zero padding).
 *
 * DECODER. Feed the received codeword (data bytes + r parity bits;
 * the final partial parity byte is fed bit-by-bit so the padding
 * bits are never fed) into the same LFSR, giving R = (E*x^r) mod g,
 * E = error polynomial. R==0 means no error. Otherwise the syndromes
 * are S_j = R(alpha^j) * alpha^(-j*r) for j=1..2t (valid because
 * g(alpha^j)=0, so R(alpha^j) = E(alpha^j)*alpha^(j*r)).
 * Berlekamp-Massey on S_1..S_2t gives the error-locator
 * Lambda(x) = prod (1 + X_p*x), X_p = alpha^(n-1-p) for an error at
 * bit position p (p=0 is the first stored bit, coefficient of
 * x^(n-1)). Chien search evaluates Lambda(alpha^(p-(n-1))) for
 * p=0..n-1; a zero means an error at p, and that bit is flipped.
 * After flipping, the LFSR remainder must be 0 again, else the block
 * is declared uncorrectable. The per-entry SHA-256 in lzply is the
 * final guard against any miscorrection.
 *
 * GF(2^m) arithmetic: elements are uint32_t (< 2^m). The primitive
 * polynomial P_m is the t=1 generator for that m (bch_prim_poly).
 * Multiply-by-alpha is a shift + conditional XOR with the low m bits
 * of P_m. General multiplication is shift-and-xor (used for the
 * syndrome/BM, which need few mults). Chien search needs many mults,
 * so it uses log/exp tables built on demand and cached per m.
 */
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "bch.h"

/* CUDA fast path (bch_cuda.cu, linked only when built with nvcc).
 * Without nvcc the Makefile links bch_cuda_stub.c, which defines
 * these three functions to report "no GPU", so a CPU-only build
 * always takes the CPU path below. The declarations are also marked
 * weak, so an out-of-tree consumer that links bch.o without either
 * object still resolves them to NULL on linkers that support that
 * (GNU ld does; macOS ld64 does not -- the stub is what the build
 * relies on). bch_cuda_encode returns the stored length or 0
 * on failure; bch_cuda_decode returns 0, -1 (uncorrectable) or -2
 * (internal error). Any CUDA failure falls through to the CPU path,
 * which re-verifies, so results are identical with or without a GPU. */
extern size_t bch_cuda_encode(const uint8_t *, size_t, const bch_poly_t *,
                              uint8_t *) __attribute__((weak));
extern int bch_cuda_decode(const uint8_t *, size_t, size_t,
                           const bch_poly_t *, uint8_t *,
                           int *) __attribute__((weak));
extern int bch_cuda_available(void) __attribute__((weak));

/* Minimum blob size for the GPU path, by t. A fresh process pays
 * ~0.12 s of CUDA first-touch cost (context creation + first
 * cudaMalloc, measured on hot_house) before any kernel runs, so the
 * GPU only wins once the CPU remainder time exceeds that: t=8 runs
 * ~87 MB/s on the CPU (break-even ~12 MB), t=32 ~23 MB/s
 * (break-even ~3 MB). The thresholds are deliberately conservative
 * and, critically, are checked BEFORE any CUDA call, so small blobs
 * never pay the init cost at all. */
static size_t bch_cuda_min_len(int t)
{
    if (t >= 32)
        return 4u << 20;
    if (t >= 16)
        return 8u << 20;
    return 16u << 20;
}

/* ------------------------------------------------------------------ */
/* polynomial lookup                                                   */
/* ------------------------------------------------------------------ */

const bch_poly_t *bch_poly_by_id(uint16_t id)
{
    for (int i = 0; i < BCH_NPOLYS; i++)
        if (bch_polys[i].id == id)
            return &bch_polys[i];
    return NULL;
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

const bch_poly_t *bch_poly_for_data(size_t data_bytes, int t)
{
    int ti = t_index(t);
    if (ti < 0)
        return NULL;
    /* smallest m with a poly for (m,t) whose codeword can hold the data:
     * N >= 8*data_bytes + t*m. */
    for (int m = BCH_MIN_M; m <= BCH_MAX_M; m++) {
        uint16_t id = bch_poly_by_mt[m - BCH_MIN_M][ti];
        if (!id)
            continue;
        const bch_poly_t *p = bch_poly_by_id(id);
        uint64_t need = (uint64_t)8 * data_bytes + (uint64_t)t * m;
        if ((uint64_t)p->parent >= need)
            return p;
    }
    return NULL;
}

size_t bch_max_data(const bch_poly_t *p)
{
    /* floor((N - r)/8) data bytes fit in one codeword of this parent. */
    return (size_t)((p->parent - p->r) / 8);
}

size_t bch_block_stored_len(size_t data_len, const bch_poly_t *p)
{
    return data_len + (size_t)((p->r + 7) / 8);
}

size_t bch_encoded_len(size_t len, const bch_poly_t *p)
{
    size_t maxd = bch_max_data(p);
    if (len == 0)
        return bch_block_stored_len(0, p);
    size_t blocks = (len + maxd - 1) / maxd;
    size_t full = blocks - 1;
    size_t last = len - full * maxd;
    return full * bch_block_stored_len(maxd, p) + bch_block_stored_len(last, p);
}

int bch_t_for_level(int level)
{
    switch (level) {
    case 0: return 0;
    case 1: return 1;
    case 2: return 2;
    case 3: return 4;
    case 4: return 8;
    case 5: return 16;
    case 6: return 32;
    case 7: return 32;
    default: return -1;
    }
}

/* ------------------------------------------------------------------ */
/* remainder (table-driven LFSR)                                       */
/*                                                                     */
/* The remainder is an r-bit value stored LEFT-ALIGNED in rem[0..nb-1]:
 * bit (r-1) (coefficient of x^(r-1)) is bit 7 of rem[0]; bit i is at
 * byte (r-1-i)/8, bit 7-((r-1-i)%8). The low (nb*8-r) bits of the
 * last byte are always zero.                                          */
/* ------------------------------------------------------------------ */

typedef struct {
    const bch_poly_t *p;
    int r;              /* parity bits */
    int nb;             /* remainder bytes = (r+7)/8 */
    uint8_t glow[89];   /* low r bits of g(x), left-aligned */
    uint8_t *table;     /* 256 * nb bytes: T[u] = (u(x)*x^r) mod g(x) */
} bch_ctx_t;

static void rem_set_bit(uint8_t *rem, int r, int i)
{
    int byte = (r - 1 - i) / 8;
    int bit = 7 - ((r - 1 - i) % 8);
    rem[byte] |= (uint8_t)(1u << bit);
}

/* (rem_get_bit removed: rem_eval iterates the bytes directly.) */

/* shift the left-aligned remainder left by one bit (top bit dropped). */
static void rem_shl1(uint8_t *rem, int nb)
{
    for (int i = 0; i < nb; i++)
        rem[i] = (uint8_t)((rem[i] << 1) | (i + 1 < nb ? (rem[i + 1] >> 7) : 0));
}

/* one bit-step of the LFSR: feed input bit m. */
static void rem_bitstep(uint8_t *rem, int m, const uint8_t *glow, int nb)
{
    int fb = ((rem[0] >> 7) & 1) ^ (m & 1);
    rem_shl1(rem, nb);
    if (fb)
        for (int i = 0; i < nb; i++)
            rem[i] ^= glow[i];
}

static bch_ctx_t *bch_ctx_new(const bch_poly_t *p)
{
    bch_ctx_t *c = calloc(1, sizeof(*c));
    if (!c)
        return NULL;
    c->p = p;
    c->r = p->r;
    c->nb = (p->r + 7) / 8;
    c->table = malloc((size_t)256 * c->nb);
    if (!c->table) {
        free(c);
        return NULL;
    }
    /* glow: low r bits of g(x). Generator bytes are LSB-first:
     * gen[j] holds bits 8j..8j+7, so g_i = (gen[i/8] >> (i%8)) & 1. */
    const uint8_t *gen = bch_poly_bytes + p->off;
    for (int i = 0; i < p->r; i++) {
        if ((gen[i / 8] >> (i % 8)) & 1)
            rem_set_bit(c->glow, p->r, i);
    }
    /* T[u]: feed u's 8 bits (MSB first) into the LFSR from rem=0. */
    for (int u = 0; u < 256; u++) {
        uint8_t *t = c->table + (size_t)u * c->nb;
        memset(t, 0, c->nb);
        for (int b = 7; b >= 0; b--)
            rem_bitstep(t, (u >> b) & 1, c->glow, c->nb);
    }
    return c;
}

static void bch_ctx_free(bch_ctx_t *c)
{
    if (!c)
        return;
    free(c->table);
    free(c);
}

/* table-driven update: feed one whole byte into the remainder.
 * The shift-left-by-one-byte and the table XOR fuse into a single
 * pass: new rem[i] = old rem[i+1] ^ T[idx][i]. Reading rem[i+1]
 * before it is overwritten (we sweep i upward) keeps this exact. */
static void rem_feed_byte(uint8_t *rem, uint8_t b, const bch_ctx_t *c)
{
    int idx = rem[0] ^ b;
    const uint8_t *t = c->table + (size_t)idx * c->nb;
    for (int i = 0; i < c->nb - 1; i++)
        rem[i] = rem[i + 1] ^ t[i];
    rem[c->nb - 1] = t[c->nb - 1];
}

/* remainder of the data bytes alone (== parity P(x)). */
static void rem_of_data(const uint8_t *data, size_t len, const bch_ctx_t *c,
                        uint8_t *rem)
{
    memset(rem, 0, c->nb);
    for (size_t i = 0; i < len; i++)
        rem_feed_byte(rem, data[i], c);
}

/* remainder of a codeword: data bytes (whole) + parity bits (r bits).
 * The parity bits are the first r bits of the parity bytes (MSB first);
 * the padding bits in the final byte are never fed. */
static void rem_of_codeword(const uint8_t *data, size_t data_len,
                            const uint8_t *par, const bch_ctx_t *c,
                            uint8_t *rem)
{
    memset(rem, 0, c->nb);
    for (size_t i = 0; i < data_len; i++)
        rem_feed_byte(rem, data[i], c);
    int r = c->r;
    int whole = r / 8;
    for (int i = 0; i < whole; i++)
        rem_feed_byte(rem, par[i], c);
    for (int b = 7; b >= 8 - (r % 8) && (r % 8); b--)
        rem_bitstep(rem, (par[whole] >> b) & 1, c->glow, c->nb);
}

static int rem_is_zero(const uint8_t *rem, int nb)
{
    for (int i = 0; i < nb; i++)
        if (rem[i])
            return 0;
    return 1;
}

/* brute-force remainder: bit-by-bit long division of the data polynomial
 * (MSB first) by g(x). Used by the unit test to cross-check the table. */
int bch_remainder_bruteforce(const uint8_t *data, size_t data_len,
                             const bch_poly_t *p, uint8_t *rem_out)
{
    bch_ctx_t *c = bch_ctx_new(p);
    if (!c)
        return -1;
    uint8_t *rem = calloc(1, c->nb);
    if (!rem) {
        bch_ctx_free(c);
        return -1;
    }
    for (size_t i = 0; i < data_len; i++)
        for (int b = 7; b >= 0; b--)
            rem_bitstep(rem, (data[i] >> b) & 1, c->glow, c->nb);
    memcpy(rem_out, rem, c->nb);
    free(rem);
    bch_ctx_free(c);
    return 0;
}

/* ------------------------------------------------------------------ */
/* GF(2^m) arithmetic                                                  */
/* ------------------------------------------------------------------ */

static uint32_t gf_mul_slow(uint32_t a, uint32_t b, uint32_t P, int m)
{
    uint32_t mask = (m >= 32) ? 0xffffffffu : ((1u << m) - 1);
    uint32_t plow = P & mask;
    uint32_t r = 0;
    while (b) {
        if (b & 1)
            r ^= a;
        b >>= 1;
        uint32_t top = (a >> (m - 1)) & 1u;
        a = (a << 1) & mask;
        if (top)
            a ^= plow;
    }
    return r;
}

static uint32_t gf_mul_alpha(uint32_t a, uint32_t P, int m)
{
    uint32_t mask = (m >= 32) ? 0xffffffffu : ((1u << m) - 1);
    uint32_t top = (a >> (m - 1)) & 1u;
    a = (a << 1) & mask;
    if (top)
        a ^= (P & mask);
    return a;
}

static uint32_t gf_pow_slow(uint32_t a, uint32_t e, uint32_t P, int m)
{
    uint32_t r = 1;
    while (e) {
        if (e & 1)
            r = gf_mul_slow(r, a, P, m);
        a = gf_mul_slow(a, a, P, m);
        e >>= 1;
    }
    return r;
}

/* (gf_inv via the log/exp tables is used instead; see gf_div_tab.) */

/* log/exp tables, cached per m (single slot; lzply is single-threaded).
 * For large m the tables (2^m entries each) stop fitting in cache and
 * random table lookups cost more than the shift-and-xor multiply, so
 * gf_mul_tab dispatches to gf_mul_slow when slow is set (m >= 17,
 * tables >= 1 MiB). Both compute the same field multiplication;
 * only the speed differs. */
typedef struct {
    int m;
    uint32_t N;         /* 2^m - 1 */
    uint32_t P;         /* primitive polynomial for this m */
    int slow;           /* use gf_mul_slow instead of the tables */
    uint32_t *exp;      /* exp[i] = alpha^i, i = 0..N-1 */
    uint32_t *log;      /* log[v] = i with alpha^i = v, v = 1..N-1 */
} gf_tables_t;

static gf_tables_t gf_cache = { 0, 0, 0, 0, NULL, NULL };

static const gf_tables_t *gf_tables_for(int m)
{
    if (gf_cache.m == m && gf_cache.exp)
        return &gf_cache;
    free(gf_cache.exp);
    free(gf_cache.log);
    gf_cache.m = 0;
    gf_cache.P = 0;
    gf_cache.slow = 0;
    gf_cache.exp = NULL;
    gf_cache.log = NULL;
    uint32_t P = bch_prim_poly[m];
    uint32_t N = (1u << m) - 1;
    size_t sz = (size_t)1 << m;
    uint32_t *exp = malloc(sz * sizeof(uint32_t));
    uint32_t *log = malloc(sz * sizeof(uint32_t));
    if (!exp || !log) {
        free(exp);
        free(log);
        return NULL;
    }
    uint32_t x = 1;
    for (uint32_t i = 0; i < N; i++) {
        exp[i] = x;
        log[x] = i;
        x = gf_mul_alpha(x, P, m);
    }
    exp[N] = 1;
    log[0] = 0;
    gf_cache.m = m;
    gf_cache.N = N;
    gf_cache.P = P;
    gf_cache.slow = (m >= 17);
    gf_cache.exp = exp;
    gf_cache.log = log;
    return &gf_cache;
}

static uint32_t gf_mul_tab(uint32_t a, uint32_t b, const gf_tables_t *t)
{
    if (!a || !b)
        return 0;
    if (t->slow)
        return gf_mul_slow(a, b, t->P, t->m);
    uint32_t s = t->log[a] + t->log[b];
    if (s >= t->N)
        s -= t->N;
    return t->exp[s];
}

static uint32_t gf_div_tab(uint32_t a, uint32_t b, const gf_tables_t *t)
{
    if (!a)
        return 0;
    int d = (int)t->log[a] - (int)t->log[b];
    if (d < 0)
        d += (int)t->N;
    return t->exp[d];
}

/* evaluate the remainder polynomial R(x) (left-aligned bytes, r bits)
 * at x = a, by Horner from the top coefficient down. */
static uint32_t rem_eval(const uint8_t *rem, int r, uint32_t a,
                         uint32_t P, int m)
{
    uint32_t res = 0;
    int seen = 0;
    for (int by = 0; by < (r + 7) / 8 && seen < r; by++) {
        for (int bi = 7; bi >= 0 && seen < r; bi--, seen++) {
            int coeff = (rem[by] >> bi) & 1;
            res = gf_mul_slow(res, a, P, m) ^ (uint32_t)coeff;
        }
    }
    return res;
}

/* ------------------------------------------------------------------ */
/* decoder                                                             */
/* ------------------------------------------------------------------ */

/* Berlekamp-Massey on S_1..S_2t. Returns the degree L and fills
 * lambda[0..L] (lambda[0]=1). Uses slow GF arithmetic. */
static int berlekamp_massey(const uint32_t *S, int t, uint32_t P, int m,
                            uint32_t *lambda)
{
    uint32_t C[33], B[33], T[33];
    for (int i = 0; i <= 32; i++)
        C[i] = B[i] = 0;
    C[0] = B[0] = 1;
    int L = 0, shift = 1;
    uint32_t b = 1;
    for (int n = 0; n < 2 * t; n++) {
        /* discrepancy d = S_{n+1} + sum_{i=1..L} C_i * S_{n+1-i} */
        uint32_t d = S[n];
        for (int i = 1; i <= L; i++) {
            if (C[i] && n - i >= 0)
                d ^= gf_mul_slow(C[i], S[n - i], P, m);
        }
        if (d == 0) {
            shift++;
            continue;
        }
        memcpy(T, C, sizeof(T));
        uint32_t coef = gf_div_tab(d, b, gf_tables_for(m));
        /* C = C + coef * x^shift * B */
        for (int i = 0; i <= 32 - shift; i++) {
            if (B[i])
                C[i + shift] ^= gf_mul_slow(coef, B[i], P, m);
        }
        if (2 * L <= n) {
            L = n + 1 - L;
            memcpy(B, T, sizeof(B));
            b = d;
            shift = 1;
        } else {
            shift++;
        }
    }
    for (int i = 0; i <= L; i++)
        lambda[i] = C[i];
    return L;
}

int bch_encode_block(const uint8_t *data, size_t data_len,
                     const bch_poly_t *p, uint8_t *out)
{
    bch_ctx_t *c = bch_ctx_new(p);
    if (!c)
        return -1;
    uint8_t *rem = malloc(c->nb);
    if (!rem) {
        bch_ctx_free(c);
        return -1;
    }
    rem_of_data(data, data_len, c, rem);
    memcpy(out, data, data_len);
    memcpy(out + data_len, rem, c->nb);
    free(rem);
    bch_ctx_free(c);
    return 0;
}

int bch_decode_block(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *out, int *corrected)
{
    if (corrected)
        *corrected = 0;
    size_t stored = bch_block_stored_len(data_len, p);
    if (in_len != stored)
        return -1;
    int r = p->r, m = p->m, t = p->t;
    uint32_t P = bch_prim_poly[m];
    uint32_t N = (1u << m) - 1;
    size_t nbits = (size_t)8 * data_len + (size_t)r;
    int nb = (r + 7) / 8;

    bch_ctx_t *c = bch_ctx_new(p);
    if (!c)
        return -1;
    uint8_t *rem = malloc(nb);
    if (!rem) {
        bch_ctx_free(c);
        return -1;
    }
    /* Syndrome first, straight from the input: the common clean case
     * needs no working copy at all. Only if the remainder is non-zero
     * do we copy the block into `work` for Berlekamp-Massey / Chien. */
    rem_of_codeword(in, data_len, in + data_len, c, rem);
    if (rem_is_zero(rem, nb)) {
        /* no errors */
        memcpy(out, in, data_len);
        free(rem);
        bch_ctx_free(c);
        return 0;
    }
    uint8_t *work = malloc(in_len);
    if (!work) {
        free(rem);
        bch_ctx_free(c);
        return -1;
    }
    memcpy(work, in, in_len);

    /* syndromes S_j = R(alpha^j) * alpha^(-j*r), j = 1..2t */
    const gf_tables_t *tab = gf_tables_for(m);
    if (!tab) {
        free(rem);
        free(work);
        bch_ctx_free(c);
        return -1;
    }
    uint32_t S[64];
    for (int j = 1; j <= 2 * t; j++) {
        uint32_t aj = tab->exp[j % N];
        uint32_t v = rem_eval(rem, r, aj, P, m);
        /* multiply by alpha^(-j*r) */
        uint32_t e = (uint32_t)(((uint64_t)j * (uint64_t)r) % N);
        uint32_t inv = (e == 0) ? 1 : tab->exp[N - e];
        S[j - 1] = gf_mul_tab(v, inv, tab);
    }

    uint32_t lambda[33];
    int L = berlekamp_massey(S, t, P, m, lambda);
    if (L <= 0 || L > t) {
        free(rem);
        free(work);
        bch_ctx_free(c);
        return -1;
    }

    /* Chien search, incremental: x_p = alpha^(p-(n-1)), p = 0..n-1.
     * Maintain v[j] = lambda[j] * x_p^j; lambda(x_p) = sum v[j].
     * Stop once L roots are found. */
    uint32_t x0 = tab->exp[(N - (nbits - 1) % N) % N]; /* alpha^-(n-1) */
    uint32_t v[33];
    for (int j = 0; j <= L; j++) {
        /* v[j] = lambda[j] * x0^j */
        v[j] = lambda[j] ? gf_mul_tab(lambda[j], gf_pow_slow(x0, (uint32_t)j, P, m), tab) : 0;
    }
    /* alpha^j for the per-step update */
    uint32_t ajpow[33];
    for (int j = 0; j <= L; j++)
        ajpow[j] = tab->exp[j % N];

    int found = 0;
    for (size_t p = 0; p < nbits && found < L; p++) {
        uint32_t sum = 0;
        for (int j = 0; j <= L; j++)
            sum ^= v[j];
        if (sum == 0) {
            /* error at bit position p: flip it in work */
            size_t byte = p / 8;
            int bit = 7 - (int)(p % 8);
            work[byte] ^= (uint8_t)(1u << bit);
            found++;
        }
        /* advance to p+1: v[j] *= alpha^j */
        for (int j = 1; j <= L; j++)
            if (v[j])
                v[j] = gf_mul_tab(v[j], ajpow[j], tab);
    }
    if (found != L) {
        free(rem);
        free(work);
        bch_ctx_free(c);
        return -1;
    }
    if (corrected)
        *corrected = found;

    /* verify: the corrected codeword must have zero remainder */
    rem_of_codeword(work, data_len, work + data_len, c, rem);
    if (!rem_is_zero(rem, nb)) {
        free(rem);
        free(work);
        bch_ctx_free(c);
        return -1;
    }
    memcpy(out, work, data_len);
    free(rem);
    free(work);
    bch_ctx_free(c);
    return 0;
}

/* ------------------------------------------------------------------ */
/* whole-blob encode / decode                                          */
/* ------------------------------------------------------------------ */

size_t bch_encode(const uint8_t *data, size_t len, const bch_poly_t *p,
                  uint8_t *out)
{
    size_t maxd = bch_max_data(p);
    size_t off = 0, woff = 0;
    if (len == 0) {
        bch_encode_block(data, 0, p, out);
        return bch_block_stored_len(0, p);
    }
    if (len >= bch_cuda_min_len(p->t) && bch_cuda_available &&
        bch_cuda_available()) {
        size_t n = bch_cuda_encode(data, len, p, out);
        if (n != 0)
            return n;
        /* fall through to the CPU path on any CUDA failure */
    }
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > maxd)
            chunk = maxd;
        bch_encode_block(data + off, chunk, p, out + woff);
        woff += bch_block_stored_len(chunk, p);
        off += chunk;
    }
    return woff;
}

int bch_decode(const uint8_t *in, size_t len, size_t orig_len,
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
    if (orig_len >= bch_cuda_min_len(p->t) && bch_cuda_available &&
        bch_cuda_available()) {
        if (bch_cuda_decode(in, len, orig_len, p, out, corrected) == 0)
            return 0;
        /* fall through to the CPU path on any CUDA failure or
         * uncorrectable result (the CPU path re-verifies) */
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
    if (roff != len)
        return -1;
    if (corrected)
        *corrected = total;
    return 0;
}

/* ------------------------------------------------------------------ */
/* two-pass silent repair (pass 2)                                     */
/*                                                                     */
/* Pass 1 is bch_decode_block above: BM + Chien, then a zero-remainder */
/* check. When the error count exceeds t it can fail (return -1) or,  */
/* worse, miscorrect to a different valid codeword (zero remainder,   */
/* wrong data). The per-entry SHA-256 in lzply catches a miscorrection,*/
/* but the data is then lost. Pass 2 recovers it.                     */
/*                                                                     */
/* Method. Let E be the error positions pass 1 found (BM + Chien) and  */
/* R the received word. Flipping E in R gives R', whose errors are the */
/* symmetric difference D = E_true ^ E. If |D| <= t, BM + Chien on R'  */
/* finds D, and E_true = E ^ D reconstructs the true codeword. This    */
/* recovers the data whenever pass 1 got more than half of its found   */
/* positions right -- the common just-over-t case. As a bounded        */
/* fallback, single bits in D (and neighbours of E) are flipped and    */
/* the standard decoder is retried. Every candidate is returned to     */
/* the caller UNVERIFIED; the caller must check it (SHA-256) and use   */
/* the first that passes. No candidate is ever returned as "the"       */
/* answer by this file -- a silent failure is impossible by            */
/* construction, because a wrong candidate fails the caller's check.   */
/* Candidate count is bounded by BCH_PASS2_MAX_CANDS.                  */
/* ------------------------------------------------------------------ */

/* Run syndrome + BM + Chien on a block. Returns the number of error
 * positions found and fills positions[0..found-1] with bit indices
 * (0 = first stored bit). Returns 0 if the remainder is zero (no errors).
 * Returns -1 if BM gives no usable locator or Chien finds no roots.
 * Lenient by design: when errors exceed t, BM still returns a locator
 * and Chien may find only some of its roots; those partial positions
 * are returned anyway because pass 2 uses them as flip candidates
 * (the caller's hash check rejects any wrong one). Does not modify
 * `in`. `positions` must hold at least t entries (and up to 32). */
static int find_errors_in(const uint8_t *in, size_t in_len, size_t data_len,
                          const bch_poly_t *p, size_t *positions)
{
    int r = p->r, m = p->m, t = p->t;
    uint32_t P = bch_prim_poly[m];
    uint32_t N = (1u << m) - 1;
    size_t nbits = (size_t)8 * data_len + (size_t)r;
    int nb = (r + 7) / 8;
    size_t stored = bch_block_stored_len(data_len, p);
    if (in_len != stored)
        return -1;

    bch_ctx_t *c = bch_ctx_new(p);
    if (!c)
        return -1;
    uint8_t *rem = malloc(nb);
    if (!rem) {
        bch_ctx_free(c);
        return -1;
    }
    rem_of_codeword(in, data_len, in + data_len, c, rem);
    if (rem_is_zero(rem, nb)) {
        free(rem);
        bch_ctx_free(c);
        return 0;
    }
    const gf_tables_t *tab = gf_tables_for(m);
    if (!tab) {
        free(rem);
        bch_ctx_free(c);
        return -1;
    }
    uint32_t S[64];
    for (int j = 1; j <= 2 * t; j++) {
        uint32_t aj = tab->exp[j % N];
        uint32_t v = rem_eval(rem, r, aj, P, m);
        uint32_t e = (uint32_t)(((uint64_t)j * (uint64_t)r) % N);
        uint32_t inv = (e == 0) ? 1 : tab->exp[N - e];
        S[j - 1] = gf_mul_tab(v, inv, tab);
    }
    free(rem);
    uint32_t lambda[33];
    int L = berlekamp_massey(S, t, P, m, lambda);
    /* Lenient on purpose: when errors exceed t, BM still returns a
     * locator (degree <= t) that fits the syndromes, and its Chien
     * roots -- even if fewer than L, and even if some are spurious --
     * usually overlap the true error positions. Those positions are
     * exactly the flip candidates pass 2 needs, so return however
     * many roots were found instead of discarding them. */
    if (L <= 0 || L > 32) {
        bch_ctx_free(c);
        return -1;
    }
    uint32_t x0 = tab->exp[(N - (nbits - 1) % N) % N];
    uint32_t v[33];
    for (int j = 0; j <= L; j++)
        v[j] = lambda[j] ? gf_mul_tab(lambda[j], gf_pow_slow(x0, (uint32_t)j, P, m), tab) : 0;
    uint32_t ajpow[33];
    for (int j = 0; j <= L; j++)
        ajpow[j] = tab->exp[j % N];
    int found = 0;
    for (size_t p = 0; p < nbits && found < L; p++) {
        uint32_t sum = 0;
        for (int j = 0; j <= L; j++)
            sum ^= v[j];
        if (sum == 0)
            positions[found++] = p;
        for (int j = 1; j <= L; j++)
            if (v[j])
                v[j] = gf_mul_tab(v[j], ajpow[j], tab);
    }
    bch_ctx_free(c);
    if (found == 0)
        return -1;
    return found;
}

/* Flip bit `pos` (0 = first stored bit) in buf. */
static void flip_bit_at(uint8_t *buf, size_t pos)
{
    buf[pos / 8] ^= (uint8_t)(1u << (7 - (pos % 8)));
}

/* True if `data` (data_len bytes) is already among the first `nc`
 * candidates in `cands` (each data_len bytes). */
static int cand_seen(const uint8_t *cands, int nc, size_t data_len,
                     const uint8_t *data)
{
    for (int i = 0; i < nc; i++)
        if (memcmp(cands + (size_t)i * data_len, data, data_len) == 0)
            return 1;
    return 0;
}

int bch_decode_block_candidates(const uint8_t *in, size_t in_len,
                                size_t data_len, const bch_poly_t *p,
                                uint8_t *cands, int max_cands)
{
    if (max_cands <= 0)
        return 0;
    if (max_cands > BCH_PASS2_MAX_CANDS)
        max_cands = BCH_PASS2_MAX_CANDS;
    size_t stored = bch_block_stored_len(data_len, p);
    if (in_len != stored)
        return -1;
    int t = p->t;
    int nb = (p->r + 7) / 8;
    size_t nbits = (size_t)8 * data_len + (size_t)p->r;
    int nc = 0;

    size_t *E = malloc(sizeof(size_t) * (t > 0 ? (size_t)t : 1));
    size_t *D = malloc(sizeof(size_t) * (t > 0 ? (size_t)t : 1));
    if (!E || !D) {
        free(E);
        free(D);
        return -1;
    }

    /* Step A: residual-BM. E = pass-1 error positions; R' = R with E
     * flipped has errors D = E_true ^ E. If |D| <= t, BM+Chien on R'
     * finds D and E_true = E ^ D reconstructs the true codeword. */
    int L = find_errors_in(in, in_len, data_len, p, E);
    int Ld = -1;
    if (L > 0) {
        uint8_t *Rp = malloc(in_len);
        if (Rp) {
            memcpy(Rp, in, in_len);
            for (int i = 0; i < L; i++)
                flip_bit_at(Rp, E[i]);
            Ld = find_errors_in(Rp, in_len, data_len, p, D);
            if (Ld >= 0 && Ld <= t) {
                /* E_true = symmetric difference of E and D. */
                size_t *Et = malloc(sizeof(size_t) * (size_t)(L + Ld + 1));
                if (Et) {
                    int net = 0;
                    for (int i = 0; i < L; i++) {
                        int inD = 0;
                        for (int j = 0; j < Ld; j++)
                            if (D[j] == E[i])
                                inD = 1;
                        if (!inD)
                            Et[net++] = E[i];
                    }
                    for (int j = 0; j < Ld; j++) {
                        int inE = 0;
                        for (int i = 0; i < L; i++)
                            if (E[i] == D[j])
                                inE = 1;
                        if (!inE)
                            Et[net++] = D[j];
                    }
                    uint8_t *W = malloc(in_len);
                    if (W) {
                        memcpy(W, in, in_len);
                        for (int i = 0; i < net; i++)
                            flip_bit_at(W, Et[i]);
                        bch_ctx_t *c = bch_ctx_new(p);
                        if (c) {
                            uint8_t *rem = malloc(nb);
                            if (rem) {
                                rem_of_codeword(W, data_len, W + data_len, c, rem);
                                if (rem_is_zero(rem, nb) && nc < max_cands &&
                                    !cand_seen(cands, nc, data_len, W)) {
                                    memcpy(cands + (size_t)nc * data_len, W, data_len);
                                    nc++;
                                }
                                free(rem);
                            }
                            bch_ctx_free(c);
                        }
                        free(W);
                    }
                    free(Et);
                }
            }
            free(Rp);
        }
    }

    /* Step B: bounded flip-and-redecode. Candidate positions are the
     * residual difference set D (if found), else neighbours of E.
     * Each is flipped in the received word and the standard decoder is
     * retried. Bounded: at most max_cands - nc further candidates. */
    size_t *cpos = malloc(sizeof(size_t) * (size_t)(2 * t + 2 > 0 ? 2 * t + 2 : 2));
    int npos = 0;
    if (cpos) {
        if (Ld > 0) {
            for (int j = 0; j < Ld && npos < 2 * t + 2; j++)
                cpos[npos++] = D[j];
        } else if (L > 0) {
            for (int i = 0; i < L && npos < 2 * t + 2; i++) {
                if (E[i] > 0)
                    cpos[npos++] = E[i] - 1;
                if (E[i] + 1 < nbits && npos < 2 * t + 2)
                    cpos[npos++] = E[i] + 1;
            }
        }
        /* dedup the position list */
        for (int i = 0; i < npos; i++) {
            for (int j = i + 1; j < npos; ) {
                if (cpos[j] == cpos[i]) {
                    cpos[j] = cpos[--npos];
                } else {
                    j++;
                }
            }
        }
        for (int i = 0; i < npos && nc < max_cands; i++) {
            uint8_t *Rp = malloc(in_len);
            uint8_t *dec = malloc(data_len ? data_len : 1);
            if (!Rp || !dec) {
                free(Rp);
                free(dec);
                break;
            }
            memcpy(Rp, in, in_len);
            flip_bit_at(Rp, cpos[i]);
            if (bch_decode_block(Rp, in_len, data_len, p, dec, NULL) == 0 &&
                !cand_seen(cands, nc, data_len, dec)) {
                memcpy(cands + (size_t)nc * data_len, dec, data_len);
                nc++;
            }
            free(Rp);
            free(dec);
        }
        free(cpos);
    }
    free(E);
    free(D);
    return nc;
}

int bch_decode_candidates(const uint8_t *in, size_t len, size_t orig_len,
                          const bch_poly_t *p, uint8_t *cands,
                          int max_cands)
{
    if (max_cands <= 0)
        return 0;
    if (max_cands > BCH_PASS2_MAX_CANDS)
        max_cands = BCH_PASS2_MAX_CANDS;
    size_t maxd = bch_max_data(p);
    if (orig_len == 0) {
        if (len != bch_block_stored_len(0, p))
            return -1;
        return bch_decode_block_candidates(in, len, 0, p, cands, max_cands);
    }
    size_t nblocks = (orig_len + maxd - 1) / maxd;
    uint8_t *base = malloc(orig_len);
    uint8_t *ok = malloc(nblocks);
    size_t *boff = malloc(nblocks * sizeof(size_t));
    size_t *bdlen = malloc(nblocks * sizeof(size_t));
    size_t *bslen = malloc(nblocks * sizeof(size_t));
    if (!base || !ok || !boff || !bdlen || !bslen) {
        free(base);
        free(ok);
        free(boff);
        free(bdlen);
        free(bslen);
        return -1;
    }
    /* Pass 1 each block; record offsets and success. */
    size_t off = 0, roff = 0;
    for (size_t i = 0; i < nblocks; i++) {
        size_t chunk = orig_len - off;
        if (chunk > maxd)
            chunk = maxd;
        size_t slen = bch_block_stored_len(chunk, p);
        boff[i] = off;
        bdlen[i] = chunk;
        bslen[i] = slen;
        if (roff + slen > len) {
            ok[i] = 0;
        } else {
            int c1 = 0;
            ok[i] = (bch_decode_block(in + roff, slen, chunk, p, base + off, &c1) == 0);
        }
        roff += slen;
        off += chunk;
    }
    int nc = 0;
    /* Retry blocks: those that failed pass 1 first; if none failed, all
     * blocks in order (the hash failed, so one of them miscorrected).
     * Candidates vary one block at a time, keeping the others at their
     * pass-1 result. Total candidates bounded by max_cands. */
    for (size_t bi = 0; bi < nblocks && nc < max_cands; bi++) {
        int failed = !ok[bi];
        int any_failed = 0;
        for (size_t j = 0; j < nblocks; j++)
            if (!ok[j])
                any_failed = 1;
        if (any_failed && !failed)
            continue; /* only retry failing blocks when some failed */
        uint8_t *bcands = malloc((size_t)BCH_PASS2_MAX_CANDS * (bdlen[bi] ? bdlen[bi] : 1));
        if (!bcands)
            break;
        /* stored offset of block bi */
        size_t s_off = 0;
        for (size_t j = 0; j < bi; j++)
            s_off += bslen[j];
        int nbc = bch_decode_block_candidates(in + s_off, bslen[bi], bdlen[bi], p,
                                              bcands, BCH_PASS2_MAX_CANDS);
        for (int k = 0; k < nbc && nc < max_cands; k++) {
            uint8_t *cand = cands + (size_t)nc * orig_len;
            memcpy(cand, base, orig_len);
            memcpy(cand + boff[bi], bcands + (size_t)k * bdlen[bi], bdlen[bi]);
            /* dedup whole-blob candidates */
            int dup = 0;
            for (int q = 0; q < nc; q++)
                if (memcmp(cands + (size_t)q * orig_len, cand, orig_len) == 0)
                    dup = 1;
            if (!dup)
                nc++;
        }
        free(bcands);
    }
    free(base);
    free(ok);
    free(boff);
    free(bdlen);
    free(bslen);
    return nc;
}

/* ------------------------------------------------------------------ */
/* Deep repair: Chase / list decoding past t (see bch.h).              */
/*                                                                     */
/* A trial flip at bit position p changes the syndrome by the          */
/* column col(p): S_j ^= alpha^(j*(n-1-p)). A trial is GOOD iff the    */
/* BM locator for the flipped syndrome splits completely over          */
/* GF(2^m) with all roots at in-range positions and the corrected      */
/* word has zero remainder. The splitting test (gcd with               */
/* x^(2^m) - x) costs O(m*t^2) per trial versus O(n*t) for Chien,      */
/* so it filters trials cheaply and Chien runs only for survivors.     */
/* ------------------------------------------------------------------ */

double bch_now(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (double)ts.tv_sec + (double)ts.tv_nsec / 1e9;
}

/* Berlekamp-Massey on S_1..S_2t, using the log/exp tables. Same
 * arithmetic as berlekamp_massey (exact same result), faster.
 * Returns the degree L and fills lambda[0..L] (lambda[0]=1). */
static int berlekamp_massey_tab(const uint32_t *S, int t, int m,
                                const gf_tables_t *tab, uint32_t *lambda)
{
    (void)m;    /* the field is fully described by tab */
    uint32_t C[33], B[33], T[33];
    for (int i = 0; i <= 32; i++)
        C[i] = B[i] = 0;
    C[0] = B[0] = 1;
    int L = 0, shift = 1;
    uint32_t b = 1;
    for (int n = 0; n < 2 * t; n++) {
        /* discrepancy d = S_{n+1} + sum_{i=1..L} C_i * S_{n+1-i} */
        uint32_t d = S[n];
        for (int i = 1; i <= L; i++) {
            if (C[i] && n - i >= 0)
                d ^= gf_mul_tab(C[i], S[n - i], tab);
        }
        if (d == 0) {
            shift++;
            continue;
        }
        memcpy(T, C, sizeof(T));
        uint32_t coef = gf_div_tab(d, b, tab);
        /* C = C + coef * x^shift * B */
        for (int i = 0; i <= 32 - shift; i++) {
            if (B[i])
                C[i + shift] ^= gf_mul_tab(coef, B[i], tab);
        }
        if (2 * L <= n) {
            L = n + 1 - L;
            memcpy(B, T, sizeof(B));
            b = d;
            shift = 1;
        } else {
            shift++;
        }
    }
    for (int i = 0; i <= L; i++)
        lambda[i] = C[i];
    return L;
}

/* Degree of a polynomial (highest nonzero coefficient), -1 if zero.
 * Coefficients are co[0..maxd]. */
static int poly_deg(const uint32_t *a, int maxd)
{
    for (int i = maxd; i >= 0; i--)
        if (a[i])
            return i;
    return -1;
}

/* Reduce prod (degree <= 2L-2) modulo the monic polynomial mod[0..L]
 * (mod[L] == 1, only mod[0..L-1] are read). In place. */
static void poly_reduce(uint32_t *prod, int L, const uint32_t *mod,
                        const gf_tables_t *tab)
{
    for (int k = 2 * L - 2; k >= L; k--) {
        uint32_t c = prod[k];
        if (!c)
            continue;
        prod[k] = 0;
        for (int j = 0; j < L; j++)
            if (mod[j])
                prod[k - L + j] ^= gf_mul_tab(c, mod[j], tab);
    }
}

/* Square a (degree < L) modulo mod: in characteristic 2,
 * (sum a_i x^i)^2 = sum a_i^2 x^{2i}. out[0..L-1]. */
static void poly_square_mod(const uint32_t *a, int L, const uint32_t *mod,
                            const gf_tables_t *tab, uint32_t *out)
{
    uint32_t prod[65];
    memset(prod, 0, sizeof prod);
    for (int i = 0; i < L; i++)
        if (a[i])
            prod[2 * i] ^= gf_mul_tab(a[i], a[i], tab);
    poly_reduce(prod, L, mod, tab);
    memset(out, 0, (size_t)33 * sizeof(uint32_t));
    memcpy(out, prod, (size_t)L * sizeof(uint32_t));
}

/* Remainder of a (degree da) divided by b (degree db). out gets the
 * remainder (degree < db). */
static void poly_rem(const uint32_t *a, int da, const uint32_t *b, int db,
                     const gf_tables_t *tab, uint32_t *out)
{
    uint32_t r[33];
    memset(r, 0, sizeof r);
    memcpy(r, a, (size_t)(da + 1) * sizeof(uint32_t));
    for (int i = da; i >= db; i--) {
        uint32_t f;
        if (!r[i])
            continue;
        f = gf_div_tab(r[i], b[db], tab);
        r[i] = 0;
        for (int j = 0; j < db; j++)
            if (b[j])
                r[i - db + j] ^= gf_mul_tab(f, b[j], tab);
    }
    memset(out, 0, (size_t)33 * sizeof(uint32_t));
    memcpy(out, r, (size_t)(db > 0 ? db : 0) * sizeof(uint32_t));
}

/* gcd of a (degree da) and b (degree db). Returns the degree in
 * *dout, coefficients in out[0..dout]. */
static void poly_gcd(const uint32_t *a, int da, const uint32_t *b, int db,
                     const gf_tables_t *tab, uint32_t *out, int *dout)
{
    uint32_t x[33], y[33], r[33];
    int dx, dy;
    memset(x, 0, sizeof x);
    memset(y, 0, sizeof y);
    memcpy(x, a, (size_t)(da + 1) * sizeof(uint32_t));
    memcpy(y, b, (size_t)(db + 1) * sizeof(uint32_t));
    dx = da;
    dy = db;
    for (;;) {
        int dr;
        if (dy < 0) {           /* y is zero: gcd is x */
            memcpy(out, x, sizeof(uint32_t) * (size_t)(dx + 1));
            *dout = dx;
            return;
        }
        if (dy == 0) {          /* y is a nonzero constant: gcd is 1 */
            out[0] = 1;
            *dout = 0;
            return;
        }
        if (dx < dy) {          /* keep deg x >= deg y */
            uint32_t t[33];
            int td = dx;
            memcpy(t, x, sizeof t);
            memcpy(x, y, sizeof x);
            dx = dy;
            memcpy(y, t, sizeof y);
            dy = td;
        }
        poly_rem(x, dx, y, dy, tab, r);
        dr = poly_deg(r, dy - 1);
        if (dr < 0) {           /* y divides x: gcd is y */
            memcpy(out, y, sizeof(uint32_t) * (size_t)(dy + 1));
            *dout = dy;
            return;
        }
        memcpy(x, y, sizeof x);
        dx = dy;
        memcpy(y, r, sizeof y);
        dy = dr;
    }
}

/* Does the monic locator lambda[0..L] (lambda[L] == 1) split
 * completely into L distinct linear factors over GF(2^m)?
 * Computes g = gcd(lambda, x^(2^m) - x); splits iff deg g == L.
 * x^(2^m) mod lambda comes from m repeated squarings of x. */
static int lambda_splits(const uint32_t *lambda, int L, int m,
                         const gf_tables_t *tab)
{
    uint32_t cur[33], nxt[33], h[33], g[33];
    int dg, dh;
    if (L <= 1)
        return 1;       /* degree 0/1 always splits */
    /* cur = x mod lambda */
    memset(cur, 0, sizeof cur);
    cur[1] = 1;
    for (int i = 0; i < m; i++) {
        poly_square_mod(cur, L, lambda, tab, nxt);
        memcpy(cur, nxt, sizeof cur);
    }
    /* h = cur - x = x^(2^m) - x mod lambda */
    memcpy(h, cur, sizeof h);
    h[1] ^= 1;
    dh = poly_deg(h, L - 1);
    poly_gcd(lambda, L, h, dh, tab, g, &dg);
    return dg == L;
}

/* Chien search: evaluate lambda at x_p = alpha^(p-(n-1)) for
 * p = 0..nbits-1; record the positions where it vanishes (up to
 * maxpos). Returns the number found. lambda[0..L]. */
static int chien_positions(const uint32_t *lambda, int L, size_t nbits,
                           const gf_tables_t *tab, size_t *positions,
                           int maxpos)
{
    uint32_t N = tab->N;
    uint32_t x0 = tab->exp[(N - (nbits - 1) % N) % N]; /* alpha^-(n-1) */
    uint32_t v[33];
    uint32_t ajpow[33];
    uint32_t xp = 1;
    int found = 0;
    for (int j = 0; j <= L; j++) {
        /* v[j] = lambda[j] * x0^j */
        v[j] = lambda[j] ? gf_mul_tab(lambda[j], xp, tab) : 0;
        xp = gf_mul_tab(xp, x0, tab);
        ajpow[j] = tab->exp[j % N];
    }
    for (size_t p = 0; p < nbits && found < L; p++) {
        uint32_t sum = 0;
        for (int j = 0; j <= L; j++)
            sum ^= v[j];
        if (sum == 0) {
            if (found < maxpos)
                positions[found] = p;
            found++;
        }
        /* advance to p+1: v[j] *= alpha^j */
        for (int j = 1; j <= L; j++)
            if (v[j])
                v[j] = gf_mul_tab(v[j], ajpow[j], tab);
    }
    return found;
}

/* Syndromes S_j = R(alpha^j) * alpha^(-j*r), j = 1..2t, from the
 * received word. Returns 0 with S filled, 1 if the remainder is
 * zero (no errors), -1 on bad input. */
static int compute_syndrome(const uint8_t *in, size_t in_len, size_t data_len,
                            const bch_poly_t *p, bch_ctx_t *ctx,
                            const gf_tables_t *tab, uint32_t *S)
{
    int r = p->r, m = p->m, t = p->t;
    uint32_t P = bch_prim_poly[m];
    uint32_t N = (1u << m) - 1;
    int nb = (r + 7) / 8;
    size_t stored = bch_block_stored_len(data_len, p);
    if (in_len != stored)
        return -1;
    uint8_t *rem = malloc(nb);
    if (!rem)
        return -1;
    rem_of_codeword(in, data_len, in + data_len, ctx, rem);
    if (rem_is_zero(rem, nb)) {
        free(rem);
        return 1;
    }
    for (int j = 1; j <= 2 * t; j++) {
        uint32_t aj = tab->exp[j % N];
        uint32_t v = rem_eval(rem, r, aj, P, m);
        uint32_t e = (uint32_t)(((uint64_t)j * (uint64_t)r) % N);
        uint32_t inv = (e == 0) ? 1 : tab->exp[N - e];
        S[j - 1] = gf_mul_tab(v, inv, tab);
    }
    free(rem);
    return 0;
}

/* Public syndrome accessor, for the CUDA Chase scan (and any other
 * caller that needs S without a full decode). Same return codes as
 * compute_syndrome: 0 with S filled, 1 if the remainder is zero
 * (clean word), -1 on bad input. */
int bch_block_syndrome(const uint8_t *in, size_t in_len, size_t data_len,
                       const bch_poly_t *p, uint32_t *S)
{
    if (!in || !p || !S)
        return -1;
    bch_ctx_t *ctx = bch_ctx_new(p);
    if (!ctx)
        return -1;
    const gf_tables_t *tab = gf_tables_for(p->m);
    if (!tab) {
        bch_ctx_free(ctx);
        return -1;
    }
    int rc = compute_syndrome(in, in_len, data_len, p, ctx, tab, S);
    bch_ctx_free(ctx);
    return rc;
}

/* Column of the parity-check matrix for bit position pos:
 * col_j = alpha^(j*(nbits-1-pos)), j = 1..2t. Fills col[0..2t-1]. */
static void col_at(size_t pos, size_t nbits, int t, const gf_tables_t *tab,
                   uint32_t *col)
{
    uint32_t N = tab->N;
    uint32_t K = (uint32_t)(nbits - 1 - pos);
    for (int j = 1; j <= 2 * t; j++)
        col[j - 1] = tab->exp[(uint32_t)(((uint64_t)j * K) % N)];
}

/* One Chase trial: syndrome S (2t entries) for a word that differs
 * from the received word by the trial flip(s) `flips[0..nflips-1]`.
 * Run BM, the complete-splitting filter, Chien, and the
 * zero-remainder check. The corrected word is the received word
 * with BOTH the trial flips AND the Chien roots flipped -- the
 * trial flips are part of the correction, not just a syndrome
 * tweak. On success, copy the decoded data bytes to out and
 * return 1. Stats: trials, split_pass, codewords. */
static int chase_trial(const uint32_t *S, const uint8_t *in, size_t in_len,
                       size_t data_len, const bch_poly_t *p,
                       const size_t *flips, int nflips,
                       const gf_tables_t *tab, bch_ctx_t *ctx,
                       uint8_t *out, bch_chase_stats_t *st)
{
    int t = p->t, m = p->m;
    size_t nbits = (size_t)8 * data_len + (size_t)p->r;
    int nb = (p->r + 7) / 8;
    uint32_t lambda[33], mono[33];
    int L = berlekamp_massey_tab(S, t, m, tab, lambda);
    st->trials++;
    if (L < 0 || L > t)
        return 0;
    /* Normalize to monic for the splitting test (roots are
     * scale-invariant, so Chien may use the normalized form too). */
    {
        uint32_t inv = gf_div_tab(1, lambda[L], tab);
        for (int i = 0; i <= L; i++)
            mono[i] = gf_mul_tab(lambda[i], inv, tab);
    }
    if (!lambda_splits(mono, L, m, tab))
        return 0;
    st->split_pass++;
    {
        size_t *pos = malloc(sizeof(size_t) * (size_t)(L > 0 ? L : 1));
        uint8_t *work, *rem;
        int found, ok;
        if (!pos)
            return 0;
        found = chien_positions(mono, L, nbits, tab, pos, L);
        if (found != L) {
            free(pos);
            return 0;
        }
        work = malloc(in_len);
        if (!work) {
            free(pos);
            return 0;
        }
        memcpy(work, in, in_len);
        /* The trial flips AND the Chien roots are both part of the
         * correction: the trial flips produced the syndrome S, and
         * the Chien roots are the remaining errors in that
         * trial-flipped word. */
        for (int i = 0; i < nflips; i++)
            flip_bit_at(work, flips[i]);
        for (int i = 0; i < found; i++)
            flip_bit_at(work, pos[i]);
        free(pos);
        rem = malloc(nb);
        if (!rem) {
            free(work);
            return 0;
        }
        rem_of_codeword(work, data_len, work + data_len, ctx, rem);
        ok = rem_is_zero(rem, nb);
        free(rem);
        if (!ok) {
            free(work);
            return 0;
        }
        st->codewords++;
        memcpy(out, work, data_len);
        free(work);
        return 1;
    }
}

/* Add v to pos[0..n-1] if not already present and room remains.
 * Returns the new count. */
static int pos_add(size_t *pos, int n, int max_pos, size_t v)
{
    int i;
    if (n >= max_pos)
        return n;
    for (i = 0; i < n; i++)
        if (pos[i] == v)
            return n;
    pos[n++] = v;
    return n;
}

int bch_suspect_positions(const uint8_t *in, size_t in_len, size_t data_len,
                          const bch_poly_t *p, size_t *pos, int max_pos)
{
    size_t nbits;
    size_t *E, *D;
    int n = 0, L, Ld = -1;
    if (max_pos <= 0 || !pos || !p)
        return 0;
    nbits = (size_t)8 * data_len + (size_t)p->r;
    E = malloc(sizeof(size_t) * 33);
    D = malloc(sizeof(size_t) * 33);
    if (!E || !D) {
        free(E);
        free(D);
        return 0;
    }
    L = find_errors_in(in, in_len, data_len, p, E);
    if (L > 0) {
        uint8_t *Rp = malloc(in_len);
        if (Rp) {
            int i;
            memcpy(Rp, in, in_len);
            for (i = 0; i < L; i++)
                flip_bit_at(Rp, E[i]);
            Ld = find_errors_in(Rp, in_len, data_len, p, D);
            free(Rp);
        }
    }
    if (L > 0) {
        int i, j;
        for (i = 0; i < L; i++)
            n = pos_add(pos, n, max_pos, E[i]);
        for (j = 0; j < Ld; j++)
            n = pos_add(pos, n, max_pos, D[j]);
        for (i = 0; i < L; i++) {
            if (E[i] > 0)
                n = pos_add(pos, n, max_pos, E[i] - 1);
            if (E[i] + 1 < nbits)
                n = pos_add(pos, n, max_pos, E[i] + 1);
        }
    }
    free(E);
    free(D);
    return n;
}

/* Shared Chase setup: returns 0 with *ctx_out, *tab_out, *S_out
 * (2t syndromes) filled, or -1. The caller frees ctx and S.
 * Returns 1 when there is nothing to chase (standard decode
 * already succeeds, or the word is clean). */
static int chase_setup(const uint8_t *in, size_t in_len, size_t data_len,
                       const bch_poly_t *p, bch_ctx_t **ctx_out,
                       const gf_tables_t **tab_out, uint32_t **S_out)
{
    int t = p->t, m = p->m;
    size_t stored = bch_block_stored_len(data_len, p);
    bch_ctx_t *ctx;
    const gf_tables_t *tab;
    uint32_t *S;
    if (in_len != stored)
        return -1;
    {
        /* Nothing to chase when the standard decoder succeeds. */
        uint8_t *dec = malloc(data_len ? data_len : 1);
        if (!dec)
            return -1;
        if (bch_decode_block(in, in_len, data_len, p, dec, NULL) == 0) {
            free(dec);
            return 1;
        }
        free(dec);
    }
    ctx = bch_ctx_new(p);
    if (!ctx)
        return -1;
    tab = gf_tables_for(m);
    if (!tab) {
        bch_ctx_free(ctx);
        return -1;
    }
    S = malloc(sizeof(uint32_t) * (size_t)(2 * t > 0 ? 2 * t : 1));
    if (!S) {
        bch_ctx_free(ctx);
        return -1;
    }
    if (compute_syndrome(in, in_len, data_len, p, ctx, tab, S) != 0) {
        free(S);
        bch_ctx_free(ctx);
        return 1;       /* clean word: nothing to chase */
    }
    *ctx_out = ctx;
    *tab_out = tab;
    *S_out = S;
    return 0;
}

int bch_chase1_block(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     bch_chase_stats_t *stats, double deadline)
{
    bch_chase_stats_t dummy;
    bch_ctx_t *ctx = NULL;
    const gf_tables_t *tab = NULL;
    uint32_t *S = NULL, *Sp = NULL, *col = NULL;
    uint8_t *out = NULL;
    int t, m, nc = 0, rc;
    size_t nbits;
    if (!stats)
        stats = &dummy;
    memset(stats, 0, sizeof *stats);
    if (!in || !p || !cands)
        return -1;
    if (max_cands <= 0)
        return 0;
    if (max_cands > BCH_CHASE_MAX_CANDS)
        max_cands = BCH_CHASE_MAX_CANDS;
    t = p->t;
    m = p->m;
    nbits = (size_t)8 * data_len + (size_t)p->r;
    rc = chase_setup(in, in_len, data_len, p, &ctx, &tab, &S);
    if (rc != 0)
        return rc < 0 ? -1 : 0;
    Sp = malloc(sizeof(uint32_t) * (size_t)(2 * t > 0 ? 2 * t : 1));
    col = malloc(sizeof(uint32_t) * (size_t)(2 * t > 0 ? 2 * t : 1));
    out = malloc(data_len ? data_len : 1);
    if (!Sp || !col || !out) {
        free(Sp);
        free(col);
        free(out);
        free(S);
        bch_ctx_free(ctx);
        return -1;
    }
    /* Phase A: suspect positions first (direct columns). */
    {
        int si;
        for (si = 0; si < nsuspects && nc < max_cands; si++) {
            size_t s = suspects ? suspects[si] : 0;
            int j;
            if (!suspects || s >= nbits)
                continue;
            col_at(s, nbits, t, tab, col);
            for (j = 0; j < 2 * t; j++)
                Sp[j] = S[j] ^ col[j];
            if (chase_trial(Sp, in, in_len, data_len, p, &s, 1, tab, ctx,
                            out, stats) &&
                !cand_seen(cands, nc, data_len, out)) {
                memcpy(cands + (size_t)nc * data_len, out, data_len);
                nc++;
            }
            if (deadline >= 0 && bch_now() > deadline) {
                stats->partial = 1;
                goto done;
            }
        }
    }
    /* Phase B: exhaustive ascending scan with incremental columns.
     * cur[j] = alpha^(j*K) for the current position (K = n-1-p);
     * each step multiplies by alpha^(-j). */
    {
        uint32_t *cur = malloc(sizeof(uint32_t) *
                               (size_t)(2 * t > 0 ? 2 * t : 1));
        uint32_t *step = malloc(sizeof(uint32_t) *
                                (size_t)(2 * t > 0 ? 2 * t : 1));
        uint32_t N;
        size_t pp;
        int j;
        if (!cur || !step) {
            free(cur);
            free(step);
            free(Sp);
            free(col);
            free(out);
            free(S);
            bch_ctx_free(ctx);
            return -1;
        }
        N = tab->N;
        for (j = 1; j <= 2 * t; j++) {
            cur[j - 1] = tab->exp[(uint32_t)(((uint64_t)j * (nbits - 1)) % N)];
            step[j - 1] = tab->exp[(N - (uint32_t)j) % N]; /* alpha^-j */
        }
        for (pp = 0; pp < nbits && nc < max_cands; pp++) {
            int is_suspect = 0;
            int si;
            for (si = 0; si < nsuspects; si++)
                if (suspects && suspects[si] == pp) {
                    is_suspect = 1;
                    break;
                }
            if (!is_suspect) {
                for (j = 0; j < 2 * t; j++)
                    Sp[j] = S[j] ^ cur[j];
                if (chase_trial(Sp, in, in_len, data_len, p, &pp, 1, tab, ctx,
                                out, stats) &&
                    !cand_seen(cands, nc, data_len, out)) {
                    memcpy(cands + (size_t)nc * data_len, out, data_len);
                    nc++;
                }
            }
            for (j = 0; j < 2 * t; j++)
                cur[j] = gf_mul_tab(cur[j], step[j], tab);
            if (deadline >= 0 && (pp & 255) == 0 && bch_now() > deadline) {
                stats->partial = 1;
                break;
            }
        }
        free(cur);
        free(step);
    }
done:
    stats->candidates = nc;
    free(Sp);
    free(col);
    free(out);
    free(S);
    bch_ctx_free(ctx);
    (void)m;
    return nc;
}

int bch_chase2_block(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     bch_chase_stats_t *stats, double deadline)
{
    bch_chase_stats_t dummy;
    bch_ctx_t *ctx = NULL;
    const gf_tables_t *tab = NULL;
    uint32_t *S = NULL, *Sp = NULL, *col = NULL, *col2 = NULL;
    uint8_t *out = NULL;
    int t, m, nc = 0, rc;
    size_t nbits;
    if (!stats)
        stats = &dummy;
    memset(stats, 0, sizeof *stats);
    if (!in || !p || !cands)
        return -1;
    if (max_cands <= 0)
        return 0;
    if (max_cands > BCH_CHASE_MAX_CANDS)
        max_cands = BCH_CHASE_MAX_CANDS;
    /* No early return when suspects are empty: phase B builds its
     * first-element list from the suspects plus a positional prefix,
     * so it runs even with an empty suspect set. */
    t = p->t;
    m = p->m;
    nbits = (size_t)8 * data_len + (size_t)p->r;
    rc = chase_setup(in, in_len, data_len, p, &ctx, &tab, &S);
    if (rc != 0)
        return rc < 0 ? -1 : 0;
    Sp = malloc(sizeof(uint32_t) * (size_t)(2 * t > 0 ? 2 * t : 1));
    col = malloc(sizeof(uint32_t) * (size_t)(2 * t > 0 ? 2 * t : 1));
    col2 = malloc(sizeof(uint32_t) * (size_t)(2 * t > 0 ? 2 * t : 1));
    out = malloc(data_len ? data_len : 1);
    if (!Sp || !col || !col2 || !out) {
        free(Sp);
        free(col);
        free(col2);
        free(out);
        free(S);
        bch_ctx_free(ctx);
        return -1;
    }
    /* Phase A: pairs within the suspect set. */
    {
        int i, j, k;
        for (i = 0; i < nsuspects && nc < max_cands; i++) {
            size_t si = suspects[i];
            if (si >= nbits)
                continue;
            col_at(si, nbits, t, tab, col);
            for (j = i + 1; j < nsuspects && nc < max_cands; j++) {
                size_t sj = suspects[j];
                if (sj >= nbits)
                    continue;
                col_at(sj, nbits, t, tab, col2);
                for (k = 0; k < 2 * t; k++)
                    Sp[k] = S[k] ^ col[k] ^ col2[k];
                {
                    size_t fl[2];
                    fl[0] = si;
                    fl[1] = sj;
                    if (chase_trial(Sp, in, in_len, data_len, p, fl, 2, tab, ctx,
                                    out, stats) &&
                        !cand_seen(cands, nc, data_len, out)) {
                        memcpy(cands + (size_t)nc * data_len, out, data_len);
                        nc++;
                    }
                }
                if (deadline >= 0 && bch_now() > deadline) {
                    stats->partial = 1;
                    goto done;
                }
            }
        }
    }
    /* Phase B: (first-element, any-position) pairs. The first
     * element ranges over a bounded list: the suspect set first,
     * then ascending bit positions, capped at
     * BCH_CHASE2_FIRST_MAX entries in total. For a fixed first
     * element s, base = S ^ col(s); q scans ascending with
     * incremental col(q). A pair {a,b} with both ends in the
     * first list is tried once, at the smaller outer element
     * (skip q in the list with q < s); pairs with one end
     * outside the list are tried when the outer element is the
     * in-list end. Trial count is bounded by
     * BCH_CHASE2_FIRST_MAX * nbits, and the deadline caps the
     * wall time. Why the positional prefix: the failed decode's
     * Chien roots provably do not overlap the true errors (the
     * two same-syndrome patterns differ by a codeword of weight
     * >= 2t+1, forcing zero overlap when the failed decode
     * returns a full root set), so for random error patterns a
     * suspect is no more likely than any other position to be a
     * true error. The recovery probability therefore scales
     * with the size of the first-element list: roughly
     * 1 - (1 - (t+2)/nbits)^F for F first elements, and the
     * list is what buys the rate. */
    {
        uint32_t *base = malloc(sizeof(uint32_t) *
                                (size_t)(2 * t > 0 ? 2 * t : 1));
        uint32_t *cur = malloc(sizeof(uint32_t) *
                               (size_t)(2 * t > 0 ? 2 * t : 1));
        uint32_t *step = malloc(sizeof(uint32_t) *
                                (size_t)(2 * t > 0 ? 2 * t : 1));
        uint32_t N;
        size_t first[BCH_CHASE2_FIRST_MAX];
        int nfirst = 0, si, j;
        size_t P = 0;   /* prefix length: positions < P are in the
                         * first list unless they are suspects,
                         * and every suspect is in the list */
        if (!base || !cur || !step) {
            free(base);
            free(cur);
            free(step);
            goto done;
        }
        for (si = 0; si < nsuspects && nfirst < BCH_CHASE2_FIRST_MAX; si++)
            if (suspects[si] < nbits)
                first[nfirst++] = suspects[si];
        {
            size_t pp;
            for (pp = 0; pp < nbits && nfirst < BCH_CHASE2_FIRST_MAX; pp++) {
                int dup = 0, sj;
                for (sj = 0; sj < nfirst; sj++)
                    if (first[sj] == pp) {
                        dup = 1;
                        break;
                    }
                if (!dup)
                    first[nfirst++] = pp;
                P = pp + 1;
            }
        }
        N = tab->N;
        for (j = 1; j <= 2 * t; j++)
            step[j - 1] = tab->exp[(N - (uint32_t)j) % N]; /* alpha^-j */
        for (si = 0; si < nfirst && nc < max_cands; si++) {
            size_t s = first[si];
            size_t q;
            col_at(s, nbits, t, tab, col);
            for (j = 0; j < 2 * t; j++)
                base[j] = S[j] ^ col[j];
            for (j = 1; j <= 2 * t; j++)
                cur[j - 1] = tab->exp[(uint32_t)(((uint64_t)j * (nbits - 1)) % N)];
            for (q = 0; q < nbits && nc < max_cands; q++) {
                int in_first = (q < P);
                int sj;
                if (!in_first)
                    for (sj = 0; sj < nsuspects; sj++)
                        if (suspects[sj] == q) {
                            in_first = 1;
                            break;
                        }
                if (q != s && !(in_first && q < s)) {
                    size_t fl[2];
                    for (j = 0; j < 2 * t; j++)
                        Sp[j] = base[j] ^ cur[j];
                    fl[0] = s;
                    fl[1] = q;
                    if (chase_trial(Sp, in, in_len, data_len, p, fl, 2, tab, ctx,
                                    out, stats) &&
                        !cand_seen(cands, nc, data_len, out)) {
                        memcpy(cands + (size_t)nc * data_len, out, data_len);
                        nc++;
                    }
                }
                for (j = 0; j < 2 * t; j++)
                    cur[j] = gf_mul_tab(cur[j], step[j], tab);
                if (deadline >= 0 && (q & 255) == 0 && bch_now() > deadline) {
                    stats->partial = 1;
                    break;
                }
            }
            if (stats->partial)
                break;
        }
        free(base);
        free(cur);
        free(step);
    }
done:
    stats->candidates = nc;
    free(Sp);
    free(col);
    free(col2);
    free(out);
    free(S);
    bch_ctx_free(ctx);
    (void)m;
    return nc;
}
