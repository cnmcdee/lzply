/* p2.c - Phase 2: decoder-centric FEC comparison for lzply.
 *
 * Phase 1 searched CODES by d_min and found only random CRC wins.
 * Phase 2 asks the decoder question: at the same (n,k,r), on the same
 * damage, how much does the DECODER matter? Schemes compared on
 * identical (message, error) trial streams:
 *   bch-bm       : real lzply BCH (../bch.c) + Berlekamp-Massey decode
 *   bch-grand    : the SAME BCH generator poly, decoded by hard GRAND
 *                  (weight-ordered noise guesses = ML within budget)
 *   crc-grand    : Phase-1 searched CRC poly + GRAND
 *   crc-grandmo  : searched CRC poly + GRAND-MO (guesses ordered by
 *                  Markov burst-model likelihood, Viterbi-scored)
 *   rlc-grandmo  : random parity-check matrix + GRAND-MO
 *   ebch-grand   : extended BCH g(x)*(x+1), +1 parity bit, +GRAND
 * Damage models: iid scattered bit flips; Gilbert 2-state burst
 * channel (mean burst L, overall BER, optional background p0).
 * Metric: block repair rate = fraction of trials where the decoder
 * returns exactly the transmitted codeword, plus mean guess-scan
 * position and budget-exhaustion count. No integration change here.
 *
 * Layout: codeword bit i (0 = LSB) is coefficient of x^i; data in
 * the high k bits, parity in the low r bits; n <= 64 (blob mode uses
 * 640-bit streams sliced into 32-bit blocks, plus one 640-bit BCH).
 * The BM path maps p2 bit positions onto bch.c stored bytes by pure
 * reversal (stored bit s <-> p2 bit n-1-s); both are the same set of
 * multiples of g(x), so the comparison is exact.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <math.h>
#include "../bch.h"
#include "fit_params.h"

/* ---------------- PRNG: xorshift64* ---------------- */
static uint64_t rng_s;
static void rng_seed(uint64_t s){ rng_s = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void){
    uint64_t x = rng_s; x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_s = x; return x * 0x2545F4914F6CDD1DULL;
}
static double rng_uniform(void){ return (rng_next() >> 11) * (1.0 / 9007199254740992.0); }
static int popcnt64(uint64_t x){ return __builtin_popcountll(x); }

/* ---------------- polynomial arithmetic over GF(2) ---------------- */
static uint64_t poly_mod(uint64_t v, int deg_v, uint64_t g, int r){
    for(int i = deg_v - 1; i >= r; i--)
        if((v >> i) & 1ULL) v ^= (g << (i - r));
    return v & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1));
}

/* ---------------- code abstraction (syndrome function only) ---------------- */
typedef struct {
    char name[64];
    int n, k, r;
    int is_rlc;
    uint64_t g;          /* cyclic generator (0 for RLC) */
    uint64_t s[64];      /* single-bit syndromes (cyclic) */
    uint64_t hrow[64];   /* parity-check rows as masks over n bits (RLC) */
} code_t;

static uint64_t code_syn(const code_t *c, uint64_t e){
    if(c->is_rlc){
        uint64_t s = 0;
        for(int j = 0; j < c->r; j++)
            s |= (uint64_t)(__builtin_parityll(e & c->hrow[j])) << j;
        return s;
    }
    uint64_t s = 0;
    while(e){ int i = __builtin_ctzll(e); e &= e - 1; s ^= c->s[i]; }
    return s;
}

static void code_cyclic(code_t *c, const char *name, uint64_t g, int r, int n){
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
    c->g = g; c->r = r; c->n = n; c->k = n - r; c->is_rlc = 0;
    for(int i = 0; i < n; i++){
        if(i < r) c->s[i] = 1ULL << i;
        else { int j = i - r; c->s[i] = poly_mod((1ULL << j) << r, j + r + 1, g, r); }
    }
}

/* Random parity-check matrix, r rows over n bits, full rank r. */
static int code_rlc(code_t *c, const char *name, int n, int r, uint64_t seed){
    memset(c, 0, sizeof *c);
    snprintf(c->name, sizeof c->name, "%s", name);
    c->n = n; c->k = n - r; c->r = r; c->is_rlc = 1; c->g = 0;
    uint64_t mask = (n >= 64) ? ~0ULL : ((1ULL << n) - 1);
    for(int attempt = 0; attempt < 200; attempt++){
        rng_seed(seed + (uint64_t)attempt * 0x100000001B3ULL);
        for(int j = 0; j < r; j++) c->hrow[j] = rng_next() & mask;
        /* rank check by elimination on rows */
        uint64_t rows[64]; memcpy(rows, c->hrow, sizeof rows);
        int rank = 0;
        for(int col = n - 1; col >= 0 && rank < r; col--){
            int piv = -1;
            for(int i = rank; i < r; i++) if((rows[i] >> col) & 1ULL){ piv = i; break; }
            if(piv < 0) continue;
            uint64_t t = rows[rank]; rows[rank] = rows[piv]; rows[piv] = t;
            for(int i = 0; i < r; i++)
                if(i != rank && ((rows[i] >> col) & 1ULL)) rows[i] ^= rows[rank];
            rank++;
        }
        if(rank == r) return 1;
    }
    return 0;
}

/* Exact d_min by Gray-code enumeration (k <= 24), cross-check vs Phase 1. */
static int dmin_exact(const code_t *c, uint64_t *admin){
    int k = c->k;
    uint64_t basis[64];
    for(int i = 0; i < k; i++){
        uint64_t m = 1ULL << i;
        uint64_t cw = (m << c->r);
        /* parity of unit message: syndrome of the data part */
        uint64_t par = code_syn(c, cw ^ (m << c->r)); /* not used; compute directly */
        (void)par;
        /* codeword = data bits + parity bits: parity = syn of data-only error */
        uint64_t e = m << c->r; /* error vector = data bits only */
        uint64_t syn;
        if(c->is_rlc){
            /* parity bits p satisfy H.(m,p)=0; solve via syndrome: syn(e) = H.e
             * gives the parity bits directly when H is in [A|I] form -- not
             * guaranteed here, so build codeword via generator instead. */
            syn = 0; (void)syn;
            basis[i] = 0; /* RLC exact dmin not supported this way */
        } else {
            uint64_t p = 0;
            /* parity = poly remainder of the message */
            p = poly_mod(m << c->r, k + c->r, c->g, c->r);
            basis[i] = (m << c->r) | p;
        }
        (void)e;
    }
    if(c->is_rlc) return -1;
    uint64_t total = 1ULL << k, prev = 0, cw = 0, cnt = 0;
    int best = c->n + 1;
    for(uint64_t m = 1; m < total; m++){
        uint64_t g = m ^ (m >> 1);
        int bit = __builtin_ctzll(g ^ prev);
        prev = g; cw ^= basis[bit];
        int w = popcnt64(cw);
        if(w < best){ best = w; cnt = 1; }
        else if(w == best) cnt++;
    }
    if(admin) *admin = cnt;
    return best;
}

