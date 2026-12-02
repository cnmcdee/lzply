/* rs.c - Reed-Solomon codec: RS(255, 255-p) over GF(2^8), poly 0x11D.
 *
 * Byte order convention (shared by encoder and decoder): a codeword
 * is a sequence c[0..n-1] with c[0] the coefficient of x^(n-1),
 * i.e. the first byte is the highest-degree coefficient. Encoding
 * is systematic (data first, parity after) and the codeword is
 * divisible by g(x) = prod_{i=0}^{p-1} (x - alpha^i), so all p
 * syndromes S_i = r(alpha^i) are zero for a clean codeword.
 *
 * Decoding is the textbook pipeline: syndromes -> Berlekamp-Massey
 * (error-locator polynomial) -> Chien search (error positions) ->
 * Forney (error magnitudes) -> re-check the syndromes. Anything
 * that does not come back clean is a loud failure, never a silent
 * wrong answer at this layer (and the SHA-256 check above it is the
 * final oracle anyway).
 */
#include "rs.h"

#include <string.h>

/* ------------------------------------------------------------------ */
/* GF(2^8) tables, primitive polynomial 0x11D, primitive element 2.    */
/* ------------------------------------------------------------------ */

static uint8_t rs_exp[512];
static uint8_t rs_log[256];
static int rs_tables_ready = 0;

static void rs_init_tables(void)
{
    int i;
    int x = 1;
    if (rs_tables_ready)
        return;
    for (i = 0; i < 255; i++) {
        rs_exp[i] = (uint8_t)x;
        rs_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100)
            x ^= 0x11D;
    }
    for (i = 255; i < 512; i++)
        rs_exp[i] = rs_exp[i - 255];
    rs_tables_ready = 1;
}

static uint8_t gf_mul(uint8_t a, uint8_t b)
{
    if (a == 0 || b == 0)
        return 0;
    return rs_exp[rs_log[a] + rs_log[b]];
}

static uint8_t gf_div(uint8_t a, uint8_t b)
{
    if (a == 0)
        return 0;
    /* b != 0 always at call sites; guard anyway. */
    if (b == 0)
        return 0;
    return rs_exp[rs_log[a] - rs_log[b] + 255];
}


/* Evaluate a polynomial given in decreasing-degree order (coef[0] is
 * the highest-degree coefficient) at x, by Horner. */
static uint8_t poly_eval_dec(const uint8_t *coef, size_t n, uint8_t x)
{
    uint8_t r = 0;
    size_t i;
    for (i = 0; i < n; i++)
        r = (uint8_t)(gf_mul(r, x) ^ coef[i]);
    return r;
}

/* Evaluate a polynomial given in increasing-degree order (coef[0] is
 * the constant term) at x. */
static uint8_t poly_eval_inc(const uint8_t *coef, size_t n, uint8_t x)
{
    uint8_t r = 0;
    size_t i = n;
    while (i-- > 0)
        r = (uint8_t)(gf_mul(r, x) ^ coef[i]);
    return r;
}

/* ------------------------------------------------------------------ */
/* Parameters                                                          */
/* ------------------------------------------------------------------ */

int rs_parity_for_level(int level)
{
    switch (level) {
    case 0: return 0;
    case 1: return 8;
    case 2: return 16;
    case 3: return 24;
    case 4: return 32;
    default: return -1;
    }
}

int rs_data_per_block(int parity)
{
    if (parity < 0 || parity > RS_MAX_PARITY || (parity & 1))
        return -1;
    return RS_N - parity;
}

size_t rs_encoded_len(size_t len, int parity)
{
    int k;
    size_t nblocks, last;
    if (parity == 0)
        return len;
    k = rs_data_per_block(parity);
    if (k <= 0 || len == 0)
        return 0;
    nblocks = (len + (size_t)k - 1) / (size_t)k;
    last = len - (nblocks - 1) * (size_t)k;     /* 1..k */
    return (nblocks - 1) * (size_t)RS_N + last + (size_t)parity;
}

