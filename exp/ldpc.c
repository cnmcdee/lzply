/* ldpc.c - regular LDPC codec for the experiments harness.
 *
 * Two operating points, both n=8192 bits, column weight 3:
 *   ldpc-r90: m=768 checks, row weight 32, k=7424 bits (928 B),
 *             rate 0.90625, overhead 10.34%.
 *   ldpc-r95: m=384 checks, row weight 64, k=7808 bits (976 B),
 *             rate 0.953125, overhead 4.92%.
 *
 * Construction: random regular parity-check matrix (configuration
 * model with 4-cycle rejection), fixed seed, so the code is identical
 * on every run and every server. Systematic encoding by Gauss-Jordan
 * reduction of H to [I | P] (one-time, at codec creation); decoding
 * is normalized min-sum belief propagation (factor 0.8), max 50
 * iterations, early stop when the syndrome is zero. Channel LLR uses
 * a fixed nominal crossover p0 = 1e-3 (the decoder does not know the
 * true BER; this is the honest setting for a storage channel).
 *
 * A blob is split into blocks of k data bytes; the last block is
 * zero-padded to k bytes (padding is discarded on decode). Stored
 * length per block is exactly n/8 = 1024 bytes.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>

#include "ecc_iface.h"

#define LDPC_N 8192
#define LDPC_WC 3
#define LDPC_MAX_ITER 50
#define LDPC_MS_NORM 0.8f
#define LDPC_P0 1e-3

typedef struct {
    int m;              /* checks */
    int wr;             /* row weight */
    int k;              /* data bits */
    int kbytes;         /* data bytes per block */
    int nedges;
    int *chk_var;       /* m * wr: vars of each check */
    int *var_chk;       /* n * wc: checks of each var */
    int *chk_edge;      /* m * wr: edge id (var*wc+w) of each check entry */
    int *pivot_col;     /* m: pivot column of each RREF row */
    uint64_t *enc_rows; /* m * kwords: RREF rows over data positions */
    int kwords;
    int *col_of_dp;     /* k: column holding data position i */
    float *msg_vc;      /* var->check, nedges */
    float *msg_cv;      /* check->var, nedges */
    float *llr_ch;      /* n */
    uint8_t *hard;      /* n */
} ldpc_t;

static void free_ldpc(ldpc_t *L)
{
    if (!L)
        return;
    free(L->chk_var);
    free(L->var_chk);
    free(L->chk_edge);
    free(L->pivot_col);
    free(L->enc_rows);
    free(L->col_of_dp);
    free(L->msg_vc);
    free(L->msg_cv);
    free(L->llr_ch);
    free(L->hard);
    free(L);
}

static uint64_t lrs = 0x243f6a8885a308d3ULL;
static inline uint64_t lxr(void)
{
    lrs ^= lrs << 13;
    lrs ^= lrs >> 7;
    lrs ^= lrs << 17;
    return lrs;
}

/* ---- construction: progressive edge growth (PEG) ----
 * Edge by edge, each new edge of variable node v connects to the
 * check node farthest from v in the graph built so far (unreached
 * checks count as infinitely far), tie-broken by lowest check degree.
 * PEG never deadlocks (there is always a farthest check) and
 * maximizes girth by construction -- unlike greedy 4-cycle
 * rejection, which stalls in the endgame when the remaining stub
 * rows all close short cycles. Fallback: if every farthest check is
 * already full (cannot happen with balanced degrees, but be safe),
 * take the lowest-degree check overall. */