/* ---------------- guess lists ---------------- */
typedef struct { uint64_t *pat, *syn; size_t n, cap; } glist_t;
static void glist_add(glist_t *L, const code_t *c, uint64_t p){
    if(L->n == L->cap){
        L->cap = L->cap ? L->cap * 2 : 1024;
        L->pat = realloc(L->pat, L->cap * sizeof *L->pat);
        L->syn = realloc(L->syn, L->cap * sizeof *L->syn);
        if(!L->pat || !L->syn){ fprintf(stderr, "oom\n"); exit(1); }
    }
    L->pat[L->n] = p;
    L->syn[L->n] = code_syn(c, p);
    L->n++;
}
static void comb_rec(glist_t *L, const code_t *c, int n, int w, int start, int depth, uint64_t cur){
    if(depth == w){ glist_add(L, c, cur); return; }
    for(int i = start; i <= n - (w - depth); i++)
        comb_rec(L, c, n, w, i + 1, depth + 1, cur | (1ULL << i));
}
/* GRAND list: all patterns of weight 0..W, weight order. */
static void glist_grand(glist_t *L, const code_t *c, int W){
    memset(L, 0, sizeof *L);
    for(int w = 0; w <= W; w++) comb_rec(L, c, c->n, w, 0, 0, 0);
}
/* Burst patterns of length 1..Lmax (first and last bit 1). */
static void glist_bursts(glist_t *L, const code_t *c, int Lmax){
    int n = c->n;
    for(int len = 1; len <= Lmax && len <= n; len++){
        int nmid = len - 2;
        uint64_t np = (len <= 2) ? 1 : (1ULL << nmid);
        for(int s = 0; s + len <= n; s++){
            for(uint64_t mid = 0; mid < np; mid++){
                uint64_t e = (1ULL << s) | (1ULL << (s + len - 1));
                for(int j = 0; j < nmid; j++)
                    if((mid >> j) & 1) e |= 1ULL << (s + 1 + j);
                glist_add(L, c, e);
            }
        }
    }
}

/* Viterbi log-likelihood of a noise pattern under the Gilbert model.
 * States G/B; transitions a (G->B), b (B->G); emissions p0 (flip in G),
 * q1 (flip in B); steady-state start f = P(B). */
typedef struct { double a, b, p0, q1, f; } gmodel_t;
static double pattern_ll(uint64_t pat, int n, const gmodel_t *m){
    const double NEG = -1e100;
    double lg0 = log(1.0 - m->f), lb0 = log(m->f);
    double lgG = log(1.0 - m->a), lgB = log(m->a);
    double lbG = log(m->b), lbB = log(1.0 - m->b);
    double eG1 = log(m->p0), eG0 = log(1.0 - m->p0);
    double eB1 = log(m->q1), eB0 = log(1.0 - m->q1);
    double vG = lg0, vB = lb0;
    for(int i = 0; i < n; i++){
        int bit = (pat >> i) & 1ULL;
        double nG = fmax(vG + lgG, vB + lbG) + (bit ? eG1 : eG0);
        double nB = fmax(vG + lgB, vB + lbB) + (bit ? eB1 : eB0);
        vG = nG; vB = nB;
    }
    double r = fmax(vG, vB);
    return (r < NEG/2) ? NEG : r;
}
typedef struct { uint64_t pat, syn; double ll; } scored_t;
static int cmp_scored(const void *a, const void *b){
    double x = ((const scored_t*)a)->ll, y = ((const scored_t*)b)->ll;
    if(x != y) return (x < y) - (x > y); /* descending LL */
    uint64_t pa = ((const scored_t*)a)->pat, pb = ((const scored_t*)b)->pat;
    return (pa > pb) - (pa < pb);
}
/* GRAND-MO list: union of bursts (<=Lmax) and weight<=W patterns,
 * scored by Markov LL, deduped, truncated to budget. */
static void glist_grandmo(glist_t *L, const code_t *c, int W, int Lmax,
                          const gmodel_t *m, size_t budget){
    glist_t tmp; memset(&tmp, 0, sizeof tmp);
    glist_bursts(&tmp, c, Lmax);
    glist_t w; memset(&w, 0, sizeof w);
    glist_grand(&w, c, W);
    for(size_t i = 0; i < w.n; i++) glist_add(&tmp, c, w.pat[i]);
    free(w.pat); free(w.syn);
    scored_t *sc = malloc(tmp.n * sizeof *sc);
    for(size_t i = 0; i < tmp.n; i++){
        sc[i].pat = tmp.pat[i]; sc[i].syn = tmp.syn[i];
        sc[i].ll = pattern_ll(tmp.pat[i], c->n, m);
    }
    free(tmp.pat); free(tmp.syn);
    qsort(sc, tmp.n, sizeof *sc, cmp_scored);
    memset(L, 0, sizeof *L);
    for(size_t i = 0; i < tmp.n && L->n < budget; i++){
        if(L->n > 0 && sc[i].pat == L->pat[L->n - 1]) continue; /* dedupe */
        if(L->n == L->cap){
            L->cap = L->cap ? L->cap * 2 : 1024;
            L->pat = realloc(L->pat, L->cap * sizeof *L->pat);
            L->syn = realloc(L->syn, L->cap * sizeof *L->syn);
        }
        L->pat[L->n] = sc[i].pat; L->syn[L->n] = sc[i].syn; L->n++;
    }
    free(sc);
}

/* --- Milestone 2.1: mixture ordering + two-pass arbitration --- */
/* iid log-likelihood of a pattern (weight w, n bits, flip prob p). */
static double pattern_ll_iid(uint64_t pat, int n, double p){
    int w = popcnt64(pat);
    return w * log(p) + (n - w) * log(1.0 - p);
}
/* Mixture LL: log( wb*exp(LLb) + (1-wb)*exp(LLi) ), logsumexp form.
 * wb = prior weight on the burst component, p_iid = iid flip prob. */
static double pattern_ll_mix(uint64_t pat, int n, const gmodel_t *m, double p_iid, double wb){
    double lb = pattern_ll(pat, n, m);
    double li = pattern_ll_iid(pat, n, p_iid);
    double a = log(wb) + lb, b = log(1.0 - wb) + li;
    double mx = fmax(a, b);
    return mx + log(exp(a - mx) + exp(b - mx));
}
/* GRAND-MO list, scored by mixture LL instead of pure burst LL.
 * Same guess universe as GRAND-MO (bursts <= Lmax + weight <= W). */
static void glist_grandmix(glist_t *L, const code_t *c, int W, int Lmax,
                           const gmodel_t *m, double p_iid, double wb, size_t budget){
    glist_t tmp; memset(&tmp, 0, sizeof tmp);
    glist_bursts(&tmp, c, Lmax);
    glist_t w; memset(&w, 0, sizeof w);
    glist_grand(&w, c, W);
    for(size_t i = 0; i < w.n; i++) glist_add(&tmp, c, w.pat[i]);
    free(w.pat); free(w.syn);
    scored_t *sc = malloc(tmp.n * sizeof *sc);
    for(size_t i = 0; i < tmp.n; i++){
        sc[i].pat = tmp.pat[i]; sc[i].syn = tmp.syn[i];
        sc[i].ll = pattern_ll_mix(tmp.pat[i], c->n, m, p_iid, wb);
    }
    free(tmp.pat); free(tmp.syn);
    qsort(sc, tmp.n, sizeof *sc, cmp_scored);
    memset(L, 0, sizeof *L);
    for(size_t i = 0; i < tmp.n && L->n < budget; i++){
        if(L->n > 0 && sc[i].pat == L->pat[L->n - 1]) continue; /* dedupe */
        if(L->n == L->cap){
            L->cap = L->cap ? L->cap * 2 : 1024;
            L->pat = realloc(L->pat, L->cap * sizeof *L->pat);
            L->syn = realloc(L->syn, L->cap * sizeof *L->syn);
        }
        L->pat[L->n] = sc[i].pat; L->syn[L->n] = sc[i].syn; L->n++;
    }
    free(sc);
}
/* First guess whose syndrome matches syn(e): returns 1 and *pat if the
 * first match is the true error, 0 and *pat if it is a different pattern
 * (miscorrection), -1 if no guess matches (exhausted). */