/* ------------------------------------------------------------------ */
/* Generator polynomial g(x) = prod_{i=0}^{p-1} (x + alpha^i),         */
/* returned in increasing-degree order: gen[0] is the constant term,   */
/* gen[p] == 1.                                                        */
/* ------------------------------------------------------------------ */

static void rs_generator(int parity, uint8_t *gen)
{
    int i, j, deg = 0;
    memset(gen, 0, (size_t)(parity + 1));
    gen[0] = 1;
    for (i = 0; i < parity; i++) {
        uint8_t root = rs_exp[i];       /* alpha^i, fcr = 0 */
        /* Multiply the current g (degree deg) by (x + root). */
        uint8_t ng[RS_MAX_PARITY + 1];
        memset(ng, 0, sizeof ng);
        for (j = 0; j <= deg; j++) {
            ng[j] ^= gf_mul(gen[j], root);      /* root * g[j] * x^j */
            ng[j + 1] ^= gen[j];                /* g[j] * x^(j+1) */
        }
        deg++;
        memcpy(gen, ng, (size_t)(deg + 1));
    }
}

/* ------------------------------------------------------------------ */
/* Encode                                                              */
/* ------------------------------------------------------------------ */

int rs_encode_block(const uint8_t *data, size_t data_len,
                    int parity, uint8_t *out)
{
    uint8_t gen[RS_MAX_PARITY + 1];
    uint8_t w[RS_N];
    int k, i, j;
    if (parity < 0 || parity > RS_MAX_PARITY || (parity & 1))
        return -1;
    if (parity == 0) {
        memcpy(out, data, data_len);
        return 0;
    }
    k = RS_N - parity;
    if (data_len > (size_t)k)
        return -1;
    rs_init_tables();
    rs_generator(parity, gen);
    /* w = data (zero-padded to k) followed by parity zeros: the
     * coefficients of m(x) = data(x) * x^parity in decreasing order.
     * Long-divide by g(x); the remainder is the parity. */
    memset(w, 0, sizeof w);
    memcpy(w, data, data_len);
    for (i = 0; i < k; i++) {
        uint8_t coef = w[i];
        if (coef == 0)
            continue;
        for (j = 1; j <= parity; j++)
            w[i + j] ^= gf_mul(gen[parity - j], coef);
    }
    memcpy(out, data, data_len);
    memcpy(out + data_len, w + k, (size_t)parity);
    return 0;
}

size_t rs_encode(const uint8_t *data, size_t len, int parity,
                 uint8_t *out)
{
    int k;
    size_t off = 0, ooff = 0;
    if (parity == 0) {
        memcpy(out, data, len);
        return len;
    }
    k = rs_data_per_block(parity);
    while (off < len) {
        size_t chunk = len - off;
        if (chunk > (size_t)k)
            chunk = (size_t)k;
        rs_encode_block(data + off, chunk, parity, out + ooff);
        off += chunk;
        ooff += chunk + (size_t)parity;
    }
    return ooff;
}

/* ------------------------------------------------------------------ */
/* Decode                                                              */
/*                                                                     */
/* Syndromes S_i = r(alpha^i), i = 0..p-1, fcr = 0. An error at byte  */
/* j (0 = first byte) with value e contributes e * (alpha^(n-1-j))^i  */
/* to S_i, so with X_j = alpha^(n-1-j) the syndromes are the power    */
/* sums S_i = sum_j e_j * X_j^i. Berlekamp-Massey on S_0..S_{p-1}    */
/* gives the error-locator Lambda(x) = prod_j (1 - X_j x); Chien     */
/* search finds the roots (x = X_j^-1), and Forney gives the         */
/* magnitudes e_j = X_j * Omega(X_j^-1) / Lambda-deriv(X_j^-1),      */
/* where Omega(x) = (S(x) * Lambda(x)) mod x^p. All arithmetic is    */
/* in GF(2^8), so subtraction is addition.                           */
/* ------------------------------------------------------------------ */