static int build_H(ldpc_t *L, uint64_t seed)
{
    int m = L->m, n = LDPC_N, wc = LDPC_WC, wr = L->wr;
    int *chk_deg = (int *)calloc((size_t)m, sizeof(int));
    int *var_deg = (int *)calloc((size_t)n, sizeof(int));
    int *dist = (int *)malloc((size_t)(n + m) * sizeof(int));
    int *queue = (int *)malloc((size_t)(n + m) * sizeof(int));
    if (!chk_deg || !var_deg || !dist || !queue) {
        free(chk_deg);
        free(var_deg);
        free(dist);
        free(queue);
        return -1;
    }
    lrs = seed;
    (void)lxr; /* seed only matters for tie-breaking below */
    for (int v = 0; v < n; v++) {
        for (int e = 0; e < wc; e++) {
            /* BFS from v over the graph built so far. Node ids:
               0..n-1 variables, n..n+m-1 checks. */
            for (int i = 0; i < n + m; i++)
                dist[i] = -1;
            int qh = 0, qt = 0;
            dist[v] = 0;
            queue[qt++] = v;
            int found_checks = 0;
            while (qh < qt && found_checks < m) {
                int u = queue[qh++];
                int d = dist[u];
                if (u < n) {
                    for (int w = 0; w < var_deg[u]; w++) {
                        int nid = n + L->var_chk[u * wc + w];
                        if (dist[nid] < 0) {
                            dist[nid] = d + 1;
                            queue[qt++] = nid;
                            found_checks++;
                        }
                    }
                } else {
                    int ch = u - n;
                    for (int k = 0; k < chk_deg[ch]; k++) {
                        int vv = L->chk_var[ch * wr + k];
                        if (dist[vv] < 0) {
                            dist[vv] = d + 1;
                            queue[qt++] = vv;
                        }
                    }
                }
            }
            /* farthest distance among reached checks (-1 = unreached) */
            int bestd = -2, have_unreached = 0;
            for (int ch = 0; ch < m; ch++) {
                int d = dist[n + ch];
                if (d < 0) {
                    have_unreached = 1;
                } else if (d > bestd) {
                    bestd = d;
                }
            }
            int best = -1, bestdeg = wr + 1;
            for (int ch = 0; ch < m; ch++) {
                int d = dist[n + ch];
                int far = have_unreached ? (d < 0) : (d == bestd);
                if (!far)
                    continue;
                if (chk_deg[ch] < wr && chk_deg[ch] < bestdeg) {
                    bestdeg = chk_deg[ch];
                    best = ch;
                }
            }
            if (best < 0) {
                /* fallback: lowest-degree check anywhere */
                for (int ch = 0; ch < m; ch++)
                    if (chk_deg[ch] < wr && chk_deg[ch] < bestdeg) {
                        bestdeg = chk_deg[ch];
                        best = ch;
                    }
            }
            if (best < 0) {
                free(chk_deg);
                free(var_deg);
                free(dist);
                free(queue);
                return -1;
            }
            L->var_chk[v * wc + var_deg[v]++] = best;
            L->chk_var[best * wr + chk_deg[best]++] = v;
        }
    }
    free(chk_deg);
    free(var_deg);
    free(dist);
    free(queue);
    return 0;
}

