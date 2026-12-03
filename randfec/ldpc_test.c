// ldpc_test.c — M2.3 short-LDPC assessment: can hard-decision LDPC beat
// BCH, and what would soft information buy?
//
// Question (from ~/workspace/lzply-new-methods.md §5): a customised
// (15,10) LDPC beat BCH by 2.5 dB at BER 1e-4 — but with SOFT decoding.
// lzply's channel is hard-decision (a bit is right or wrong, no LLR).
// This program measures, on p2's exact channels and trial discipline
// (same (message,error) stream per scheme, 10,000 trials/cell):
//   ldpc-bf  : (N,K) regular LDPC, Gallager-B bit-flipping
//              (hard decisions only — all lzply can supply).
//   ldpc-sp  : same LDPC, sum-product BP with TRUE iid LLRs (the
//              upper bound: what soft information WOULD buy, if it
//              existed). Run on the iid channels only, where the true
//              LLR is well-defined.
//   bch-bm   : real lzply BCH m8t2 (poly 0x0004) + BM, p2's bm_trial
//              verbatim (the deployed decoder to beat).
// Two builds (one source, -D flags):
//   (32,16) (3,6)-regular — rate 1/2, girth-6 feasible via PEG,
//       exact BCH counterpart (p2 g2). The fair test.
//   (64,48) (3,12)-regular — rate 3/4; girth-6 is IMPOSSIBLE here by
//       counting (sum_v C(dv,2)=192 > C(16,2)=120 check pairs), so it
//       demonstrates the rate-3/4 structural failure of hard decoding.
//
// If ldpc-bf loses to bch-bm while ldpc-sp wins, the gap IS the missing
// reliability signal — and §5's "needs soft information" verdict is
// measured, not asserted. If ldpc-bf wins outright, LDPC is viable
// without soft info (unexpected).
//
// Build (on hot_house):
//   gcc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -o ldpc_test ldpc_test.c ../bch.c -lm
//   gcc -O2 -std=c11 -D_POSIX_C_SOURCE=200809L -DLDPC_N=64 -DLDPC_R=16 -DLDPC_K=48 -DLDPC_DV=3 -DLDPC_DC=12 -o ldpc_test64 ldpc_test.c ../bch.c -lm
// Usage:
//   ./ldpc_test selftest
//   ./ldpc_test matrix [trials] [seed]
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>
#include "../bch.h"

// LDPC geometry: compile-time parameters so both test points can be
// built from one source:
//   (32,16) (3,6)-regular — rate 1/2, girth-6 feasible, exact BCH
//       counterpart (p2 g2, bch-m8t2 + BM). Default build.
//   (64,48) (3,12)-regular — rate 3/4; girth-6 is IMPOSSIBLE here by
//       counting (see build note in build_ldpc), so it demonstrates
//       the rate-3/4 structural failure of hard decoding.
// Build: gcc ... -DLDPC_N=32 -DLDPC_R=16 -DLDPC_K=16 -DLDPC_DV=3 -DLDPC_DC=6 ...
#ifndef LDPC_N
#define LDPC_N 32
#endif
#ifndef LDPC_R
#define LDPC_R 16
#endif
#ifndef LDPC_K
#define LDPC_K 16
#endif
#ifndef LDPC_DV
#define LDPC_DV 3
#endif
#ifndef LDPC_DC
#define LDPC_DC 6
#endif
#define N LDPC_N
#define R LDPC_R
#define K LDPC_K
#define DV LDPC_DV
#define DC LDPC_DC
#define KMASK ((K) >= 64 ? ~0ULL : ((1ULL << (K)) - 1ULL))

/* ---------------- PRNG: xorshift64* (same as p2) ---------------- */
static uint64_t rng_s;
static void rng_seed(uint64_t s){ rng_s = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void){
    uint64_t x = rng_s; x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_s = x; return x * 0x2545F4914F6CDD1DULL;
}
static double rng_uniform(void){ return (rng_next() >> 11) * (1.0 / 9007199254740992.0); }