/* Syndromes of a full n-byte received word (decreasing-degree
 * order). Returns 1 if all zero (no errors), else 0. */
static int rs_syndromes(const uint8_t *r, int n, int parity,
                        uint8_t *syn)
{
    int i, allzero = 1;
    for (i = 0; i < parity; i++) {
        syn[i] = poly_eval_dec(r, (size_t)n, rs_exp[i]);
        if (syn[i] != 0)
            allzero = 0;
    }
    return allzero;
}

/* Berlekamp-Massey: minimal connection polynomial Lambda for the
 * syndrome sequence syn[0..parity-1]. Lambda is returned in
 * increasing-degree order (lam[0] == 1); *deg_out is its degree
 * (= number of errors, when decoding succeeds). */
static void rs_berlekamp_massey(const uint8_t *syn, int parity,
                                uint8_t *lam, int *deg_out)
{
    uint8_t c[RS_MAX_PARITY + 1];
    uint8_t b[RS_MAX_PARITY + 1];
    uint8_t t[RS_MAX_PARITY + 1];
    int l = 0, m = 1, n, i;
    uint8_t bb = 1;
    memset(c, 0, sizeof c);
    memset(b, 0, sizeof b);
    c[0] = 1;
    b[0] = 1;
    for (n = 0; n < parity; n++) {
        uint8_t d = syn[n];
        for (i = 1; i <= l; i++)
            d ^= gf_mul(c[i], syn[n - i]);
        if (d == 0) {
            m++;
            continue;
        }
        memcpy(t, c, sizeof t);
        {
            uint8_t coef = gf_div(d, bb);
            for (i = 0; i + m <= parity; i++) {
                if (b[i] == 0)
                    continue;
                c[i + m] ^= gf_mul(coef, b[i]);
            }
        }
        if (2 * l <= n) {
            l = n + 1 - l;
            memcpy(b, t, sizeof b);
            bb = d;
            m = 1;
        } else {
            m++;
        }
    }
    memcpy(lam, c, (size_t)(parity + 1));
    *deg_out = l;
}

/* Formal derivative of lam (increasing order) in characteristic 2:
 * only odd-degree terms survive: deriv(x) = sum over odd i of
 * lam[i] x^(i-1). Returned in increasing order. */
static void rs_lambda_deriv(const uint8_t *lam, int deg, uint8_t *der)
{
    int i;
    memset(der, 0, (size_t)(deg + 1));
    for (i = 1; i <= deg; i += 2)
        der[i - 1] = lam[i];
}

/* Omega(x) = (S(x) * Lambda(x)) mod x^parity, increasing order.
 * S(x) = sum syn[i] x^i. */
static void rs_omega(const uint8_t *syn, const uint8_t *lam, int parity,
                     uint8_t *om)
{
    int i, j;
    memset(om, 0, (size_t)parity);
    for (i = 0; i < parity; i++) {
        if (syn[i] == 0)
            continue;
        for (j = 0; j <= parity - 1 - i; j++) {
            if (lam[j] == 0)
                continue;
            om[i + j] ^= gf_mul(syn[i], lam[j]);
        }
    }
}

/* Decode one full n-byte received word in place (corrects it).
 * Returns the number of symbols corrected, or -1 if uncorrectable.
 * n is 255 for a full block; shortened blocks are reconstructed to
 * the full 255 bytes by the caller (zero pad) before calling this.
 * pad_from and pad_to delimit the zero-pad byte range [pad_from,
 * pad_to) in the word, or -1 and -1 for a full block: after
 * correction the pad must still be zero, else this is a
 * miscorrection. */