/* ---- Gauss-Jordan: H -> RREF, record pivot columns + enc rows ---- */
static int gauss_jordan(ldpc_t *L)
{
    int m = L->m, n = LDPC_N;
    int words = (n + 63) / 64;
    uint64_t *H = (uint64_t *)calloc((size_t)m * words, sizeof(uint64_t));
    if (!H)
        return -1;
    for (int r = 0; r < m; r++)
        for (int k = 0; k < L->wr; k++) {
            int c = L->chk_var[r * L->wr + k];
            H[(size_t)r * words + c / 64] |= 1ULL << (c % 64);
        }
    int prow = 0;
    for (int col = 0; col < n && prow < m; col++) {
        int sel = -1;
        for (int r = prow; r < m; r++)
            if ((H[(size_t)r * words + col / 64] >> (col % 64)) & 1ULL) {
                sel = r;
                break;
            }
        if (sel < 0)
            continue;
        if (sel != prow) {
            for (int w = 0; w < words; w++) {
                uint64_t t = H[(size_t)sel * words + w];
                H[(size_t)sel * words + w] = H[(size_t)prow * words + w];
                H[(size_t)prow * words + w] = t;
            }
        }
        for (int r = 0; r < m; r++) {
            if (r != prow &&
                ((H[(size_t)r * words + col / 64] >> (col % 64)) & 1ULL)) {
                for (int w = 0; w < words; w++)
                    H[(size_t)r * words + w] ^=
                        H[(size_t)prow * words + w];
            }
        }
        L->pivot_col[prow++] = col;
    }
    if (prow != m) {
        free(H);
        return -1; /* H not full rank */
    }
    int *is_pivot = (int *)calloc((size_t)n, sizeof(int));
    if (!is_pivot) {
        free(H);
        return -1;
    }
    for (int i = 0; i < m; i++)
        is_pivot[L->pivot_col[i]] = 1;
    L->col_of_dp = (int *)malloc((size_t)L->k * sizeof(int));
    if (!L->col_of_dp) {
        free(H);
        free(is_pivot);
        return -1;
    }
    int dp = 0;
    for (int c = 0; c < n; c++)
        if (!is_pivot[c])
            L->col_of_dp[dp++] = c;
    if (dp != L->k) {
        free(H);
        free(is_pivot);
        return -1;
    }
    L->kwords = (L->k + 63) / 64;
    L->enc_rows = (uint64_t *)calloc((size_t)m * L->kwords,
                                     sizeof(uint64_t));
    if (!L->enc_rows) {
        free(H);
        free(is_pivot);
        return -1;
    }
    int *data_pos = (int *)malloc((size_t)n * sizeof(int));
    if (!data_pos) {
        free(H);
        free(is_pivot);
        return -1;
    }
    dp = 0;
    for (int c = 0; c < n; c++)
        data_pos[c] = is_pivot[c] ? -1 : dp++;
    for (int i = 0; i < m; i++) {
        for (int c = 0; c < n; c++) {
            if (is_pivot[c])
                continue;
            if ((H[(size_t)i * words + c / 64] >> (c % 64)) & 1ULL) {
                int p = data_pos[c];
                L->enc_rows[(size_t)i * L->kwords + p / 64] |=
                    1ULL << (p % 64);
            }
        }
    }
    free(data_pos);
    free(H);
    free(is_pivot);
    return 0;
}

/* bit helpers: MSB-first within each byte */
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

static size_t ldpc_encode(ecc_codec_t *c, const uint8_t *data, size_t len,
                          uint8_t **out)
{
    ldpc_t *L = (ldpc_t *)c->priv;
    size_t nblocks = (len + (size_t)L->kbytes - 1) / (size_t)L->kbytes;
    size_t slen = nblocks * (LDPC_N / 8);
    uint8_t *buf = (uint8_t *)calloc(slen ? slen : 1, 1);
    if (!buf)
        return 0;
    uint8_t *dbytes = (uint8_t *)calloc((size_t)L->kbytes, 1);
    uint64_t *dw = (uint64_t *)malloc((size_t)L->kwords * sizeof(uint64_t));
    if (!dbytes || !dw) {
        free(buf);
        free(dbytes);
        free(dw);
        return 0;
    }
    for (size_t b = 0; b < nblocks; b++) {
        size_t dlen = len - b * (size_t)L->kbytes < (size_t)L->kbytes
                          ? len - b * (size_t)L->kbytes
                          : (size_t)L->kbytes;
        memset(dbytes, 0, (size_t)L->kbytes);
        memcpy(dbytes, data + b * (size_t)L->kbytes, dlen);
        /* data as words, bit i of the block -> word i/64, bit i%64 */
        memset(dw, 0, (size_t)L->kwords * sizeof(uint64_t));
        for (int i = 0; i < L->k; i++)
            if (get_bit(dbytes, i))
                dw[i / 64] |= 1ULL << (i % 64);
        uint8_t *cw = buf + b * (LDPC_N / 8);
        for (int i = 0; i < L->k; i++)
            set_bit(cw, L->col_of_dp[i], get_bit(dbytes, i));
        for (int i = 0; i < L->m; i++) {
            const uint64_t *row = L->enc_rows + (size_t)i * L->kwords;
            int acc = 0;
            for (int w = 0; w < L->kwords; w++)
                acc ^= __builtin_parityll(row[w] & dw[w]);
            set_bit(cw, L->pivot_col[i], acc);
        }
    }
    free(dbytes);
    free(dw);
    c->overhead = len ? (double)slen / (double)len - 1.0 : 0.0;
    *out = buf;
    return slen;
}