static int grand_first(const glist_t *L, const code_t *c, uint64_t e, uint64_t *pat){
    uint64_t s = code_syn(c, e);
    for(size_t i = 0; i < L->n; i++)
        if(L->syn[i] == s){ *pat = L->pat[i]; return (L->pat[i] == e) ? 1 : 0; }
    return -1;
}

/* Decode by guess-list scan: success iff first guess with syndrome
 * syn(e) equals e. Returns scan index, or -1 if not found (exhausted). */
static long grand_scan(const glist_t *L, const code_t *c, uint64_t e){
    uint64_t s = code_syn(c, e);
    for(size_t i = 0; i < L->n; i++)
        if(L->syn[i] == s) return (L->pat[i] == e) ? (long)i : -2L;
    return -1;
}

/* ---------------- damage channels ---------------- */
typedef struct { int kind; double p; gmodel_t gm; } chan_t; /* kind 0 scat, 1 gilbert */
static uint64_t chan_draw(const chan_t *ch, int n){
    uint64_t e = 0;
    if(ch->kind == 0){
        for(int i = 0; i < n; i++)
            if(rng_uniform() < ch->p) e |= 1ULL << i;
        return e;
    }
    int state = (rng_uniform() < ch->gm.f) ? 1 : 0;
    for(int i = 0; i < n; i++){
        double fp = state ? ch->gm.q1 : ch->gm.p0;
        if(rng_uniform() < fp) e |= 1ULL << i;
        double u = rng_uniform();
        state = state ? ((u < ch->gm.b) ? 0 : 1) : ((u < ch->gm.a) ? 1 : 0);
    }
    return e;
}
/* Gilbert params from (mean burst L, overall BER, background p0, q1). */
static chan_t chan_burst(double L, double ber, double p0, double q1){
    chan_t ch; ch.kind = 1;
    double f = (ber - p0) / (q1 - p0);
    double b = 1.0 / L;
    ch.gm.b = b; ch.gm.a = f * b / (1.0 - f);
    ch.gm.p0 = p0; ch.gm.q1 = q1; ch.gm.f = f;
    ch.p = ber;
    return ch;
}

/* ---------------- BM baseline via real lzply bch.c ---------------- */
/* p2 bit i <-> bch.c stored bit (n-1-i); stored bit s = byte s/8, bit 7-(s%8). */
static void msg_to_data(uint64_t msg, int k, int D, uint8_t *data){
    memset(data, 0, D);
    for(int j = 0; j < k; j++){
        if((msg >> j) & 1ULL){
            int s = k - 1 - j;
            data[s / 8] |= (uint8_t)(1u << (7 - (s % 8)));
        }
    }
}
/* One BM trial: encode msg (D bytes), flip bits per p2 error mask e
 * (n bits), decode with real bch_decode_block. Returns 1 repaired,
 * 0 uncorrectable, -1 miscorrected (decode "succeeded" wrong). */
static int bm_trial(uint64_t msg, uint64_t e, const bch_poly_t *poly, int D, int n){
    uint8_t data[64], enc[128], cor[128], dec[64];
    msg_to_data(msg, 8 * D, D, data);
    size_t slen = bch_block_stored_len(D, poly);
    if(bch_encode_block(data, D, poly, enc) != 0) return 0;
    memcpy(cor, enc, slen);
    for(int i = 0; i < n; i++){
        if((e >> i) & 1ULL){
            int s = n - 1 - i;
            cor[s / 8] ^= (uint8_t)(1u << (7 - (s % 8)));
        }
    }
    int corr = 0;
    int rc = bch_decode_block(cor, slen, D, poly, dec, &corr);
    if(rc != 0) return 0;
    return (memcmp(dec, data, D) == 0) ? 1 : -1;
}

/* ---------------- schemes ---------------- */
typedef struct {
    char name[48];
    code_t code;        /* syndrome code for guess-list schemes */
    int has_code;
    glist_t gl;         /* guess list (grand / grandmo) */
    int is_bm;
    const bch_poly_t *poly; int D; int n; /* BM params */
    long repaired, miscorr, exhausted;
    double scan_sum;
    long scan_trials;
    int is_2pass;
    glist_t gl2;        /* second guess list (2-pass: GRAND + GRAND-MO) */
    const gmodel_t *mix_model; double mix_p, mix_w; /* arbitration mixture */
    long agree, disagree, arb_ok, arb_bad, single_rep, single_misc;
} scheme_t;

static void scheme_grand(scheme_t *s, const char *name, const code_t *c, int W){
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->code = *c; s->has_code = 1; s->is_bm = 0;
    glist_grand(&s->gl, c, W);
}
static void scheme_grandmo(scheme_t *s, const char *name, const code_t *c,
                           int W, int Lmax, const gmodel_t *m, size_t budget){
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->code = *c; s->has_code = 1; s->is_bm = 0;
    glist_grandmo(&s->gl, c, W, Lmax, m, budget);
}
static void scheme_grandmix(scheme_t *s, const char *name, const code_t *c,
                            int W, int Lmax, const gmodel_t *m, size_t budget){
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->code = *c; s->has_code = 1; s->is_bm = 0;
    glist_grandmix(&s->gl, c, W, Lmax, m, 0.01, 0.5, budget);
}
static void scheme_2pass(scheme_t *s, const char *name, const code_t *c,
                         int W, int Lmax, const gmodel_t *m, size_t budget){
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->code = *c; s->has_code = 1; s->is_bm = 0; s->is_2pass = 1;
    glist_grand(&s->gl, c, W);              /* list 1: iid GRAND */
    glist_grandmo(&s->gl2, c, W, Lmax, m, budget); /* list 2: GRAND-MO */
    s->mix_model = m; s->mix_p = 0.01; s->mix_w = 0.5;
}
static void scheme_bm(scheme_t *s, const char *name, uint16_t poly_id, int D, int n){
    memset(s, 0, sizeof *s);
    snprintf(s->name, sizeof s->name, "%s", name);
    s->is_bm = 1; s->poly = bch_poly_by_id(poly_id); s->D = D; s->n = n;
    if(!s->poly){ fprintf(stderr, "no bch poly id 0x%04x\n", poly_id); exit(1); }
}

/* One trial of one scheme on (msg, e). e is drawn over max_n bits;
 * each scheme masks to its own n. */