static int rs_decode_full(uint8_t *word, int n, int parity,
                          int pad_from, int pad_to)
{
    uint8_t syn[RS_MAX_PARITY];
    uint8_t lam[RS_MAX_PARITY + 1];
    uint8_t om[RS_MAX_PARITY];
    uint8_t der[RS_MAX_PARITY + 1];
    int deg, i, j, nerr = 0, corrected = 0;
    if (parity == 0)
        return 0;
    rs_init_tables();
    if (rs_syndromes(word, n, parity, syn))
        return 0;
    rs_berlekamp_massey(syn, parity, lam, &deg);
    if (deg == 0 || deg > parity / 2)
        return -1;
    rs_omega(syn, lam, parity, om);
    rs_lambda_deriv(lam, deg, der);
    /* Chien search: byte j has X_j = alpha^(n-1-j); Lambda has a
     * root at x = X_j^-1 = alpha^(j-n+1). */
    for (j = 0; j < n; j++) {
        int idx = (j - n + 1) % 255;
        uint8_t xinv;
        uint8_t num, den, mag;
        if (idx < 0)
            idx += 255;
        xinv = rs_exp[idx];
        if (poly_eval_inc(lam, (size_t)deg + 1, xinv) != 0)
            continue;
        nerr++;
        /* Forney: e_j = X_j * Omega(X_j^-1) / Lambda-deriv(X_j^-1). */
        num = poly_eval_inc(om, (size_t)parity, xinv);
        den = poly_eval_inc(der, (size_t)deg, xinv);
        if (den == 0)
            return -1;
        mag = gf_mul(rs_exp[(n - 1 - j) % 255], gf_div(num, den));
        if (mag == 0)
            return -1;
        word[j] ^= mag;
        corrected++;
    }
    if (nerr != deg)
        return -1;
    if (pad_from >= 0) {
        for (i = pad_from; i < pad_to; i++)
            if (word[i] != 0)
                return -1;
    }
    if (!rs_syndromes(word, n, parity, syn))
        return -1;
    return corrected;
}

int rs_decode_block(const uint8_t *in, size_t in_len, size_t data_len,
                    int parity, uint8_t *out, int *corrected)
{
    uint8_t word[RS_N];
    int k, corr;
    if (parity < 0 || parity > RS_MAX_PARITY || (parity & 1))
        return -1;
    if (in_len != data_len + (size_t)parity)
        return -1;
    if (parity == 0) {
        memcpy(out, in, data_len);
        if (corrected)
            *corrected = 0;
        return 0;
    }
    k = RS_N - parity;
    if (data_len > (size_t)k)
        return -1;
    rs_init_tables();
    memset(word, 0, sizeof word);
    memcpy(word, in, data_len);
    memcpy(word + k, in + data_len, (size_t)parity);
    corr = rs_decode_full(word, RS_N, parity,
                          (int)data_len, k);
    if (corr < 0)
        return -1;
    memcpy(out, word, data_len);
    if (corrected)
        *corrected = corr;
    return 0;
}

int rs_decode(const uint8_t *in, size_t in_len, size_t data_len,
              int parity, uint8_t *out, int *corrected)
{
    int k, total_corr = 0;
    size_t off = 0, ooff = 0, ioff = 0;
    if (parity < 0 || parity > RS_MAX_PARITY || (parity & 1))
        return -1;
    if (in_len != rs_encoded_len(data_len, parity))
        return -1;
    if (parity == 0) {
        memcpy(out, in, data_len);
        if (corrected)
            *corrected = 0;
        return 0;
    }
    k = RS_N - parity;
    while (off < data_len) {
        size_t chunk = data_len - off;
        int corr = 0;
        if (chunk > (size_t)k)
            chunk = (size_t)k;
        if (rs_decode_block(in + ioff, chunk + (size_t)parity, chunk,
                            parity, out + ooff, &corr) != 0)
            return -1;
        total_corr += corr;
        off += chunk;
        ooff += chunk;
        ioff += chunk + (size_t)parity;
    }
    if (corrected)
        *corrected = total_corr;
    return 0;
}