static int ldpc_decode_block(ldpc_t *L, const uint8_t *cw_in,
                             uint8_t *data_out, long *corrected_out)
{
    int n = LDPC_N, m = L->m, wc = LDPC_WC, wr = L->wr;
    float L0 = (float)log((1.0 - LDPC_P0) / LDPC_P0);
    for (int i = 0; i < n; i++) {
        L->llr_ch[i] = get_bit(cw_in, i) ? -L0 : L0;
        for (int w = 0; w < wc; w++)
            L->msg_vc[i * wc + w] = L->llr_ch[i];
    }
    int converged = 0;
    for (int it = 0; it < LDPC_MAX_ITER && !converged; it++) {
        /* check update: two-minimum min-sum, via chk_edge ids */
        for (int j = 0; j < m; j++) {
            float min1 = 1e30f, min2 = 1e30f;
            int argmin1 = -1, sign = 1;
            for (int k = 0; k < wr; k++) {
                int e = L->chk_edge[j * wr + k];
                float x = L->msg_vc[e];
                float a = fabsf(x);
                if (a < min1) {
                    min2 = min1;
                    min1 = a;
                    argmin1 = k;
                } else if (a < min2) {
                    min2 = a;
                }
                if (x < 0)
                    sign = -sign;
            }
            for (int k = 0; k < wr; k++) {
                int e = L->chk_edge[j * wr + k];
                float x = L->msg_vc[e];
                int s = sign;
                if (x < 0)
                    s = -s;
                float mag = (k == argmin1 ? min2 : min1) * LDPC_MS_NORM;
                L->msg_cv[e] = s > 0 ? mag : -mag;
            }
        }
        /* hard decision + syndrome check */
        converged = 1;
        for (int i = 0; i < n; i++) {
            float tot = L->llr_ch[i];
            for (int w = 0; w < wc; w++)
                tot += L->msg_cv[i * wc + w];
            L->hard[i] = tot < 0 ? 1 : 0;
        }
        for (int j = 0; j < m; j++) {
            int p = 0;
            for (int k = 0; k < wr; k++)
                p ^= L->hard[L->chk_var[j * wr + k]];
            if (p) {
                converged = 0;
                break;
            }
        }
        if (converged)
            break;
        /* var->check messages for the next iteration */
        for (int i = 0; i < n; i++)
            for (int w = 0; w < wc; w++) {
                float tot = L->llr_ch[i];
                for (int w2 = 0; w2 < wc; w2++)
                    if (w2 != w)
                        tot += L->msg_cv[i * wc + w2];
                L->msg_vc[i * wc + w] = tot;
            }
    }
    if (!converged)
        return -1;
    long corr = 0;
    for (int i = 0; i < n; i++)
        if (L->hard[i] != get_bit(cw_in, i))
            corr++;
    if (corrected_out)
        *corrected_out = corr;
    int *is_pivot = (int *)calloc((size_t)n, sizeof(int));
    if (!is_pivot)
        return -1;
    for (int i = 0; i < m; i++)
        is_pivot[L->pivot_col[i]] = 1;
    int dp = 0;
    memset(data_out, 0, (size_t)L->kbytes);
    for (int col = 0; col < n; col++)
        if (!is_pivot[col])
            set_bit(data_out, dp++, L->hard[col]);
    free(is_pivot);
    return 0;
}

static int ldpc_decode(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                       size_t orig_len, uint8_t *out, long *corrected)
{
    ldpc_t *L = (ldpc_t *)c->priv;
    size_t nblocks = (orig_len + (size_t)L->kbytes - 1) / (size_t)L->kbytes;
    if (slen != nblocks * (LDPC_N / 8))
        return -1;
    long corr = 0;
    for (size_t b = 0; b < nblocks; b++) {
        uint8_t *db = (uint8_t *)malloc((size_t)L->kbytes);
        if (!db)
            return -1;
        long bc = 0;
        int rc = ldpc_decode_block(L, stored + b * (LDPC_N / 8), db, &bc);
        if (rc != 0) {
            free(db);
            if (corrected)
                *corrected = -1;
            return -1;
        }
        corr += bc;
        size_t dlen = orig_len - b * (size_t)L->kbytes < (size_t)L->kbytes
                          ? orig_len - b * (size_t)L->kbytes
                          : (size_t)L->kbytes;
        memcpy(out + b * (size_t)L->kbytes, db, dlen);
        free(db);
    }
    if (corrected)
        *corrected = corr;
    return 0;
}