static void scheme_trial(scheme_t *s, uint64_t msg, uint64_t e){
    if(s->is_2pass){
        /* Two-pass arbitration. The decoder only sees the two candidate
         * patterns and their mixture LLs -- never the true error. */
        uint64_t mask = (s->code.n >= 64) ? ~0ULL : ((1ULL << s->code.n) - 1);
        uint64_t ee = e & mask, p1 = 0, p2 = 0;
        int r1 = grand_first(&s->gl, &s->code, ee, &p1);
        int r2 = grand_first(&s->gl2, &s->code, ee, &p2);
        if(r1 < 0 && r2 < 0){ s->exhausted++; return; }
        if(r1 < 0 || r2 < 0){
            /* only one list hit: accept its candidate */
            uint64_t p = (r1 >= 0) ? p1 : p2;
            if(p == ee){ s->repaired++; s->single_rep++; }
            else { s->miscorr++; s->single_misc++; }
            return;
        }
        if(p1 == p2){
            s->agree++;
            if(p1 == ee) s->repaired++; else s->miscorr++;
            return;
        }
        s->disagree++;
        double l1 = pattern_ll_mix(p1, s->code.n, s->mix_model, s->mix_p, s->mix_w);
        double l2 = pattern_ll_mix(p2, s->code.n, s->mix_model, s->mix_p, s->mix_w);
        uint64_t pick = (l1 >= l2) ? p1 : p2;
        if(pick == ee){ s->repaired++; s->arb_ok++; }
        else { s->miscorr++; s->arb_bad++; }
        return;
    }
    if(s->is_bm){
        uint64_t mask = (s->n >= 64) ? ~0ULL : ((1ULL << s->n) - 1);
        int r = bm_trial(msg, e & mask, s->poly, s->D, s->n);
        if(r == 1) s->repaired++;
        else if(r == -1) s->miscorr++;
        return;
    }
    uint64_t mask = (s->code.n >= 64) ? ~0ULL : ((1ULL << s->code.n) - 1);
    uint64_t ee = e & mask;
    long sc = grand_scan(&s->gl, &s->code, ee);
    if(sc >= 0){ s->repaired++; s->scan_sum += sc; s->scan_trials++; }
    else if(sc == -1) s->exhausted++;
    else s->miscorr++; /* a lighter pattern shares the syndrome: ML miscorrects */
}

static void scheme_report(const char *group, const char *model, scheme_t *s, long trials, double secs){
    printf("CELL group=%s model=%s scheme=%-16s n=%d k=%d r=%d trials=%ld repaired=%ld rate=%.4f miscorr=%ld exhausted=%ld mean_scan=%.0f list=%zu agree=%ld disagree=%ld arb_ok=%ld arb_bad=%ld single_rep=%ld single_misc=%ld secs=%.1f\n",
        group, model, s->name,
        s->is_bm ? s->n : s->code.n,
        s->is_bm ? 8 * s->D : s->code.k,
        s->is_bm ? (s->n - 8 * s->D) : s->code.r,
        trials, s->repaired, (double)s->repaired / trials,
        s->miscorr, s->exhausted,
        s->scan_trials ? s->scan_sum / s->scan_trials : -1.0,
        s->is_2pass ? s->gl.n + s->gl2.n : s->gl.n,
        s->agree, s->disagree, s->arb_ok, s->arb_bad, s->single_rep, s->single_misc, secs);
    fflush(stdout);
}

/* Gilbert channel from explicit (a, b, p0, q1). */
static chan_t chan_gilbert(double a, double b, double p0, double q1){
    chan_t ch; ch.kind = 1;
    ch.gm.a = a; ch.gm.b = b; ch.gm.p0 = p0; ch.gm.q1 = q1;
    ch.gm.f = a / (a + b);
    ch.p = (1.0 - ch.gm.f) * p0 + ch.gm.f * q1;
    return ch;
}
/* Fitted burst shape (b, p0, q1) rescaled to a target BER by moving f
 * (via a). Keeps mean burst length 1/b and in-burst density q1; only
 * the burst frequency changes. Used for the ordering model of the
 * 'fitscaled' schemes and the mixture burst component. */
static chan_t chan_fit_scaled(double ber, double b, double p0, double q1){
    double f = (ber - p0) / (q1 - p0);
    chan_t ch; ch.kind = 1;
    ch.gm.b = b; ch.gm.q1 = q1; ch.gm.p0 = p0; ch.gm.f = f;
    ch.gm.a = f * b / (1.0 - f); ch.p = ber;
    return ch;
}

/* ---------------- models ---------------- */
typedef struct { char name[32]; chan_t ch; } model_t;
static int all_models(model_t *m){
    int i = 0;
    snprintf(m[i].name, sizeof m[i].name, "scat-p0.01"); m[i].ch.kind = 0; m[i].ch.p = 0.01; i++;
    snprintf(m[i].name, sizeof m[i].name, "scat-p0.03"); m[i].ch.kind = 0; m[i].ch.p = 0.03; i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-L8-BER0.01");  m[i].ch = chan_burst(8, 0.01, 0.0, 0.95); i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-L32-BER0.01"); m[i].ch = chan_burst(32, 0.01, 0.0, 0.95); i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-L8-BER0.03");  m[i].ch = chan_burst(8, 0.03, 0.0, 0.95); i++;
    snprintf(m[i].name, sizeof m[i].name, "mix-L16-BER0.01");   m[i].ch = chan_burst(16, 0.01, 0.002, 0.95); i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-FITRUN-BER0.01"); m[i].ch = chan_fit_scaled(0.01, FIT_RUN_B, FIT_RUN_P0, FIT_RUN_Q1); i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-FITRUN-BER0.03"); m[i].ch = chan_fit_scaled(0.03, FIT_RUN_B, FIT_RUN_P0, FIT_RUN_Q1); i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-FITMIX-BER0.01"); m[i].ch = chan_fit_scaled(0.01, FIT_MIX_B, FIT_MIX_P0, FIT_MIX_Q1); i++;
    snprintf(m[i].name, sizeof m[i].name, "burst-FITMIX-BER0.03"); m[i].ch = chan_fit_scaled(0.03, FIT_MIX_B, FIT_MIX_P0, FIT_MIX_Q1); i++;
    return i;
}
/* GRAND-MO model for list ordering: use the burst model itself when the
 * channel is bursty, else the L8 burst model as a generic burst prior. */
static gmodel_t list_model_for(const chan_t *ch){
    if(ch->kind == 1) return ch->gm;
    chan_t b = chan_burst(8, 0.01, 0.0, 0.95);
    return b.gm;
}

/* Run one group x one model. schemes[] built by caller for this model
 * (GRAND-MO lists depend on the model). trials drawn with seed. */
static void run_group_model(const char *group, const model_t *mo,
                            scheme_t *sch, int nsch, int max_n,
                            int kmax, long trials, uint64_t seed){
    for(int i = 0; i < nsch; i++){
        sch[i].repaired = sch[i].miscorr = sch[i].exhausted = 0;
        sch[i].scan_sum = 0; sch[i].scan_trials = 0;
        sch[i].agree = sch[i].disagree = sch[i].arb_ok = sch[i].arb_bad = 0;
        sch[i].single_rep = sch[i].single_misc = 0;
    }
    uint64_t kmask = (kmax >= 64) ? ~0ULL : ((1ULL << kmax) - 1);
    rng_seed(seed);
    clock_t t0 = clock();
    for(long t = 0; t < trials; t++){
        uint64_t msg = rng_next() & kmask;
        uint64_t e = chan_draw(&mo->ch, max_n);
        for(int i = 0; i < nsch; i++) scheme_trial(&sch[i], msg, e);
    }
    clock_t t1 = clock();
    double secs = (double)(t1 - t0) / CLOCKS_PER_SEC;
    for(int i = 0; i < nsch; i++) scheme_report(group, mo->name, &sch[i], trials, secs);
}

/* ---------------- blob mode: 384 data bits, 384 parity bits ----------------
 * A: one BCH block D=48 t=32 (m=12, r=384, n=768) + BM.
 * B: 24 x CRC(32,16,16) 0x109b1 + GRAND-MO per block.
 * C: 24 x RLC(32,16) + GRAND-MO per block.
 * D: 24 x BCH m8t2 (32,16,16) + BM per block.
 * Damage drawn over the 768-bit stored stream; blob repaired iff every
 * block repaired (A: the single block). */