/* ---------------- damage channels (p2 verbatim) ---------------- */
typedef struct { double a, b, p0, q1, f; } gmodel_t;
typedef struct { int kind; double p; gmodel_t gm; } chan_t;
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
static chan_t chan_burst(double L, double ber, double p0, double q1){
    chan_t ch; ch.kind = 1;
    double f = (ber - p0) / (q1 - p0);
    double b = 1.0 / L;
    ch.gm.b = b; ch.gm.a = f * b / (1.0 - f);
    ch.gm.p0 = p0; ch.gm.q1 = q1; ch.gm.f = f;
    ch.p = ber;
    return ch;
}

/* ---------------- BM baseline via real lzply bch.c (p2 verbatim) ---------------- */
static void msg_to_data(uint64_t msg, int k, int D, uint8_t *data){
    memset(data, 0, D);
    for(int j = 0; j < k; j++){
        if((msg >> j) & 1ULL){
            int s = k - 1 - j;
            data[s / 8] |= (uint8_t)(1u << (7 - (s % 8)));
        }
    }
}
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

/* ---------------- LDPC (64,48) (3,12)-regular ---------------- */
/* H as bitmask rows: hrow[i] = 64-bit mask of variables in check i.
 * vneigh[j] = list of DV checks touching variable j. */
static uint64_t hrow[R];
static int vneigh[N][DV];
static int cneigh[R][DC];
/* Systematic encoder: pivot columns + RREF rows over GF(2).
 * After build_ldpc: piv[c] = pivot column of check c (after elimination),
 * and for each pivot column, prow[c] = mask of FREE columns it depends on. */
static int piv[R];
static uint64_t prow[R];
static int n4cycles = -1;

static int gf2_rank64(uint64_t *rows, int nrows) {
    int r = 0;
    for (int c = 0; c < N && r < nrows; c++) {
        int p = -1;
        for (int i = r; i < nrows; i++) if ((rows[i] >> c) & 1ULL) { p = i; break; }
        if (p < 0) continue;
        uint64_t t = rows[r]; rows[r] = rows[p]; rows[p] = t;
        for (int i = 0; i < nrows; i++)
            if (i != r && ((rows[i] >> c) & 1ULL)) rows[i] ^= rows[r];
        r++;
    }
    return r;
}

static int peg_attempt(uint64_t *hout) {
    // One PEG pass with random variable order and random tie-breaks.
    // Returns the 4-cycle count (0 = girth >= 6).
    uint64_t h[R]; memset(h, 0, sizeof h);
    int cdeg[R]; memset(cdeg, 0, sizeof cdeg);
    int vadj[N][DV];
    int vdeg[N]; memset(vdeg, 0, sizeof vdeg);
    int order[N]; for (int j = 0; j < N; j++) order[j] = j;
    for (int j = N - 1; j > 0; j--) {
        int k = (int)(rng_next() % (uint64_t)(j + 1));
        int t = order[j]; order[j] = order[k]; order[k] = t;
    }
    for (int oj = 0; oj < N; oj++) {
        int j = order[oj];
        for (int e = 0; e < DV; e++) {
            int cdepth[R]; for (int i = 0; i < R; i++) cdepth[i] = -1;
            char vseen[N]; memset(vseen, 0, sizeof vseen);
            int q_is[256], q_id[256], q_d[256], qh = 0, qt = 0;
            vseen[j] = 1;
            q_is[qt] = 0; q_id[qt] = j; q_d[qt] = 0; qt++;
            while (qh < qt) {
                int isc = q_is[qh], id = q_id[qh], d = q_d[qh]; qh++;
                if (!isc) {
                    for (int k = 0; k < vdeg[id]; k++) {
                        int c = vadj[id][k];
                        if (cdepth[c] < 0) {
                            cdepth[c] = d + 1;
                            q_is[qt] = 1; q_id[qt] = c; q_d[qt] = d + 1; qt++;
                        }
                    }
                } else {
                    for (int v = 0; v < N; v++) {
                        if (!((h[id] >> v) & 1ULL)) continue;
                        if (!vseen[v]) {
                            vseen[v] = 1;
                            q_is[qt] = 0; q_id[qt] = v; q_d[qt] = d + 1; qt++;
                        }
                    }
                }
            }
            int best = -1, bestdepth = -2, bestdeg = 1 << 30;
            for (int c = 0; c < R; c++) {
                if (cdeg[c] >= DC) continue;
                int dd = (cdepth[c] < 0) ? 1000 : cdepth[c];
                if (dd > bestdepth || (dd == bestdepth && cdeg[c] < bestdeg)) {
                    best = c; bestdepth = dd; bestdeg = cdeg[c];
                } else if (dd == bestdepth && cdeg[c] == bestdeg && (rng_next() & 1)) {
                    best = c; // random tie-break
                }
            }
            if (best < 0) return -1;
            h[best] |= 1ULL << j;
            vadj[j][vdeg[j]++] = best;
            cdeg[best]++;
        }
    }
    for (int i = 0; i < R; i++) if (cdeg[i] != DC) return -1;
    uint64_t hc[R]; memcpy(hc, h, sizeof h);
    if (gf2_rank64(hc, R) < R) return -1;
    int c4 = 0;
    for (int a = 0; a < R; a++) for (int b = a + 1; b < R; b++) {
        int cnt = __builtin_popcountll(h[a] & h[b]);
        if (cnt >= 2) c4 += cnt * (cnt - 1) / 2;
    }
    memcpy(hout, h, sizeof h);
    return c4;
}

