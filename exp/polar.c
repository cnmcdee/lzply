/* polar.c - polar code codec for the experiments harness.
 *
 * N=4096, successive-cancellation (SC) decoding with the min-sum
 * f-function. Construction is Arikan's Bhattacharyya recursion for
 * the binary erasure channel with erasure probability equal to the
 * BSC's Bhattacharyya parameter Z = 2*sqrt(p(1-p)) at a design
 * crossover p (see polar_new: the codec name selects it, e.g.
 * polar-r90-d3 designs for p=1e-3; plain polar-r90 designs for
 * p=1e-2). The design point matters: designing for a much worse
 * channel than the operating point ranks the marginal channels
 * wrong and SC pays for it.
 *
 *   polar-r90: K=3680 info bits (460 B), rate 0.89844, overhead 11.30%.
 *   polar-r95: K=3888 info bits (486 B), rate 0.94922, overhead 5.35%.
 *
 * A blob is split into blocks of K data bytes; the last block is
 * zero-padded. Stored length per block is exactly N/8 = 512 bytes.
 *
 * Note: SC decoding always returns a codeword, so decode() cannot
 * detect failure by itself -- it returns 0 whenever decoding
 * completes, and the caller (bench / lzply's SHA-256) is the oracle
 * that decides whether the recovered data is correct. That matches
 * lzply's architecture: the entry SHA is the miscorrection guard.
 * Channel LLR uses a fixed nominal crossover p0 = 1e-3, same honest
 * setting as the LDPC codec.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "ecc_iface.h"

#define POLAR_N 4096
#define POLAR_LOGN 12
#define POLAR_P0 1e-3

typedef struct {
    int k;              /* info bits */
    int kbytes;         /* info bytes per block */
    double p_design;    /* design crossover for the BEC construction */
    uint8_t frozen[POLAR_N]; /* 1 = frozen (0 bit) */
    float *llr;         /* N, decode workspace */
    float *ws;          /* N, SC scratch (bump-allocated down the tree) */
    uint8_t *bits;      /* N, decoded info vector (leaf decisions) */
    uint8_t *psum;      /* N, partial sums (re-encoded codeword) */
} polar_t;

static void polar_build_frozen(polar_t *P)
{
    /* BEC Bhattacharyya recursion: Z starts at eps, then per level
       the upper (bad) channel gets 2Z-Z^2 and the lower (good) one
       gets Z^2. z[] holds the values in bit-reversed order matching
       the standard construction; sorting by Z ascending gives the
       reliability order. */
    double eps = 2.0 * sqrt(P->p_design * (1.0 - P->p_design));
    double z[POLAR_N];
    for (int i = 0; i < POLAR_N; i++)
        z[i] = eps;
    for (int level = 0; level < POLAR_LOGN; level++) {
        int step = 1 << (level + 1);
        int half = 1 << level;
        for (int base = 0; base < POLAR_N; base += step) {
            for (int i = 0; i < half; i++) {
                double a = z[base + i];
                double b = z[base + half + i];
                /* upper (first half) is the worse channel */
                z[base + i] = 2 * a - a * a;
                z[base + half + i] = b * b;
            }
        }
    }
    /* The recursion above indexes channels in natural order only if
       the pairing is right; verify by construction: sort indices by
       Z and take the K smallest as information positions. */
    int idx[POLAR_N];
    for (int i = 0; i < POLAR_N; i++)
        idx[i] = i;
    /* simple insertion-free sort: qsort with a comparator on z */
    /* (z is captured via a file-scope pointer for the comparator) */
    extern double *polar_sort_z;
    polar_sort_z = z;
    /* qsort needs a comparator; defined below */
    extern int polar_cmp_idx(const void *, const void *);
    qsort(idx, POLAR_N, sizeof(int), polar_cmp_idx);
    memset(P->frozen, 1, POLAR_N);
    for (int i = 0; i < P->k; i++)
        P->frozen[idx[i]] = 0;
}

double *polar_sort_z = NULL;
int polar_cmp_idx(const void *a, const void *b)
{
    int ia = *(const int *)a, ib = *(const int *)b;
    if (polar_sort_z[ia] < polar_sort_z[ib])
        return -1;
    if (polar_sort_z[ia] > polar_sort_z[ib])
        return 1;
    return ia - ib;
}