static void run_blob(const model_t *mo, long trials, uint64_t seed){
    const bch_poly_t *big = bch_poly_for_data(48, 32);
    if(!big){ fprintf(stderr, "no big poly\n"); exit(1); }
    printf("# blob: big poly id=0x%04x m=%d t=%d r=%d n=%d\n",
        big->id, big->m, big->t, big->r, 8 * 48 + big->r);
    code_t crc; code_cyclic(&crc, "crc-0x109b1", 0x109b1ULL, 16, 32);
    code_t rlc; if(!code_rlc(&rlc, "rlc32", 32, 16, 0xC0FFEEULL)){ fprintf(stderr, "rlc fail\n"); exit(1); }
    code_t bch; code_cyclic(&bch, "bch-m8t2", 0x1cbe3ULL, 16, 32);
    gmodel_t lm = list_model_for(&mo->ch);
    scheme_t sb, sr, sd;
    scheme_grandmo(&sb, "crc-blocks-grandmo", &crc, 4, 12, &lm, 1000000);
    scheme_grandmo(&sr, "rlc-blocks-grandmo", &rlc, 4, 12, &lm, 1000000);
    scheme_bm(&sd, "bch-blocks-bm", 0x0004, 2, 32);
    /* per-block error slices come from the 640-bit stream; simulate the
     * stream as 10 uint64 words. */
    long repA = 0, misA = 0, repB = 0, misB = 0, repC = 0, misC = 0, repD = 0, misD = 0;
    long exB = 0, exC = 0;
    double scanB = 0, scanC = 0; long nscanB = 0, nscanC = 0;
    rng_seed(seed);
    clock_t t0 = clock();
    for(long t = 0; t < trials; t++){
        /* random 48-byte message */
        uint8_t data[48];
        for(int i = 0; i < 48; i += 8){ uint64_t v = rng_next(); memcpy(data + i, &v, 8); }
        /* error stream: draw 640 bits through the channel state machine.
         * chan_draw works on <=64-bit words; draw per 64-bit word, carrying
         * the Gilbert state across words via a fresh draw per word is wrong
         * for bursts spanning words -- so draw bit by bit here. */
        uint64_t ew[12] = {0};
        if(mo->ch.kind == 0){
            for(int w = 0; w < 12; w++)
                for(int i = 0; i < 64; i++)
                    if(rng_uniform() < mo->ch.p) ew[w] |= 1ULL << i;
        } else {
            int state = (rng_uniform() < mo->ch.gm.f) ? 1 : 0;
            for(int w = 0; w < 12; w++)
                for(int i = 0; i < 64; i++){
                    double fp = state ? mo->ch.gm.q1 : mo->ch.gm.p0;
                    if(rng_uniform() < fp) ew[w] |= 1ULL << i;
                    double u = rng_uniform();
                    state = state ? ((u < mo->ch.gm.b) ? 0 : 1) : ((u < mo->ch.gm.a) ? 1 : 0);
                }
        }
        /* A: one big BCH block over the 640-bit stream. p2 stream bit i
         * (i=0..639) <-> stored bit (639-i). Build the 640-bit error mask
         * in p2 order, then map into bytes for bm_trial via n=640. */
        uint8_t enc[128], cor[128], dec[64];
        size_t slen = bch_block_stored_len(48, big);
        if(bch_encode_block(data, 48, big, enc) != 0){ fprintf(stderr, "blob enc fail\n"); exit(1); }
        memcpy(cor, enc, slen);
        for(int w = 0; w < 12; w++)
            for(int i = 0; i < 64; i++){
                if((ew[w] >> i) & 1ULL){
                    int p2 = w * 64 + i;          /* p2 stream position */
                    int s = 767 - p2;             /* stored bit */
                    cor[s / 8] ^= (uint8_t)(1u << (7 - (s % 8)));
                }
            }
        int rc = bch_decode_block(cor, slen, 48, big, dec, NULL);
        if(rc == 0 && memcmp(dec, data, 48) == 0) repA++;
        else if(rc == 0) misA++;
        /* B/C/D: 20 blocks of 32 stored bits. Block j covers stream
         * bits [32j, 32j+32) in p2 order; block-local bit i = stream
         * bit 32j+i. */
        int okB = 1, okC = 1, okD = 1;
        for(int j = 0; j < 24 && (okB || okC || okD); j++){
            uint64_t eb = 0;
            for(int i = 0; i < 32; i++){
                int p2 = 32 * j + i;
                if((ew[p2 / 64] >> (p2 % 64)) & 1ULL) eb |= 1ULL << i;
            }
            uint64_t msg = 0;
            for(int b = 0; b < 16; b++){ /* data bits of block j, from data[] */
                int bit = 16 * j + b; /* p2 data-bit index across the blob */
                if((data[bit / 8] >> (7 - (bit % 8))) & 1u) msg |= 1ULL << b;
            }
            if(okB){
                long scr = grand_scan(&sb.gl, &sb.code, eb);
                if(scr >= 0){ scanB += scr; nscanB++; }
                else if(scr == -1){ exB++; okB = 0; }
                else { misB++; okB = 0; }
            }
            if(okC){
                long scr = grand_scan(&sr.gl, &sr.code, eb);
                if(scr >= 0){ scanC += scr; nscanC++; }
                else if(scr == -1){ exC++; okC = 0; }
                else { misC++; okC = 0; }
            }
            if(okD){
                int r = bm_trial(msg, eb, bch_poly_by_id(0x0004), 2, 32);
                if(r != 1){ if(r == -1) misD++; okD = 0; }
            }
        }
        if(okB) repB++;
        if(okC) repC++;
        if(okD) repD++;
    }
    clock_t t1 = clock();
    double secs = (double)(t1 - t0) / CLOCKS_PER_SEC;
    printf("CELL group=blob model=%s scheme=%-16s n=768 k=384 r=384 trials=%ld repaired=%ld rate=%.4f miscorr=%ld exhausted=0 mean_scan=-1 list=0 secs=%.1f\n",
        mo->name, "bch-big-bm", trials, repA, (double)repA / trials, misA, secs);
    printf("CELL group=blob model=%s scheme=%-16s n=768 k=384 r=384 trials=%ld repaired=%ld rate=%.4f miscorr=%ld exhausted=%ld mean_scan=%.0f list=%zu secs=%.1f\n",
        mo->name, "crc-blocks-grandmo", trials, repB, (double)repB / trials, misB, exB,
        nscanB ? scanB / nscanB : -1.0, sb.gl.n, secs);
    printf("CELL group=blob model=%s scheme=%-16s n=768 k=384 r=384 trials=%ld repaired=%ld rate=%.4f miscorr=%ld exhausted=%ld mean_scan=%.0f list=%zu secs=%.1f\n",
        mo->name, "rlc-blocks-grandmo", trials, repC, (double)repC / trials, misC, exC,
        nscanC ? scanC / nscanC : -1.0, sr.gl.n, secs);
    printf("CELL group=blob model=%s scheme=%-16s n=768 k=384 r=384 trials=%ld repaired=%ld rate=%.4f miscorr=%ld exhausted=0 mean_scan=-1 list=0 secs=%.1f\n",
        mo->name, "bch-blocks-bm", trials, repD, (double)repD / trials, misD, secs);
    fflush(stdout);
    free(sb.gl.pat); free(sb.gl.syn);
    free(sr.gl.pat); free(sr.gl.syn);
}