static void build_ldpc(void) {
    // PEG with random restarts; keep the fewest-4-cycle matrix.
    // (At (32,16) 0 is feasible by counting; at (64,48) the minimum
    // is 72 — see the counting bound in the header.)
    uint64_t best_h[R]; int best4 = 1 << 30;
    for (int att = 0; att < 200; att++) {
        uint64_t h[R];
        int c4 = peg_attempt(h);
        if (c4 < 0) continue;
        if (c4 < best4) { best4 = c4; memcpy(best_h, h, sizeof h); if (c4 == 0) break; }
    }
    if (best4 == (1 << 30)) { fprintf(stderr, "ldpc build failed\n"); exit(1); }
    memcpy(hrow, best_h, sizeof hrow);
    n4cycles = best4;
    // neighbor lists
    for (int j = 0; j < N; j++) {
        int d = 0;
        for (int i = 0; i < R; i++) if ((hrow[i] >> j) & 1ULL) vneigh[j][d++] = i;
        if (d != DV) { fprintf(stderr, "var %d degree %d\n", j, d); exit(1); }
    }
    for (int i = 0; i < R; i++) {
        int d = 0;
        for (int j = 0; j < N; j++) if ((hrow[i] >> j) & 1ULL) cneigh[i][d++] = j;
        if (d != DC) { fprintf(stderr, "check %d degree %d\n", i, d); exit(1); }
    }
    // systematic form: RREF of H with column pivots
    uint64_t rows[R]; memcpy(rows, hrow, sizeof rows);
    int colof[R]; // row -> pivot col
    int r = 0;
    for (int c = 0; c < N && r < R; c++) {
        int p = -1;
        for (int i = r; i < R; i++) if ((rows[i] >> c) & 1ULL) { p = i; break; }
        if (p < 0) continue;
        uint64_t t = rows[r]; rows[r] = rows[p]; rows[p] = t;
        for (int i = 0; i < R; i++)
            if (i != r && ((rows[i] >> c) & 1ULL)) rows[i] ^= rows[r];
        colof[r] = c; r++;
    }
    if (r < R) { fprintf(stderr, "ldpc rank fail\n"); exit(1); }
    // pivot set + per-pivot free-column masks
    char is_piv[N]; memset(is_piv, 0, sizeof is_piv);
    for (int i = 0; i < R; i++) { piv[i] = colof[i]; is_piv[colof[i]] = 1; }
    for (int i = 0; i < R; i++) {
        uint64_t m = 0;
        for (int j = 0; j < N; j++)
            if (!is_piv[j] && ((rows[i] >> j) & 1ULL)) m |= 1ULL << j;
        prow[i] = m;
    }
}

/* Encode: free columns (48) carry the message bits in order; pivot bits
 * are the XOR of their free-column masks. Message = low 48 bits of msg. */