/* polar transform: in-place butterfly, u ^= u shifted */
static void polar_transform(uint8_t *u, int n)
{
    for (int len = 1; len < n; len <<= 1) {
        for (int base = 0; base < n; base += 2 * len) {
            for (int i = 0; i < len; i++) {
                int a = base + i, b = base + len + i;
                u[a] ^= u[b];
            }
        }
    }
}

static inline int get_bit(const uint8_t *buf, int i)
{
    return (buf[i / 8] >> (7 - (i % 8))) & 1;
}
static inline void set_bit(uint8_t *buf, int i, int v)
{
    if (v)
        buf[i / 8] |= (uint8_t)(1u << (7 - (i % 8)));
    else
        buf[i / 8] &= (uint8_t) ~(1u << (7 - (i % 8)));
}

static size_t polar_encode(ecc_codec_t *c, const uint8_t *data, size_t len,
                           uint8_t **out)
{
    polar_t *P = (polar_t *)c->priv;
    size_t nblocks = (len + (size_t)P->kbytes - 1) / (size_t)P->kbytes;
    size_t slen = nblocks * (POLAR_N / 8);
    uint8_t *buf = (uint8_t *)calloc(slen ? slen : 1, 1);
    if (!buf)
        return 0;
    uint8_t *u = (uint8_t *)malloc(POLAR_N);
    if (!u) {
        free(buf);
        return 0;
    }
    for (size_t b = 0; b < nblocks; b++) {
        size_t dlen = len - b * (size_t)P->kbytes < (size_t)P->kbytes
                          ? len - b * (size_t)P->kbytes
                          : (size_t)P->kbytes;
        memset(u, 0, POLAR_N);
        int dp = 0;
        for (int i = 0; i < POLAR_N; i++) {
            if (P->frozen[i])
                continue;
            if (dp < (int)dlen * 8)
                u[i] = (uint8_t)get_bit(data + b * (size_t)P->kbytes, dp);
            dp++;
        }
        polar_transform(u, POLAR_N);
        uint8_t *cw = buf + b * (POLAR_N / 8);
        for (int i = 0; i < POLAR_N; i++)
            set_bit(cw, i, u[i]);
    }
    free(u);
    c->overhead = len ? (double)slen / (double)len - 1.0 : 0.0;
    *out = buf;
    return slen;
}

static inline float polar_f(float a, float b)
{
    float m = fabsf(a) < fabsf(b) ? fabsf(a) : fabsf(b);
    int s = ((a < 0) ^ (b < 0)) ? -1 : 1;
    return s * m;
}
static inline float polar_g(float a, float b, int u)
{
    return b + (u ? -a : a);
}

static void sc_rec(polar_t *P, const float *llr, int off, int len,
                   float *ws)
{
    if (len == 1) {
        /* Leaf: the decision is the decoded info bit. The partial
           sum at a leaf is the bit itself. The two arrays must stay
           separate: the combine step below rewrites psum (it becomes
           the re-encoded codeword) and must not touch bits. */
        int b = 0;
        if (!P->frozen[off])
            b = llr[0] < 0 ? 1 : 0;
        P->bits[off] = (uint8_t)b;
        P->psum[off] = (uint8_t)b;
        return;
    }
    int half = len / 2;
    /* Scratch for this level lives in ws[0..half); children bump
       past it. Total scratch along any path is N floats. */
    float *tmp = ws;
    for (int i = 0; i < half; i++)
        tmp[i] = polar_f(llr[i], llr[half + i]);
    sc_rec(P, tmp, off, half, ws + half);
    for (int i = 0; i < half; i++)
        tmp[i] = polar_g(llr[i], llr[half + i], P->psum[off + i]);
    sc_rec(P, tmp, off + half, half, ws + half);
    for (int i = 0; i < half; i++)
        P->psum[off + i] ^= P->psum[off + half + i];
}