/* ---------------- selftest ---------------- */
static int fails = 0;
#define CHECK(cond, ...) do{ if(!(cond)){ printf("SELFTEST FAIL " __VA_ARGS__); printf("\n"); fails++; } }while(0)
static int cmd_selftest(void){
    /* 1. GRAND == brute-force nearest codeword on Hamming(7,4). */
    code_t ham; code_cyclic(&ham, "hamming74", 0xbULL, 3, 7);
    glist_t gl; glist_grand(&gl, &ham, 3);
    /* all 16 codewords by brute force */
    uint64_t cw[16];
    for(int m = 0; m < 16; m++){
        uint64_t par = poly_mod((uint64_t)m << 3, 4 + 3, 0xbULL, 3);
        cw[m] = ((uint64_t)m << 3) | par;
    }
    for(uint64_t y = 0; y < 128; y++){
        int bestd = 99, bestm = -1, nbest = 0;
        for(int m = 0; m < 16; m++){
            int d = popcnt64(y ^ cw[m]);
            if(d < bestd){ bestd = d; bestm = m; nbest = 1; }
            else if(d == bestd) nbest++;
        }
        /* GRAND decode of y: find first guess g with syn(y^g)==0, i.e.
         * syn(g)==syn(y); decoded word = y^g. */
        uint64_t s = code_syn(&ham, y);
        uint64_t dec = y; int found = 0;
        for(size_t i = 0; i < gl.n; i++){
            if(gl.syn[i] == s){ dec = y ^ gl.pat[i]; found = 1; break; }
        }
        if(nbest == 1){
            CHECK(found && dec == cw[bestm], "hamming74 y=0x%llx grand!=brute", (unsigned long long)y);
        }
    }
    printf("SELFTEST ok   GRAND == brute-force ML on Hamming(7,4) (128 words)\n");
    free(gl.pat); free(gl.syn);
    /* 2. d_min cross-check vs Phase 1 (exact Gray enumeration). */
    code_t c1; code_cyclic(&c1, "crc-0x109b1", 0x109b1ULL, 16, 32);
    uint64_t ad; int d = dmin_exact(&c1, &ad);
    CHECK(d == 7, "0x109b1 dmin=%d want 7", d);
    printf("SELFTEST ok   0x109b1 dmin=7 (admin=%llu)\n", (unsigned long long)ad);
    code_t c2; code_cyclic(&c2, "crc-0x1343", 0x1343ULL, 12, 24);
    d = dmin_exact(&c2, &ad);
    CHECK(d == 6, "0x1343 dmin=%d want 6", d);
    printf("SELFTEST ok   0x1343 dmin=6\n");
    code_t c3; code_cyclic(&c3, "crc-0x14669", 0x14669ULL, 16, 64);
    /* k=48: Gray enumeration infeasible; verify via syndrome certify t=2
     * using the guess-list machinery: all weight<=2 syndromes distinct. */
    glist_t w2; glist_grand(&w2, &c3, 2);
    int ok = 1;
    for(size_t i = 1; i < w2.n && ok; i++){ /* skip i=0: the zero pattern */
        if(w2.syn[i] == 0) ok = 0;
        for(size_t j = i + 1; j < w2.n; j++)
            if(w2.syn[i] == w2.syn[j]){ ok = 0; break; }
    }
    CHECK(ok, "0x14669 weight<=2 syndrome collision (dmin<5)");
    printf("SELFTEST ok   0x14669 dmin>=5 by syndrome certification\n");
    free(w2.pat); free(w2.syn);
    /* 3. BM mapping: p2 bits -> bch.c stored bytes, round trip + 1-bit fix. */
    const bch_poly_t *poly = bch_poly_by_id(0x0004); /* m8t2 */
    rng_seed(42);
    for(int trial = 0; trial < 200; trial++){
        uint64_t msg = rng_next() & 0xFFFF;
        int r = bm_trial(msg, 0, poly, 2, 32);
        CHECK(r == 1, "bm clean trial %d rc=%d", trial, r);
        uint64_t e = 1ULL << (rng_next() % 32);
        r = bm_trial(msg, e, poly, 2, 32);
        CHECK(r == 1, "bm 1-bit trial %d rc=%d", trial, r);
    }
    printf("SELFTEST ok   BM mapping round-trip + 1-bit correction (200 trials)\n");
    /* 4. GRAND-MO list contains every burst of length <= 6 (count check). */
    code_t c4; code_cyclic(&c4, "crc32", 0x109b1ULL, 16, 32);
    chan_t b = chan_burst(8, 0.01, 0.0, 0.95);
    glist_t gm; glist_grandmo(&gm, &c4, 4, 12, &b.gm, 1000000);
    size_t nb = 0;
    for(size_t i = 0; i < gm.n; i++){
        uint64_t p = gm.pat[i];
        if(!p) continue; /* zero pattern: span undefined */
        int lo = __builtin_ctzll(p), hi = 63 - __builtin_clzll(p);
        if(hi - lo + 1 <= 6) nb++;
    }
    size_t want = 0;
    for(int L = 1; L <= 6; L++) want += (size_t)(32 - L + 1) * (L <= 2 ? 1 : (1u << (L - 2)));
    CHECK(nb == want, "grandmo burst<=6 count %zu want %zu", nb, want);
    printf("SELFTEST ok   GRAND-MO list holds all %zu bursts of length <= 6\n", want);
    free(gm.pat); free(gm.syn);
    /* 5. RLC rank + syndrome linearity. */
    code_t rl; CHECK(code_rlc(&rl, "rlc", 32, 16, 0x1234), "rlc build");
    rng_seed(7);
    for(int t = 0; t < 100; t++){
        uint64_t e1 = rng_next() & 0xFFFFFFFFULL, e2 = rng_next() & 0xFFFFFFFFULL;
        CHECK(code_syn(&rl, e1 ^ e2) == (code_syn(&rl, e1) ^ code_syn(&rl, e2)),
              "rlc syndrome linearity");
    }
    printf("SELFTEST ok   RLC rank + syndrome linearity\n");
    printf(fails ? "SELFTEST %d FAILURES\n" : "SELFTEST ALL PASS (0 failures)\n", fails);
    return fails ? 1 : 0;
}