static void ldpc_destroy(ecc_codec_t *c)
{
    ldpc_t *L = (ldpc_t *)c->priv;
    free_ldpc(L);
    free((void *)c->name);
    free(c);
}

ecc_codec_t *ldpc_new(int rate_pct)
{
    int m, wr;
    const char *tag;
    if (rate_pct == 90) {
        m = 768;
        wr = 32;
        tag = "ldpc-r90";
    } else if (rate_pct == 95) {
        m = 384;
        wr = 64;
        tag = "ldpc-r95";
    } else {
        return NULL;
    }
    ldpc_t *L = (ldpc_t *)calloc(1, sizeof(*L));
    if (!L)
        return NULL;
    L->m = m;
    L->wr = wr;
    L->k = LDPC_N - m;
    L->kbytes = L->k / 8;
    L->nedges = LDPC_N * LDPC_WC;
    L->chk_var = (int *)malloc((size_t)m * wr * sizeof(int));
    L->var_chk = (int *)malloc((size_t)LDPC_N * LDPC_WC * sizeof(int));
    L->chk_edge = (int *)malloc((size_t)m * wr * sizeof(int));
    L->pivot_col = (int *)malloc((size_t)m * sizeof(int));
    L->msg_vc = (float *)malloc((size_t)L->nedges * sizeof(float));
    L->msg_cv = (float *)malloc((size_t)L->nedges * sizeof(float));
    L->llr_ch = (float *)malloc((size_t)LDPC_N * sizeof(float));
    L->hard = (uint8_t *)malloc((size_t)LDPC_N);
    if (!L->chk_var || !L->var_chk || !L->chk_edge || !L->pivot_col ||
        !L->msg_vc || !L->msg_cv || !L->llr_ch || !L->hard) {
        free_ldpc(L);
        return NULL;
    }
    int ok = -1;
    int attempt_used = -1;
    for (int attempt = 0; attempt < 10 && ok != 0; attempt++) {
        ok = build_H(L, 0x9e3779b97f4a7c15ULL +
                            (uint64_t)attempt * 0x100000001b3ULL);
        attempt_used = attempt;
    }
    if (getenv("LDPC_DEBUG"))
        fprintf(stderr, "ldpc: build_H ok=%d attempts=%d\n", ok,
                attempt_used + 1);
    if (ok != 0) {
        free_ldpc(L);
        return NULL;
    }
    int gj = gauss_jordan(L);
    if (getenv("LDPC_DEBUG"))
        fprintf(stderr, "ldpc: gauss_jordan=%d\n", gj);
    if (gj != 0) {
        free_ldpc(L);
        return NULL;
    }
    /* edge ids for the decoder: chk_edge[j*wr+k] = var*wc+w */
    for (int j = 0; j < m; j++)
        for (int k = 0; k < wr; k++) {
            int v = L->chk_var[j * wr + k];
            int e = -1;
            for (int w = 0; w < LDPC_WC; w++)
                if (L->var_chk[v * LDPC_WC + w] == j)
                    e = v * LDPC_WC + w;
            L->chk_edge[j * wr + k] = e;
        }

    ecc_codec_t *c = (ecc_codec_t *)calloc(1, sizeof(*c));
    if (!c) {
        free_ldpc(L);
        return NULL;
    }
    char *name = (char *)malloc(16);
    if (!name) {
        free_ldpc(L);
        free(c);
        return NULL;
    }
    snprintf(name, 16, "%s", tag);
    c->name = name;
    c->desc = "regular LDPC, min-sum belief propagation";
    c->block_data = (size_t)L->kbytes;
    c->encode = ldpc_encode;
    c->decode = ldpc_decode;
    c->recover_verified = NULL;
    c->destroy = ldpc_destroy;
    c->priv = L;
    return c;
}