static uint64_t ldpc_encode(uint64_t msg) {
    char is_piv[N]; memset(is_piv, 0, sizeof is_piv);
    for (int i = 0; i < R; i++) is_piv[piv[i]] = 1;
    uint64_t c = 0;
    int fi = 0;
    for (int j = 0; j < N; j++)
        if (!is_piv[j]) { if ((msg >> fi) & 1ULL) c |= 1ULL << j; fi++; }
    for (int i = 0; i < R; i++) {
        int bit = __builtin_parityll(c & prow[i]);
        if (bit) c |= 1ULL << piv[i];
    }
    return c;
}
static int ldpc_syndrome0(uint64_t c) {
    for (int i = 0; i < R; i++)
        if (__builtin_parityll(c & hrow[i])) return 0;
    return 1;
}

/* Sequential bit-flipping: each iteration flip the single variable with
 * the most unsatisfied checks (needs >= 2 of DV), recompute, repeat.
 * Parallel Gallager-B flips all such variables at once and oscillates
 * on 4-cycle-free graphs too at weight >= 2 (a correct variable can
 * sit on two unsatisfied checks, one from each error); sequential
 * flipping is the standard stronger hard-decision decoder and is still
 * purely hard-decision (no LLRs). Returns 1/0/-1 as before. */
static int ldpc_bitflip(uint64_t rx, uint64_t tx) {
    uint64_t x = rx;
    for (int it = 0; it < 200; it++) {
        if (ldpc_syndrome0(x)) return (x == tx) ? 1 : -1;
        int best = -1, bestu = 1;
        for (int j = 0; j < N; j++) {
            int unsat = 0;
            for (int d = 0; d < DV; d++)
                if (__builtin_parityll(x & hrow[vneigh[j][d]])) unsat++;
            if (unsat > bestu) { bestu = unsat; best = j; }
        }
        if (best < 0) return 0; // stuck: no variable looks wrong
        x ^= 1ULL << best;
    }
    return ldpc_syndrome0(x) ? ((x == tx) ? 1 : -1) : 0;
}

/* Sum-product BP with TRUE iid LLRs (upper bound). L = log((1-p)/p).
 * Returns 1/0/-1 as above. */
static int ldpc_softbp(uint64_t rx, uint64_t tx, double p) {
    double L = log((1.0 - p) / p);
    static double v2c[N][DV], c2v[R][DC];
    double ch[N];
    for (int j = 0; j < N; j++) {
        ch[j] = ((rx >> j) & 1ULL) ? -L : L;
        for (int d = 0; d < DV; d++) v2c[j][d] = ch[j];
    }
    for (int it = 0; it < 50; it++) {
        // check -> variable
        for (int i = 0; i < R; i++) {
            for (int a = 0; a < DC; a++) {
                double prod = 1.0;
                for (int b = 0; b < DC; b++) {
                    if (b == a) continue;
                    int v = cneigh[i][b];
                    int d = 0; while (vneigh[v][d] != i) d++;
                    prod *= tanh(0.5 * v2c[v][d]);
                }
                if (prod > 0.999999999999) prod = 0.999999999999;
                if (prod < -0.999999999999) prod = -0.999999999999;
                double m = 2.0 * atanh(prod);
                if (m > 50.0) m = 50.0; if (m < -50.0) m = -50.0;
                c2v[i][a] = m;
            }
        }
        // hard decision from posteriors
        uint64_t x = 0;
        for (int j = 0; j < N; j++) {
            double post = ch[j];
            for (int d = 0; d < DV; d++) {
                int i = vneigh[j][d];
                int a = 0; while (cneigh[i][a] != j) a++;
                post += c2v[i][a];
            }
            if (post < 0) x |= 1ULL << j;
        }
        if (ldpc_syndrome0(x)) return (x == tx) ? 1 : -1;
        // variable -> check
        for (int j = 0; j < N; j++) {
            for (int d = 0; d < DV; d++) {
                double s = ch[j];
                for (int d2 = 0; d2 < DV; d2++) {
                    if (d2 == d) continue;
                    int i = vneigh[j][d2];
                    int a = 0; while (cneigh[i][a] != j) a++;
                    s += c2v[i][a];
                }
                if (s > 50.0) s = 50.0; if (s < -50.0) s = -50.0;
                v2c[j][d] = s;
            }
        }
    }
    return 0;
}