/* ---------------- matrix driver ---------------- */
static void build_group(const char *group, const model_t *mo, scheme_t *sch, int *nsch, int *max_n, int *kmax){
    gmodel_t lm = list_model_for(&mo->ch);
    /* Milestone 2.1 ordering models (fixed across test models, except
     * 'scaled' which rescales the fitted burst frequency to the test BER):
     *  fix8 = generic L8 burst prior; fit = fitted RUN params, native;
     *  fitscaled = fitted RUN shape at the test BER; fitmix = fitted MIX
     *  params, native. */
    chan_t b8 = chan_burst(8, 0.01, 0.0, 0.95);
    gmodel_t fix8 = b8.gm;
    gmodel_t fitm = chan_gilbert(FIT_RUN_A, FIT_RUN_B, FIT_RUN_P0, FIT_RUN_Q1).gm;
    gmodel_t fitsm = chan_fit_scaled(mo->ch.p, FIT_RUN_B, FIT_RUN_P0, FIT_RUN_Q1).gm;
    gmodel_t fitmixm = chan_gilbert(FIT_MIX_A, FIT_MIX_B, FIT_MIX_P0, FIT_MIX_Q1).gm;
    *nsch = 0;
    if(!strcmp(group, "g1")){
        code_t bch, crc, rlc;
        code_cyclic(&bch, "bch-m8t1", 0x12bULL, 8, 24);
        code_cyclic(&crc, "crc-0x1f9", 0x1f9ULL, 8, 24);
        if(!code_rlc(&rlc, "rlc24", 24, 8, 0xBEEFULL)){ fprintf(stderr, "rlc fail\n"); exit(1); }
        scheme_bm(&sch[(*nsch)++], "bch-m8t1-bm", 0x0003, 2, 24);
        scheme_grand(&sch[(*nsch)++], "bch-m8t1-grand", &bch, 4);
        scheme_grand(&sch[(*nsch)++], "crc-0x1f9-grand", &crc, 4);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1f9-grandmo", &crc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "rlc-grandmo", &rlc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1f9-grandmo-fix8", &crc, 4, 12, &fix8, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1f9-grandmo-fit", &crc, 4, 12, &fitm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1f9-grandmo-fitscaled", &crc, 4, 12, &fitsm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1f9-grandmo-fitmix", &crc, 4, 12, &fitmixm, 1000000);
        scheme_grandmix(&sch[(*nsch)++], "crc-0x1f9-grandmix", &crc, 4, 12, &fitsm, 1000000);
        scheme_2pass(&sch[(*nsch)++], "crc-0x1f9-grand2pass", &crc, 4, 12, &fitsm, 1000000);
        *max_n = 24; *kmax = 16;
    } else if(!strcmp(group, "g2")){
        code_t bch, crc, rlc, ebch;
        code_cyclic(&bch, "bch-m8t2", 0x1cbe3ULL, 16, 32);
        code_cyclic(&crc, "crc-0x109b1", 0x109b1ULL, 16, 32);
        if(!code_rlc(&rlc, "rlc32", 32, 16, 0xC0FFEEULL)){ fprintf(stderr, "rlc fail\n"); exit(1); }
        uint64_t ge = 0x1cbe3ULL ^ (0x1cbe3ULL << 1); /* g(x)*(x+1) */
        code_cyclic(&ebch, "ebch-m8t2", ge, 17, 33);
        scheme_bm(&sch[(*nsch)++], "bch-m8t2-bm", 0x0004, 2, 32);
        scheme_grand(&sch[(*nsch)++], "bch-m8t2-grand", &bch, 4);
        scheme_grand(&sch[(*nsch)++], "crc-0x109b1-grand", &crc, 4);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x109b1-grandmo", &crc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "rlc-grandmo", &rlc, 4, 12, &lm, 1000000);
        scheme_grand(&sch[(*nsch)++], "ebch-m8t2-grand", &ebch, 4);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x109b1-grandmo-fix8", &crc, 4, 12, &fix8, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x109b1-grandmo-fit", &crc, 4, 12, &fitm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x109b1-grandmo-fitscaled", &crc, 4, 12, &fitsm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x109b1-grandmo-fitmix", &crc, 4, 12, &fitmixm, 1000000);
        scheme_grandmix(&sch[(*nsch)++], "crc-0x109b1-grandmix", &crc, 4, 12, &fitsm, 1000000);
        scheme_2pass(&sch[(*nsch)++], "crc-0x109b1-grand2pass", &crc, 4, 12, &fitsm, 1000000);
        *max_n = 33; *kmax = 16;
    } else if(!strcmp(group, "g3")){
        code_t bch;
        code_cyclic(&bch, "bch-m7t2", 0x68edULL, 14, 30);
        scheme_bm(&sch[(*nsch)++], "bch-m7t2-bm", 0x0002, 2, 30);
        scheme_grand(&sch[(*nsch)++], "bch-m7t2-grand", &bch, 4);
        *max_n = 30; *kmax = 16;
    } else if(!strcmp(group, "g4")){
        code_t bch, crc, rlc;
        code_cyclic(&bch, "bch-m8t2", 0x1cbe3ULL, 16, 64);
        code_cyclic(&crc, "crc-0x14669", 0x14669ULL, 16, 64);
        if(!code_rlc(&rlc, "rlc64", 64, 16, 0xDEADBEEFULL)){ fprintf(stderr, "rlc fail\n"); exit(1); }
        scheme_bm(&sch[(*nsch)++], "bch-m8t2-bm", 0x0004, 6, 64);
        scheme_grand(&sch[(*nsch)++], "bch-m8t2-grand", &bch, 4);
        scheme_grand(&sch[(*nsch)++], "crc-0x14669-grand", &crc, 4);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x14669-grandmo", &crc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "rlc-grandmo", &rlc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x14669-grandmo-fix8", &crc, 4, 12, &fix8, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x14669-grandmo-fit", &crc, 4, 12, &fitm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x14669-grandmo-fitscaled", &crc, 4, 12, &fitsm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x14669-grandmo-fitmix", &crc, 4, 12, &fitmixm, 1000000);
        scheme_grandmix(&sch[(*nsch)++], "crc-0x14669-grandmix", &crc, 4, 12, &fitsm, 1000000);
        scheme_2pass(&sch[(*nsch)++], "crc-0x14669-grand2pass", &crc, 4, 12, &fitsm, 1000000);
        *max_n = 64; *kmax = 48;
    } else if(!strcmp(group, "g5")){
        code_t crc, rlc;
        code_cyclic(&crc, "crc-0x1343", 0x1343ULL, 12, 24);
        if(!code_rlc(&rlc, "rlc24", 24, 12, 0xF00DULL)){ fprintf(stderr, "rlc fail\n"); exit(1); }
        scheme_grand(&sch[(*nsch)++], "crc-0x1343-grand", &crc, 4);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1343-grandmo", &crc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "rlc-grandmo", &rlc, 4, 12, &lm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1343-grandmo-fix8", &crc, 4, 12, &fix8, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1343-grandmo-fit", &crc, 4, 12, &fitm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1343-grandmo-fitscaled", &crc, 4, 12, &fitsm, 1000000);
        scheme_grandmo(&sch[(*nsch)++], "crc-0x1343-grandmo-fitmix", &crc, 4, 12, &fitmixm, 1000000);
        scheme_grandmix(&sch[(*nsch)++], "crc-0x1343-grandmix", &crc, 4, 12, &fitsm, 1000000);
        scheme_2pass(&sch[(*nsch)++], "crc-0x1343-grand2pass", &crc, 4, 12, &fitsm, 1000000);
        *max_n = 24; *kmax = 12;
    } else { fprintf(stderr, "unknown group %s\n", group); exit(1); }
}

/* ---------------- syndev: can the syndrome tell burst from iid? ------
 * For each group/model pair: draw half the trials from iid scat and half
 * from a burst channel at the SAME BER, label = burst?, feature =
 * popcount(syndrome of the error). Reports AUC of syndrome weight as a
 * burstiness classifier (Mann-Whitney with tie-averaged ranks), mean
 * syndrome weight per class, and P(burst | syndrome weight).
 * If AUC ~= 0.5, no hard pre-decode model selection from the syndrome
 * is possible and the mixture / two-pass decoders are the way. */