static int polar_decode_block(polar_t *P, const uint8_t *cw_in,
                              uint8_t *data_out, long *corrected_out)
{
    float L0 = (float)log((1.0 - POLAR_P0) / POLAR_P0);
    for (int i = 0; i < POLAR_N; i++)
        P->llr[i] = get_bit(cw_in, i) ? -L0 : L0;
    sc_rec(P, P->llr, 0, POLAR_N, P->ws);
    /* psum now holds the decoded codeword; count corrected bits
       against the received codeword. */
    long corr = 0;
    for (int i = 0; i < POLAR_N; i++)
        if (P->psum[i] != get_bit(cw_in, i))
            corr++;
    if (corrected_out)
        *corrected_out = corr;
    /* data bits out: info positions in increasing index order */
    int dp = 0;
    memset(data_out, 0, (size_t)P->kbytes);
    for (int i = 0; i < POLAR_N; i++) {
        if (P->frozen[i])
            continue;
        set_bit(data_out, dp++, P->bits[i]);
    }
    return 0;
}

static int polar_decode(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                        size_t orig_len, uint8_t *out, long *corrected)
{
    polar_t *P = (polar_t *)c->priv;
    size_t nblocks = (orig_len + (size_t)P->kbytes - 1) / (size_t)P->kbytes;
    if (slen != nblocks * (POLAR_N / 8))
        return -1;
    long corr = 0;
    for (size_t b = 0; b < nblocks; b++) {
        uint8_t *db = (uint8_t *)malloc((size_t)P->kbytes);
        if (!db)
            return -1;
        long bc = 0;
        polar_decode_block(P, stored + b * (POLAR_N / 8), db, &bc);
        corr += bc;
        size_t dlen = orig_len - b * (size_t)P->kbytes < (size_t)P->kbytes
                          ? orig_len - b * (size_t)P->kbytes
                          : (size_t)P->kbytes;
        memcpy(out + b * (size_t)P->kbytes, db, dlen);
        free(db);
    }
    if (corrected)
        *corrected = corr;
    return 0;
}

static void polar_destroy(ecc_codec_t *c)
{
    polar_t *P = (polar_t *)c->priv;
    free(P->llr);
    free(P->ws);
    free(P->bits);
    free(P->psum);
    free(P);
    free((void *)c->name);
    free(c);
}

ecc_codec_t *polar_new(int rate_pct, int design_exp)
{
    int k;
    const char *tag;
    if (rate_pct == 90) {
        k = 3680;
        tag = "polar-r90";
    } else if (rate_pct == 95) {
        k = 3888;
        tag = "polar-r95";
    } else {
        return NULL;
    }
    polar_t *P = (polar_t *)calloc(1, sizeof(*P));
    if (!P)
        return NULL;
    P->k = k;
    P->kbytes = k / 8;
    P->p_design = pow(10.0, -(double)design_exp);
    P->llr = (float *)malloc((size_t)POLAR_N * sizeof(float));
    P->ws = (float *)malloc((size_t)POLAR_N * sizeof(float));
    P->bits = (uint8_t *)malloc((size_t)POLAR_N);
    P->psum = (uint8_t *)malloc((size_t)POLAR_N);
    if (!P->llr || !P->ws || !P->bits || !P->psum) {
        free(P->llr);
        free(P->ws);
        free(P->bits);
        free(P->psum);
        free(P);
        return NULL;
    }
    polar_build_frozen(P);
    ecc_codec_t *c = (ecc_codec_t *)calloc(1, sizeof(*c));
    if (!c) {
        free(P->llr);
        free(P->ws);
        free(P->bits);
        free(P->psum);
        free(P);
        return NULL;
    }
    char *name = (char *)malloc(24);
    if (!name) {
        free(P->llr);
        free(P->ws);
        free(P->bits);
        free(P->psum);
        free(P);
        free(c);
        return NULL;
    }
    if (design_exp == 2)
        snprintf(name, 24, "%s", tag);
    else
        snprintf(name, 24, "%s-d%d", tag, design_exp);
    c->name = name;
    c->desc = "polar code, successive-cancellation decoding";
    c->block_data = (size_t)P->kbytes;
    c->encode = polar_encode;
    c->decode = polar_decode;
    c->recover_verified = NULL;
    c->destroy = polar_destroy;
    c->priv = P;
    return c;
}