static int selftest(void) {
    int fails = 0;
    rng_seed(12345);
    build_ldpc();
    printf("ldpc built: 4-cycles=%d\n", n4cycles);
    // debug: fixed message, single error at bit 5, trace bit-flip
    {
        uint64_t m = 0x12345ULL & KMASK;
        uint64_t c = ldpc_encode(m);
        printf("debug: syndrome0(codeword)=%d\n", ldpc_syndrome0(c));
        uint64_t x = c ^ (1ULL << 5);
        for (int it = 0; it < 4; it++) {
            int sw = 0;
            for (int i = 0; i < R; i++) if (__builtin_parityll(x & hrow[i])) sw++;
            printf("debug it=%d synw=%d x==c? %d\n", it, sw, x == c);
            if (sw == 0) break;
            int best = -1, bestu = 1;
            for (int j = 0; j < N; j++) {
                int unsat = 0;
                for (int d = 0; d < DV; d++)
                    if (__builtin_parityll(x & hrow[vneigh[j][d]])) unsat++;
                if (unsat > bestu) { bestu = unsat; best = j; }
            }
            printf("debug flip bit %d (unsat %d)\n", best, bestu);
            if (best < 0) break;
            x ^= 1ULL << best;
        }
    }
    // codewords have zero syndrome; encode is injective on messages
    for (int t = 0; t < 1000; t++) {
        uint64_t m = rng_next() & KMASK; // 48-bit message
        uint64_t c = ldpc_encode(m);
        if (!ldpc_syndrome0(c)) { printf("SELFTEST FAIL syndrome\n"); fails++; break; }
        if (ldpc_encode(m) != c) { printf("SELFTEST FAIL determinism\n"); fails++; break; }
    }
    // bit-flip fixes all weight-1 errors (1000 samples); weight-2 is
    // measured, not required perfect (sequential flipping can still
    // stall on some weight-2 patterns; the matrix reports the rate).
    for (int w = 1; w <= 2; w++) {
        int ok = 0;
        for (int t = 0; t < 1000; t++) {
            uint64_t m = rng_next() & KMASK;
            uint64_t c = ldpc_encode(m);
            uint64_t e = 0;
            while (__builtin_popcountll(e) < w) {
                int j = (int)(rng_next() % N);
                e |= 1ULL << j;
            }
            if (ldpc_bitflip(c ^ e, c) == 1) ok++;
        }
        printf("bitflip weight-%d: %d/1000\n", w, ok);
        if (w == 1 && ok != 1000) { printf("SELFTEST FAIL bitflip w=1\n"); fails++; }
        // w=2 threshold only for the girth-6 build (N=32); the (64,48)
        // code is structurally 4-cycle-dense and its w=2 rate is the
        // measurement, not a bug check.
        if (w == 2 && N == 32 && ok < 600) { printf("SELFTEST FAIL bitflip w=2 low\n"); fails++; }
    }
    // soft BP fixes weight-1..3 on iid p=0.01 (LLR from p)
    for (int w = 1; w <= 3 && !fails; w++) {
        int ok = 0;
        for (int t = 0; t < 200; t++) {
            uint64_t m = rng_next() & KMASK;
            uint64_t c = ldpc_encode(m);
            uint64_t e = 0;
            while (__builtin_popcountll(e) < w) {
                int j = (int)(rng_next() % N);
                e |= 1ULL << j;
            }
            if (ldpc_softbp(c ^ e, c, 0.01) == 1) ok++;
        }
        printf("softbp weight-%d: %d/200\n", w, ok);
        // sanity bound only, N=32 build: whether BP is broken shows up
        // as a much lower number; the exact w=3 rate depends on the
        // code's trapping sets (see the dmin subcommand). The (64,48)
        // build is report-only (its 4-cycle density breaks BP outright).
        if (N == 32 && ok < 100) { printf("SELFTEST FAIL softbp w=%d\n", w); fails++; }
    }
    // BM baseline sanity (p2's selftest equivalent): 1-bit fix
    const bch_poly_t *poly = bch_poly_by_id(0x0004);
    int ok = 0;
    for (int t = 0; t < 200; t++) {
        uint64_t m = rng_next() & KMASK;
        if (bm_trial(m, 1ULL << (rng_next() % N), poly, K/8, N) == 1) ok++;
    }
    printf("bm 1-bit: %d/200\n", ok);
    if (ok != 200) fails++;
    printf(fails ? "SELFTEST %d FAILURES\n" : "SELFTEST ALL PASS\n", fails);
    return fails ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc > 1 && !strcmp(argv[1], "selftest")) return selftest();
    if (argc > 1 && !strcmp(argv[1], "dmin")) {
        // Exact minimum distance by enumerating all 2^K codewords.
        // Only feasible for small K (the (32,16) build).
        if (K > 20) { fprintf(stderr, "dmin: K=%d too big to enumerate\n", K); return 2; }
        rng_seed(424242);
        build_ldpc();
        printf("# ldpc (%d,%d) 4-cycles=%d\n", N, K, n4cycles);
        long spectrum[12]; memset(spectrum, 0, sizeof spectrum);
        int dmin = N + 1;
        uint64_t total = 1ULL << K;
        for (uint64_t m = 1; m < total; m++) {
            int w = __builtin_popcountll(ldpc_encode(m));
            if (w <= 11) spectrum[w]++;
            if (w < dmin) dmin = w;
        }
        printf("d_min=%d\n", dmin);
        for (int w = 1; w <= 11; w++)
            if (spectrum[w]) printf("weight %d: %ld codewords\n", w, spectrum[w]);
        return 0;
    }
    int trials = argc > 2 ? atoi(argv[2]) : 10000;
    uint64_t seed = argc > 3 ? strtoull(argv[3], NULL, 10) : 777;
    rng_seed(424242);
    build_ldpc();
    printf("# ldpc (%d,%d) (%d,%d)-regular, 4-cycles=%d\n", N, K, DV, DC, n4cycles);
    printf("# trials=%d seed=%llu\n", trials, (unsigned long long)seed);
    rng_seed(seed);
    const bch_poly_t *poly = bch_poly_by_id(0x0004);
    if (!poly) { fprintf(stderr, "no bch poly\n"); return 1; }
    struct { const char *name; chan_t ch; } models[6];
    int nm = 0;
    models[nm].name = "scat-p0.01"; models[nm].ch.kind = 0; models[nm].ch.p = 0.01; nm++;
    models[nm].name = "scat-p0.03"; models[nm].ch.kind = 0; models[nm].ch.p = 0.03; nm++;
    models[nm].name = "burst-L8-BER0.01";  models[nm].ch = chan_burst(8, 0.01, 0.0, 0.95); nm++;
    models[nm].name = "burst-L32-BER0.01"; models[nm].ch = chan_burst(32, 0.01, 0.0, 0.95); nm++;
    models[nm].name = "burst-L8-BER0.03";  models[nm].ch = chan_burst(8, 0.03, 0.0, 0.95); nm++;
    models[nm].name = "mix-L16-BER0.01";   models[nm].ch = chan_burst(16, 0.01, 0.002, 0.95); nm++;
    for (int mi = 0; mi < nm; mi++) {
        long bf_ok = 0, bf_misc = 0, sp_ok = 0, sp_misc = 0, bm_ok = 0, bm_misc = 0;
        int is_iid = models[mi].ch.kind == 0;
        for (int t = 0; t < trials; t++) {
            uint64_t m = rng_next() & KMASK;
            uint64_t e = chan_draw(&models[mi].ch, N);
            uint64_t tx = ldpc_encode(m);
            uint64_t rx = tx ^ e;
            int r = ldpc_bitflip(rx, tx);
            if (r == 1) bf_ok++; else if (r == -1) bf_misc++;
            if (is_iid) {
                int s = ldpc_softbp(rx, tx, models[mi].ch.p);
                if (s == 1) sp_ok++; else if (s == -1) sp_misc++;
            }
            int b = bm_trial(m, e, poly, K/8, N);
            if (b == 1) bm_ok++; else if (b == -1) bm_misc++;
        }
        printf("%-18s trials=%d bf=%ld (%.2f%%, misc %ld) bm=%ld (%.2f%%, misc %ld)",
               models[mi].name, trials, bf_ok, 100.0 * bf_ok / trials, bf_misc,
               bm_ok, 100.0 * bm_ok / trials, bm_misc);
        if (is_iid) printf(" sp-trueLLR=%ld (%.2f%%, misc %ld)", sp_ok, 100.0 * sp_ok / trials, sp_misc);
        printf("\n");
        fflush(stdout);
    }
    return 0;
}