typedef struct { int feat, label; } fl_t;
static int cmp_fl(const void *a, const void *b){
    int x = ((const fl_t*)a)->feat, y = ((const fl_t*)b)->feat;
    return (x > y) - (x < y);
}
static int cmd_syndev(int argc, char **argv){
    const char *want_g = (argc > 0) ? argv[0] : "all";
    long trials = (argc > 1) ? atol(argv[1]) : 20000;
    const char *groups[] = {"g2", "g4"};
    double bers[] = {0.01, 0.03};
    code_t codes[2];
    code_cyclic(&codes[0], "crc-0x109b1", 0x109b1ULL, 16, 32);
    code_cyclic(&codes[1], "crc-0x14669", 0x14669ULL, 16, 64);
    for(int gi = 0; gi < 2; gi++){
        if(strcmp(want_g, "all") && strcmp(want_g, groups[gi])) continue;
        const code_t *c = &codes[gi];
        for(int bi = 0; bi < 2; bi++){
            double ber = bers[bi];
            chan_t chb = chan_burst(8, ber, 0.0, 0.95);
            fl_t *fl = malloc(trials * sizeof *fl);
            long half = trials / 2;
            rng_seed(0x5EEDULL + gi * 100 + bi);
            for(long t = 0; t < trials; t++){
                chan_t ch; ch.kind = 0; ch.p = ber;
                int label = 0;
                if(t >= half){ ch = chb; label = 1; }
                uint64_t e = chan_draw(&ch, c->n);
                fl[t].feat = popcnt64(code_syn(c, e));
                fl[t].label = label;
            }
            /* AUC by Mann-Whitney with tie-averaged ranks */
            qsort(fl, trials, sizeof *fl, cmp_fl);
            double rank_sum = 0; long npos = half, nneg = trials - half;
            long i = 0;
            double mean_pos = 0, mean_neg = 0;
            for(long t = 0; t < trials; t++){
                if(fl[t].label) mean_pos += fl[t].feat; else mean_neg += fl[t].feat;
            }
            while(i < trials){
                long j = i;
                while(j < trials && fl[j].feat == fl[i].feat) j++;
                double avg_rank = (double)(i + 1 + j) / 2.0; /* 1-based */
                for(long k = i; k < j; k++)
                    if(fl[k].label) rank_sum += avg_rank;
                i = j;
            }
            double auc = (rank_sum - (double)npos * (npos + 1) / 2.0) / ((double)npos * nneg);
            /* conditional AUC: only damaged blocks (syndrome != 0) */
            long nsub = 0, npos_sub = 0;
            for(long t = 0; t < trials; t++)
                if(fl[t].feat > 0){ nsub++; if(fl[t].label) npos_sub++; }
            long nneg_sub = nsub - npos_sub;
            double rank_sub = 0; long idx = 0, i2 = 0;
            while(i2 < trials){
                if(fl[i2].feat == 0){ i2++; continue; }
                long j2 = i2;
                while(j2 < trials && fl[j2].feat == fl[i2].feat) j2++;
                long cnt = 0, cpos = 0;
                for(long k = i2; k < j2; k++)
                    if(fl[k].feat > 0){ cnt++; if(fl[k].label) cpos++; }
                double avg = (double)(idx + 1 + idx + cnt) / 2.0;
                rank_sub += cpos * avg;
                idx += cnt; i2 = j2;
            }
            double auc_sub = (nsub > 0 && npos_sub > 0 && nneg_sub > 0)
                ? (rank_sub - (double)npos_sub * (npos_sub + 1) / 2.0) / ((double)npos_sub * nneg_sub) : -1.0;
            printf("SYNDEV-COND group=%s ber=%.2f n=%d damaged=%ld (burst %ld, %.3f of burst trials; iid %.3f) auc_cond=%.4f\n",
                groups[gi], ber, c->n, nsub, npos_sub,
                (double)npos_sub / (double)half, (double)nneg_sub / (double)(trials - half), auc_sub);
            printf("SYNDEV group=%s ber=%.2f n=%d trials=%ld auc=%.4f mean_syn_burst=%.2f mean_syn_iid=%.2f\n",
                groups[gi], ber, c->n, trials, auc, mean_pos / npos, mean_neg / nneg);
            /* P(burst | syndrome weight) table */
            int maxw = 0;
            for(long t = 0; t < trials; t++) if(fl[t].feat > maxw) maxw = fl[t].feat;
            printf("SYNDEV group=%s ber=%.2f P(burst|synw):", groups[gi], ber);
            for(int w = 0; w <= maxw && w <= 16; w++){
                long tot = 0, pos = 0;
                for(long t = 0; t < trials; t++)
                    if(fl[t].feat == w){ tot++; if(fl[t].label) pos++; }
                if(tot >= 20) printf(" w%d=%.2f(n=%ld)", w, (double)pos / tot, tot);
            }
            printf("\n");
            fflush(stdout);
            free(fl);
        }
    }
    return 0;
}

static int cmd_matrix(int argc, char **argv){
    /* usage: matrix [group] [model] [trials] -- group=model=all runs all */
    const char *groups[] = {"g1", "g2", "g3", "g4", "g5", "blob"};
    long trials = 10000;
    const char *want_g = (argc > 0) ? argv[0] : "all";
    const char *want_m = (argc > 1) ? argv[1] : "all";
    if(argc > 2) trials = atol(argv[2]);
    model_t models[16]; int nmod = all_models(models);
    printf("# p3 matrix: guess budget 1M, GRAND W=4, GRAND-MO bursts<=12 + W<=4; new: grandmo-fix8/fit/fitscaled/fitmix, grandmix (w=0.5, iid p=0.01), grand2pass\n");
    printf("# trials=%ld per group-model; same (msg,error) stream per scheme\n", trials);
    for(int gi = 0; gi < 6; gi++){
        if(strcmp(want_g, "all") && strcmp(want_g, groups[gi])) continue;
        for(int mi = 0; mi < nmod; mi++){
            if(strcmp(want_m, "all") && strcmp(want_m, models[mi].name)) continue;
            uint64_t seed = 0x12345ULL + (uint64_t)gi * 1000 + (uint64_t)mi * 17;
            if(!strcmp(groups[gi], "blob")){
                run_blob(&models[mi], trials / 2, seed);
                continue;
            }
            scheme_t sch[16]; int nsch, max_n, kmax;
            build_group(groups[gi], &models[mi], sch, &nsch, &max_n, &kmax);
            run_group_model(groups[gi], &models[mi], sch, nsch, max_n, kmax, trials, seed);
            for(int i = 0; i < nsch; i++){ free(sch[i].gl.pat); free(sch[i].gl.syn); free(sch[i].gl2.pat); free(sch[i].gl2.syn); }
        }
    }
    return 0;
}

static int cmd_dmin(int argc, char **argv){
    /* dmin g=0x109b1 r=16 n=32 */
    uint64_t g = 0; int r = 0, n = 0;
    for(int i = 0; i < argc; i++){
        if(!strncmp(argv[i], "g=", 2)) g = strtoull(argv[i] + 2, NULL, 0);
        if(!strncmp(argv[i], "r=", 2)) r = atoi(argv[i] + 2);
        if(!strncmp(argv[i], "n=", 2)) n = atoi(argv[i] + 2);
    }
    if(!g || !r || !n || n - r > 24){ fprintf(stderr, "usage: dmin g=0x.. r=.. n=.. (k<=24)\n"); return 1; }
    code_t c; code_cyclic(&c, "cmd", g, r, n);
    uint64_t ad; int d = dmin_exact(&c, &ad);
    printf("DMIN g=0x%llx r=%d n=%d k=%d dmin=%d admin=%llu\n",
        (unsigned long long)g, r, n, n - r, d, (unsigned long long)ad);
    return 0;
}

int main(int argc, char **argv){
    if(argc < 2){
        fprintf(stderr, "usage: p3 selftest | dmin g=.. r=.. n=.. | matrix [group] [model] [trials] | syndev [group] [trials]\n");
        return 1;
    }
    if(!strcmp(argv[1], "selftest")) return cmd_selftest();
    if(!strcmp(argv[1], "dmin")) return cmd_dmin(argc - 2, argv + 2);
    if(!strcmp(argv[1], "matrix")) return cmd_matrix(argc - 2, argv + 2);
    if(!strcmp(argv[1], "syndev")) return cmd_syndev(argc - 2, argv + 2);
    fprintf(stderr, "unknown subcommand %s\n", argv[1]);
    return 1;
}
