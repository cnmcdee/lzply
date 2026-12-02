/* randfec.c - search for random equations with FEC-like properties.
 *
 * Branch experiments/randfec (from lzply main b27b345). Research only:
 * nothing here touches lzply core; integration is a separate step.
 *
 * Operational definition of "FEC-like", all measured by this program:
 *   n,k,r   : codeword bits, data bits, parity bits (n = k + r <= 64)
 *   d_min   : minimum Hamming distance between distinct codewords.
 *             Linear codes: min weight of a nonzero codeword (exact by
 *             Gray-code enumeration for k <= 20, sampled + greedy for
 *             larger k, labelled as an upper bound). Nonlinear codes:
 *             exact pairwise min distance (k <= 10 only).
 *   t       : floor((d_min-1)/2), random-error correction radius.
 *   b_max   : longest burst length such that every burst pattern of
 *             that length has a distinct nonzero syndrome (linear
 *             codes); for nonlinear codes, longest burst length that
 *             brute-force nearest-codeword decoding always fixes.
 *   A_dmin  : number of minimum-weight codewords (tie-breaker).
 *   MB/s    : encode throughput (1 MiB, same loop for every family).
 *
 * Families:
 *   cyclic  : random generator polynomial g(x), degree r (CRC-style
 *             systematic cyclic code). The "random CRC" family.
 *   rotxor  : CRC state machine + per-bit rotate a, per-byte rotate b,
 *             XOR tap mask M on feedback. Still linear over GF(2), so
 *             the same d_min machinery applies (a=0,b=0,M=0 reproduces
 *             plain CRC -- verified in selftest).
 *   product : N-D product code (2D/3D grids), parity along each axis
 *             from a small cyclic code. d_min = product of axis d_min
 *             (classical result; verified by brute force in selftest).
 *   nonlin  : CRC + nonlinear mix: odd multiply, add of message/sum,
 *             4-bit S-box per nibble, Fletcher-style mod-255 sums.
 *             Handled on a separate path (pairwise distance + decode
 *             test), because min codeword weight is NOT the distance
 *             for a nonlinear code.
 *
 * Baselines (same harness, same (n,k)): CRC-16/CCITT-FALSE shortened,
 * BCH shortened (generator polys copied from bch_polys.h, ids 0x0001..
 * 0x0004), and RS(4,2)-style figures quoted analytically (RS is a
 * byte-symbol code; its bit-level d_min is not directly comparable).
 *
 * A candidate "wins" only if, at the same (n,k), it beats a baseline
 * on d_min, or matches d_min and beats it on b_max, or beats it on
 * burst-bits-per-parity-bit with d_min not worse.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <time.h>
#include <math.h>

/* ---------------- PRNG: xorshift64* ---------------- */
static uint64_t rng_s;
static void rng_seed(uint64_t s){ rng_s = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void){
    uint64_t x = rng_s; x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_s = x; return x * 0x2545F4914F6CDD1DULL;
}
static uint64_t rng_below(uint64_t n){ return rng_next() % n; }

/* ---------------- polynomial arithmetic over GF(2) ---------------- */
/* g includes the x^r term. Reduce v (degree < deg_v) mod g; result < 2^r. */
static uint64_t poly_mod(uint64_t v, int deg_v, uint64_t g, int r){
    for(int i = deg_v - 1; i >= r; i--)
        if((v >> i) & 1ULL) v ^= (g << (i - r));
    return v & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1));
}
static uint64_t rotl_mask(uint64_t s, int a, int r){
    if(r <= 0) return 0;
    uint64_t m = (r >= 64) ? ~0ULL : ((1ULL << r) - 1);
    a %= r; if(a < 0) a += r; if(!a) return s & m;
    return ((s << a) | (s >> (r - a))) & m;
}
static int popcnt64(uint64_t x){ return __builtin_popcountll(x); }

/* ---------------- generic linear code ----------------
 * Codeword layout: data in the HIGH k bits, parity in the LOW r bits.
 *   cw = (msg << r) | parity(msg).  msg < 2^k, n = k + r <= 64. */
typedef uint64_t (*parity_fn)(uint64_t msg, int k, void *ctx);
typedef struct { int n, k, r; parity_fn pf; void *ctx; char spec[160]; } code_t;

static uint64_t code_encode(const code_t *c, uint64_t msg){
    return (msg << c->r) | c->pf(msg, c->k, c->ctx);
}
/* Syndrome of an error vector e: parity(e_data) XOR e_parity. Zero iff
 * e is a codeword; distinct syndromes iff errors are distinguishable. */
static uint64_t code_syndrome(const code_t *c, uint64_t e){
    uint64_t edata = e >> c->r;
    uint64_t epar  = e & ((c->r >= 64) ? ~0ULL : ((1ULL << c->r) - 1));
    return c->pf(edata, c->k, c->ctx) ^ epar;
}

/* Exact d_min by Gray-code enumeration of all 2^k messages (k <= 24).
 * Returns d_min; *admin counts min-weight codewords. */
static int dmin_exact(const code_t *c, uint64_t *admin){
    int k = c->k;
    uint64_t basis[64];
    for(int i = 0; i < k; i++) basis[i] = code_encode(c, 1ULL << i);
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
/* Sampled d_min upper bound for k > 20: random messages + greedy descent
 * (flip message bits while weight drops). Returns best weight found. */
static int dmin_sampled(const code_t *c, int nrand, int nstarts){
    int k = c->k;
    uint64_t basis[64];
    for(int i = 0; i < k; i++) basis[i] = code_encode(c, 1ULL << i);
    int best = c->n + 1;
    for(int i = 0; i < nrand; i++){
        uint64_t m = rng_next() & ((k >= 64) ? ~0ULL : ((1ULL << k) - 1));
        if(!m) continue;
        uint64_t cw = 0;
        for(int b = 0; b < k; b++) if((m >> b) & 1) cw ^= basis[b];
        int w = popcnt64(cw);
        if(w < best) best = w;
    }
    for(int s = 0; s < nstarts; s++){
        uint64_t m = rng_next() & ((k >= 64) ? ~0ULL : ((1ULL << k) - 1));
        if(!m) m = 1;
        uint64_t cw = 0;
        for(int b = 0; b < k; b++) if((m >> b) & 1) cw ^= basis[b];
        int improved = 1;
        while(improved){
            improved = 0;
            int w0 = popcnt64(cw);
            for(int b = 0; b < k; b++){
                if((m ^ (1ULL << b)) == 0) continue; /* never walk to m=0 */
                uint64_t cw2 = cw ^ basis[b];
                if(popcnt64(cw2) < w0){ cw = cw2; m ^= (1ULL << b); improved = 1; w0 = popcnt64(cw); }
            }
        }
        int w = popcnt64(cw);
        if(w < best) best = w;
    }
    return best;
}

/* Burst test (linear codes): b_max = longest burst length L such that
 * all burst patterns of length <= L have distinct nonzero syndromes.
 * Burst = error vector with first and last bits 1, length L, at any
 * start position. Tests L = 1..blim. */
static int cmp_u64(const void *a, const void *b){
    uint64_t x = *(const uint64_t*)a, y = *(const uint64_t*)b;
    return (x > y) - (x < y);
}
typedef struct { uint64_t s, e; } se_t;
static int cmp_se(const void *a, const void *b){
    uint64_t x = ((const se_t*)a)->s, y = ((const se_t*)b)->s;
    return (x > y) - (x < y);
}
static int burst_bmax(const code_t *c, int blim){
    /* A code corrects all bursts of length <= b iff every burst pattern
     * of length <= b has a distinct NONZERO syndrome -- the union over
     * lengths matters, not each length separately (a length-1 burst can
     * alias a length-2 burst, e.g. Hamming(7,4): {bit3} and {bit1,bit0}
     * share a syndrome, so its b_max is 1, not 2). */
    int n = c->n;
    uint64_t *all = NULL; size_t nall = 0, cap = 0;
    int bmax = 0;
    for(int L = 1; L <= blim && L <= n; L++){
        size_t npat = 0;
        for(int s = 0; s + L <= n; s++) npat += (L <= 2) ? 1u : (1u << (L - 2));
        if(nall + npat > cap){ cap = (nall + npat) * 2 + 16; all = realloc(all, cap * sizeof *all); if(!all) return bmax; }
        for(int s = 0; s + L <= n; s++){
            int nmid = L - 2;
            uint64_t nmidpat = (L <= 2) ? 1 : (1ULL << nmid);
            for(uint64_t mid = 0; mid < nmidpat; mid++){
                uint64_t e = 0;
                e |= 1ULL << (n - 1 - s);
                e |= 1ULL << (n - 1 - (s + L - 1));
                for(int j = 0; j < nmid; j++)
                    if((mid >> j) & 1) e |= 1ULL << (n - 1 - (s + 1 + j));
                all[nall++] = code_syndrome(c, e);
            }
        }
        qsort(all, nall, sizeof *all, cmp_u64);
        int ok = (nall > 0 && all[0] != 0);
        for(size_t i = 1; ok && i < nall; i++) if(all[i] == all[i-1]) ok = 0;
        if(!ok) break;
        bmax = L;
    }
    free(all);
    return bmax;
}

/* Encode throughput: encode 1 MiB of data in k-bit blocks. MB/s. */
static double encode_mbps(const code_t *c){
    static uint8_t buf[1 << 20];
    static int init = 0;
    if(!init){ for(size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 2654435761u >> 8); init = 1; }
    int k = c->k;
    int nblocks = (int)(sizeof buf * 8 / k);
    volatile uint64_t acc = 0;
    clock_t t0 = clock();
    for(int rep = 0; rep < 4; rep++){
        for(int b = 0; b < nblocks; b++){
            uint64_t m = 0;
            for(int j = 0; j < k; j += 8){
                int byte = buf[(b * k / 8 + j / 8) % sizeof buf];
                m |= (uint64_t)(byte & ((k - j >= 8) ? 0xFF : ((1 << (k - j)) - 1))) << j;
            }
            acc ^= code_encode(c, m & ((k >= 64) ? ~0ULL : ((1ULL << k) - 1)));
        }
    }
    clock_t t1 = clock();
    double secs = (double)(t1 - t0) / CLOCKS_PER_SEC;
    (void)acc;
    return (4.0 * sizeof buf) / (secs * 1e6);
}

/* ---------------- family: cyclic (random CRC) ---------------- */
typedef struct { uint64_t g; int r; } cyclic_ctx_t; /* g incl. x^r term */
static uint64_t cyclic_parity(uint64_t msg, int k, void *v){
    cyclic_ctx_t *x = v;
    return poly_mod(msg << x->r, k + x->r, x->g, x->r);
}
/* Random generator poly of degree r: low r bits odd (g(0)=1), top bit
 * implicit. Rejects g with factor (x+1) only if want_oddwt==0... no:
 * keep everything random; (x+1) factor just shows up as even d_min. */
static uint64_t rand_poly(int r){
    uint64_t low;
    do { low = rng_next() & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1)); }
    while((low & 1ULL) == 0);
    return (1ULL << r) | low;
}

/* ---------------- family: rotxor CRC ---------------- */
typedef struct { uint64_t p; int r, a, b; uint64_t m; uint64_t init; } rotxor_ctx_t;
static uint64_t rotxor_parity(uint64_t msg, int k, void *v){
    rotxor_ctx_t *x = v;
    int r = x->r;
    uint64_t mask = (r >= 64) ? ~0ULL : ((1ULL << r) - 1);
    uint64_t s = x->init & mask;
    int bits_done = 0;
    for(int j = k - 1; j >= 0; j--){
        int bit = (msg >> j) & 1ULL;
        int fb = (int)(((s >> (r - 1)) & 1ULL) ^ (uint64_t)bit);
        s = (s << 1) & mask;
        if(fb) s ^= x->p;
        s = rotl_mask(s, x->a, r);
        if(fb) s ^= x->m;
        if(++bits_done % 8 == 0) s = rotl_mask(s, x->b, r);
    }
    return s & mask;
}

/* ---------------- family: N-D product code ----------------
 * Data tensor dims d[0..D-1]; axis i extended by cyclic code (g_i, r_i).
 * Sequential extension: extend axis 0, then 1, ...; linearity makes the
 * result a valid product code (each axis slice is a codeword of its
 * axis code). Codeword = data bits (row-major over data dims) followed
 * by all parity positions in flat tensor order. */
#define PROD_MAXD 3
typedef struct {
    int D, dims[PROD_MAXD], rs[PROD_MAXD];
    uint64_t gs[PROD_MAXD];   /* axis generator, incl. x^r term */
    int ntot;                 /* full tensor size n0*n1*... */
    int nax[PROD_MAXD];       /* axis lengths d_i + r_i */
} prod_ctx_t;

/* flat index -> multi-index, row-major with axis 0 slowest. */
static void prod_unravel(const prod_ctx_t *x, int flat, int *idx){
    for(int i = x->D - 1; i >= 0; i--){ idx[i] = flat % x->nax[i]; flat /= x->nax[i]; }
}
static int prod_ravel(const prod_ctx_t *x, const int *idx){
    int f = 0;
    for(int i = 0; i < x->D; i++) f = f * x->nax[i] + idx[i];
    return f;
}
static int prod_data_pos(const prod_ctx_t *x, int flat){
    int idx[PROD_MAXD]; prod_unravel(x, flat, idx);
    for(int i = 0; i < x->D; i++) if(idx[i] >= x->dims[i]) return 0;
    return 1;
}
/* data bit number (row-major over data dims) for a data flat position */
static int prod_data_num(const prod_ctx_t *x, int flat){
    int idx[PROD_MAXD]; prod_unravel(x, flat, idx);
    int num = 0;
    for(int i = 0; i < x->D; i++) num = num * x->dims[i] + idx[i];
    return num;
}
static uint64_t prod_parity(uint64_t msg, int k, void *v){
    prod_ctx_t *x = v;
    static uint8_t t[4096];   /* tensor bits, size ntot <= 4096 */
    memset(t, 0, sizeof t);
    /* scatter data bits into the tensor (bit k-1 first, row-major) */
    for(int f = 0; f < x->ntot; f++){
        if(!prod_data_pos(x, f)) continue;
        int num = prod_data_num(x, f);
        t[f] = (uint8_t)((msg >> (k - 1 - num)) & 1ULL);
    }
    /* extend along each axis in turn */
    for(int ax = 0; ax < x->D; ax++){
        int r = x->rs[ax], d = x->dims[ax];
        uint64_t g = x->gs[ax];
        /* iterate over all lines along ax: fix every other coordinate */
        int other[PROD_MAXD], nlines = 1;
        for(int i = 0; i < x->D; i++) if(i != ax) nlines *= x->nax[i];
        for(int ln = 0; ln < nlines; ln++){
            int rem = ln;
            for(int i = x->D - 1; i >= 0; i--){
                if(i == ax) continue;
                other[i] = rem % x->nax[i]; rem /= x->nax[i];
            }
            /* gather the d data bits of this line (MSB first) */
            uint64_t m = 0;
            int idx[PROD_MAXD];
            for(int i = 0; i < x->D; i++) idx[i] = other[i];
            for(int j = 0; j < d; j++){
                idx[ax] = j;
                m = (m << 1) | t[prod_ravel(x, idx)];
            }
            uint64_t p = poly_mod(m << r, d + r, g, r);
            for(int j = 0; j < r; j++){
                idx[ax] = d + j;
                t[prod_ravel(x, idx)] = (uint8_t)((p >> (r - 1 - j)) & 1ULL);
            }
        }
    }
    /* pack parity bits: non-data positions in flat order, MSB first */
    uint64_t par = 0;
    int rtot = 0;
    for(int f = 0; f < x->ntot; f++){
        if(prod_data_pos(x, f)) continue;
        par = (par << 1) | t[f]; rtot++;
    }
    (void)rtot;
    return par;
}
/* d_min of one axis code (small: enumerate 2^d codewords). */
static int axis_dmin(int d, int r, uint64_t g){
    int best = d + r + 1;
    for(uint64_t m = 1; m < (1ULL << d); m++){
        uint64_t cw = (m << r) | poly_mod(m << r, d + r, g, r);
        int w = popcnt64(cw);
        if(w < best) best = w;
    }
    return best;
}

/* ---------------- family: nonlinear mixes ----------------
 * parity = f(crc(msg)) where f is nonlinear over GF(2).
 * ctx: kind 0=mul, 1=addmsg, 2=addsum, 3=sbox, 4=fletcher. */
typedef struct { uint64_t p; int r, kind; uint64_t mult; uint8_t sbox[16]; } nonlin_ctx_t;
static const uint8_t SBOX_PRESENT[16] = {0xC,0x5,0x6,0xB,0x9,0x0,0xA,0xD,0x3,0xE,0xF,0x8,0x4,0x7,0x1,0x2};
static uint64_t crc_serial(uint64_t msg, int k, uint64_t p, int r){
    uint64_t mask = (r >= 64) ? ~0ULL : ((1ULL << r) - 1);
    uint64_t s = 0;
    for(int j = k - 1; j >= 0; j--){
        int bit = (msg >> j) & 1ULL;
        int fb = (int)(((s >> (r - 1)) & 1ULL) ^ (uint64_t)bit);
        s = (s << 1) & mask;
        if(fb) s ^= p;
    }
    return s;
}
static uint64_t nonlin_parity(uint64_t msg, int k, void *v){
    nonlin_ctx_t *x = v;
    int r = x->r;
    uint64_t mask = (r >= 64) ? ~0ULL : ((1ULL << r) - 1);
    uint64_t crc = crc_serial(msg, k, x->p, r);
    switch(x->kind){
    case 0: return (crc * x->mult) & mask;                       /* odd multiply */
    case 1: return (crc + msg) & mask;                           /* add message */
    case 2: {                                                    /* add byte sum */
        uint64_t s = 0;
        for(int j = 0; j < k; j += 8) s += (msg >> j) & 0xFF;
        return (crc + s) & mask;
    }
    case 3: {                                                    /* nibble S-box */
        uint64_t out = 0;
        for(int j = 0; j < r; j += 4){
            int nib = (crc >> j) & 0xF;
            out |= (uint64_t)x->sbox[nib] << j;
        }
        return out & mask;
    }
    case 4: {                                                    /* Fletcher mod-255 */
        uint64_t s1 = 0, s2 = 0;
        for(int j = 0; j < k; j += 8){
            s1 = (s1 + ((msg >> j) & 0xFF)) % 255;
            s2 = (s2 + s1) % 255;
        }
        if(r >= 16) return ((s2 << 8) | s1) & mask;
        return (((s2 & 0xF) << 4) | (s1 & 0xF)) & mask;
    }
    }
    return crc;
}
/* Nonlinear analysis: exact pairwise d_min + brute-force decode test.
 * codewords stored for all 2^k messages. Returns d_min; *t_out = max t
 * with unique nearest-codeword decoding for all weight-<=t errors;
 * *b_out = max burst length with unique nearest-codeword decoding. */
static int nonlin_analyze(const code_t *c, int *t_out, int *b_out){
    int k = c->k, n = c->n;
    uint64_t ncw = 1ULL << k;
    uint64_t *cw = malloc(ncw * sizeof *cw);
    for(uint64_t m = 0; m < ncw; m++) cw[m] = code_encode(c, m);
    int dmin = n + 1;
    for(uint64_t a = 0; a < ncw; a++)
        for(uint64_t b = a + 1; b < ncw; b++){
            int w = popcnt64(cw[a] ^ cw[b]);
            if(w < dmin) dmin = w;
        }
    /* decode test: for error set E, received must have a unique nearest
     * codeword, and it must be the original. */
    int t = 0;
    if(t_out)
    for(int tt = 1; tt <= 3; tt++){
        /* all error patterns of weight <= tt: enumerate by combination */
        int ok = 1;
        uint64_t *errs = NULL; size_t nerr = 0, cap = 0;
        /* generate via recursion over bit positions */
        /* simple approach: iterate all 2^n error vectors, filter weight */
        for(uint64_t e = 1; e < (1ULL << n) && ok; e++){
            if(popcnt64(e) > tt) continue;
            (void)errs; (void)nerr; (void)cap;
            for(uint64_t m = 0; m < ncw && ok; m++){
                uint64_t rx = cw[m] ^ e;
                int bestd = n + 1, bestm = -1, nbest = 0;
                for(uint64_t m2 = 0; m2 < ncw; m2++){
                    int d = popcnt64(rx ^ cw[m2]);
                    if(d < bestd){ bestd = d; bestm = (int)m2; nbest = 1; }
                    else if(d == bestd) nbest++;
                }
                if(nbest != 1 || bestm != (int)m) ok = 0;
            }
        }
        if(ok) t = tt; else break;
    }
    int b = 0;
    if(b_out)
    for(int L = 1; L <= 6; L++){
        int ok = 1;
        for(int s = 0; s + L <= n && ok; s++){
            int nmid = L - 2;
            uint64_t nmidpat = (L <= 2) ? 1 : (1ULL << nmid);
            for(uint64_t mid = 0; mid < nmidpat && ok; mid++){
                uint64_t e = 0;
                e |= 1ULL << (n - 1 - s);
                e |= 1ULL << (n - 1 - (s + L - 1));
                for(int j = 0; j < nmid; j++)
                    if((mid >> j) & 1) e |= 1ULL << (n - 1 - (s + 1 + j));
                for(uint64_t m = 0; m < ncw && ok; m++){
                    uint64_t rx = cw[m] ^ e;
                    int bestd = n + 1, bestm = -1, nbest = 0;
                    for(uint64_t m2 = 0; m2 < ncw; m2++){
                        int d = popcnt64(rx ^ cw[m2]);
                        if(d < bestd){ bestd = d; bestm = (int)m2; nbest = 1; }
                        else if(d == bestd) nbest++;
                    }
                    if(nbest != 1 || bestm != (int)m) ok = 0;
                }
            }
        }
        if(ok) b = L; else break;
    }
    free(cw);
    if(t_out) *t_out = t;
    if(b_out) *b_out = b;
    return dmin;
}

/* ---------------- evaluation + reporting ---------------- */
typedef struct { int dmin; uint64_t admin; int bmax; double mbps; int sampled; } eval_t;

static eval_t eval_linear(const code_t *c, int do_burst, int do_speed){
    eval_t e;
    e.sampled = (c->k > 25);
    if(e.sampled) e.dmin = dmin_sampled(c, 1 << 19, 64);
    else e.dmin = dmin_exact(c, &e.admin);
    if(e.sampled) e.admin = 0;
    e.bmax = do_burst ? burst_bmax(c, 12) : -1;
    e.mbps = do_speed ? encode_mbps(c) : -1;
    return e;
}
static void print_eval(const char *tag, const char *fam, const code_t *c, eval_t e){
    int t = (e.dmin - 1) / 2; if(t < 0) t = 0;
    printf("%s fam=%s n=%d k=%d r=%d dmin=%d%s t=%d bmax=%d admin=%llu mbps=%.0f %s\n",
        tag, fam, c->n, c->k, c->r, e.dmin, e.sampled ? "(ub)" : "",
        t, e.bmax, (unsigned long long)e.admin, e.mbps, c->spec);
    fflush(stdout);
}

/* ---------------- baselines ---------------- */
/* BCH generator polys from bch_polys.h (LSB-first bytes -> value):
 *   m=7,t=1,r=7 : id 0x0001 g=0xef    m=7,t=2,r=14: id 0x0002 g=0x68ed
 *   m=8,t=1,r=8 : id 0x0003 g=0x12b   m=8,t=2,r=16: id 0x0004 g=0x1cbe3
 * CRC-16/CCITT-FALSE: g = x^16+x^12+x^5+1 = 0x11021. */
static void baseline_one(const char *name, uint64_t g, int r, int n){
    static cyclic_ctx_t cx;
    cx.g = g; cx.r = r;
    code_t c; c.n = n; c.k = n - r; c.r = r; c.pf = cyclic_parity; c.ctx = &cx;
    snprintf(c.spec, sizeof c.spec, "g=0x%llx %s", (unsigned long long)g, name);
    eval_t e = eval_linear(&c, 1, 0);
    print_eval("BASE", "cyclic", &c, e);
}
static int cmd_baseline(void){
    printf("# baselines: same harness, same (n,k). RS quoted analytically below.\n");
    printf("# RS(4,2) [32-bit block: 2 data bytes + 2 parity bytes]: dmin=3 symbols, t=1 byte, burst=2 bytes=16 bits, 16 parity bits -> 1.00 burst-bit/parity-bit.\n");
    printf("# RS(4,1) [3 data + 1 parity]: detection only, burst detect 8 bits, 8 parity bits.\n");
    printf("# RS(4,3) [1 data + 3 parity]: dmin=4 symbols, t=1 byte, burst=3 bytes=24 bits, 24 parity bits -> 1.00 burst-bit/parity-bit.\n");
    baseline_one("crc16-ccitt-short", 0x11021ULL, 16, 24);
    baseline_one("crc16-ccitt-short", 0x11021ULL, 16, 32);
    baseline_one("bch-m7t1-short", 0xefULL, 7, 16);
    baseline_one("bch-m7t1-short", 0xefULL, 7, 24);
    baseline_one("bch-m7t1-short", 0xefULL, 7, 32);
    baseline_one("bch-m7t2-short", 0x68edULL, 14, 24);
    baseline_one("bch-m7t2-short", 0x68edULL, 14, 32);
    baseline_one("bch-m8t1-short", 0x12bULL, 8, 16);
    baseline_one("bch-m8t1-short", 0x12bULL, 8, 24);
    baseline_one("bch-m8t1-short", 0x12bULL, 8, 32);
    baseline_one("bch-m8t2-short", 0x1cbe3ULL, 16, 24);
    baseline_one("bch-m8t2-short", 0x1cbe3ULL, 16, 32);
    return 0;
}

/* Table-driven MSB-first CRC encode throughput for a cyclic code
 * (same parity as the bit-serial reference; k must be a multiple of 8).
 * The naive bit-serial SPEED numbers elsewhere understate real encode
 * cost by ~100x; this is the honest number for the cyclic family. */
static double cyclic_table_mbps(uint64_t g, int r, int k){
    static uint8_t buf[1 << 20];
    static int init = 0;
    if(!init){ for(size_t i = 0; i < sizeof buf; i++) buf[i] = (uint8_t)(i * 2654435761u >> 8); init = 1; }
    uint64_t mask = (r >= 64) ? ~0ULL : ((1ULL << r) - 1);
    uint64_t tab[256];
    for(int i = 0; i < 256; i++) tab[i] = poly_mod((uint64_t)i << r, 8 + r, g, r);
    int nbytes = k / 8;
    volatile uint64_t acc = 0;
    clock_t t0 = clock();
    for(int rep = 0; rep < 4; rep++){
        for(size_t off = 0; off + (size_t)nbytes <= sizeof buf; off += (size_t)nbytes){
            uint64_t s = 0;
            for(int j = 0; j < nbytes; j++){
                int idx = (int)(((s >> (r - 8)) ^ buf[off + j]) & 0xFF);
                s = tab[idx] ^ ((s << 8) & mask);
            }
            acc ^= s;
        }
    }
    clock_t t1 = clock();
    double secs = (double)(t1 - t0) / CLOCKS_PER_SEC;
    (void)acc;
    return (4.0 * sizeof buf) / (secs * 1e6);
}

/* defined later, before the self-test section */
static int dmin_lowmsg(const code_t *c, int W, uint64_t *wit_msg);

/* ---------------- sweeps ---------------- */
typedef struct { int dmin, bmax; uint64_t admin; char spec[160]; char fam[16]; int n, k, r; } best_t;
static int best_cmp(const void *a, const void *b){
    const best_t *x = a, *y = b;
    if(x->dmin != y->dmin) return y->dmin - x->dmin;
    return y->bmax - x->bmax;
}
#define NTOP 10
static void top_insert(best_t *top, int *ntop, const best_t *cand){
    if(*ntop < NTOP){ top[(*ntop)++] = *cand; }
    else if(best_cmp(cand, &top[NTOP-1]) < 0) top[NTOP-1] = *cand;
    else return;
    qsort(top, *ntop, sizeof *top, best_cmp);
}
static void top_print(const char *tag, best_t *top, int ntop){
    for(int i = 0; i < ntop; i++)
        printf("%s rank=%d fam=%s n=%d k=%d r=%d dmin=%d bmax=%d admin=%llu %s\n",
            tag, i+1, top[i].fam, top[i].n, top[i].k, top[i].r,
            top[i].dmin, top[i].bmax, (unsigned long long)top[i].admin, top[i].spec);
}

static int arg_int(int argc, char **argv, const char *key, int dflt){
    size_t kl = strlen(key);
    for(int i = 0; i < argc; i++)
        if(strncmp(argv[i], key, kl) == 0 && argv[i][kl] == 61)
            return atoi(argv[i] + kl + 1);
    return dflt;
}

static int sweep_cyclic(int n, int r, int count, uint64_t seed, int lowmsg_mode){
    rng_seed(seed);
    int k = n - r;
    int hist[65]; memset(hist, 0, sizeof hist);
    best_t top[NTOP]; int ntop = 0;
    cyclic_ctx_t cx;
    int exact = (k <= 25);
    for(int i = 0; i < count; i++){
        cx.g = rand_poly(r); cx.r = r;
        code_t c; c.n = n; c.k = k; c.r = r; c.pf = cyclic_parity; c.ctx = &cx;
        snprintf(c.spec, sizeof c.spec, "g=0x%llx", (unsigned long long)cx.g);
        uint64_t admin = 0; int d;
        if(exact) d = dmin_exact(&c, &admin);
        else if(lowmsg_mode) d = dmin_lowmsg(&c, 6, NULL);
        else d = dmin_sampled(&c, 1 << 19, 64);
        if(d <= 64) hist[d]++;
        best_t b; memset(&b, 0, sizeof b);
        b.dmin = d; b.admin = admin; b.n = n; b.k = k; b.r = r;
        strcpy(b.fam, "cyclic"); strcpy(b.spec, c.spec);
        b.bmax = -1;
        top_insert(top, &ntop, &b);
    }
    /* burst-test the top candidates (by dmin) */
    for(int i = 0; i < ntop; i++){
        uint64_t g; sscanf(top[i].spec, "g=0x%lx", &g);
        cx.g = g; cx.r = r;
        code_t c; c.n = n; c.k = k; c.r = r; c.pf = cyclic_parity; c.ctx = &cx;
        top[i].bmax = burst_bmax(&c, 12);
    }
    qsort(top, ntop, sizeof *top, best_cmp);
    printf("SUMMARY fam=cyclic n=%d k=%d r=%d count=%d seed=%llu exact=%d lowmsg=%d hist:", n, k, r, count, (unsigned long long)seed, exact, lowmsg_mode);
    for(int d = 0; d <= 64; d++) if(hist[d]) printf(" d%d=%d", d, hist[d]);
    printf("\n");
    top_print("TOP", top, ntop);
    /* throughput of the winner */
    if(ntop){
        uint64_t g; sscanf(top[0].spec, "g=0x%lx", &g);
        cx.g = g; cx.r = r;
        code_t c; c.n = n; c.k = k; c.r = r; c.pf = cyclic_parity; c.ctx = &cx;
        printf("SPEED fam=cyclic n=%d k=%d r=%d mbps=%.0f %s\n", n, k, r, encode_mbps(&c), top[0].spec);
        if(k % 8 == 0)
            printf("SPEED-TABLE fam=cyclic n=%d k=%d r=%d mbps=%.0f %s\n", n, k, r, cyclic_table_mbps(g, r, k), top[0].spec);
    }
    return 0;
}

static int sweep_rotxor(int n, int r, int count, uint64_t seed){
    rng_seed(seed);
    int k = n - r;
    int hist[65]; memset(hist, 0, sizeof hist);
    best_t top[NTOP]; int ntop = 0;
    rotxor_ctx_t rx;
    int exact = (k <= 25);
    for(int i = 0; i < count; i++){
        rx.p = rand_poly(r) & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1)); /* low r bits */
        rx.r = r;
        rx.a = (int)rng_below(r);
        rx.b = (int)rng_below(r);
        rx.m = rng_next() & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1));
        rx.init = 0;
        code_t c; c.n = n; c.k = k; c.r = r; c.pf = rotxor_parity; c.ctx = &rx;
        snprintf(c.spec, sizeof c.spec, "P=0x%llx a=%d b=%d M=0x%llx",
            (unsigned long long)rx.p, rx.a, rx.b, (unsigned long long)rx.m);
        uint64_t admin = 0; int d;
        if(exact) d = dmin_exact(&c, &admin);
        else d = dmin_sampled(&c, 1 << 19, 64);
        if(d <= 64) hist[d]++;
        best_t b; memset(&b, 0, sizeof b);
        b.dmin = d; b.admin = admin; b.n = n; b.k = k; b.r = r;
        strcpy(b.fam, "rotxor"); strcpy(b.spec, c.spec);
        b.bmax = -1;
        top_insert(top, &ntop, &b);
    }
    for(int i = 0; i < ntop; i++){
        unsigned long long P, M; int a, b;
        sscanf(top[i].spec, "P=0x%llx a=%d b=%d M=0x%llx", &P, &a, &b, &M);
        rx.p = P; rx.r = r; rx.a = a; rx.b = b; rx.m = M; rx.init = 0;
        code_t c; c.n = n; c.k = k; c.r = r; c.pf = rotxor_parity; c.ctx = &rx;
        top[i].bmax = burst_bmax(&c, 12);
    }
    qsort(top, ntop, sizeof *top, best_cmp);
    printf("SUMMARY fam=rotxor n=%d k=%d r=%d count=%d seed=%llu exact=%d hist:", n, k, r, count, (unsigned long long)seed, exact);
    for(int d = 0; d <= 64; d++) if(hist[d]) printf(" d%d=%d", d, hist[d]);
    printf("\n");
    top_print("TOP", top, ntop);
    if(ntop){
        unsigned long long P, M; int a, b;
        sscanf(top[0].spec, "P=0x%llx a=%d b=%d M=0x%llx", &P, &a, &b, &M);
        rx.p = P; rx.r = r; rx.a = a; rx.b = b; rx.m = M; rx.init = 0;
        code_t c; c.n = n; c.k = k; c.r = r; c.pf = rotxor_parity; c.ctx = &rx;
        printf("SPEED fam=rotxor n=%d k=%d r=%d mbps=%.0f %s\n", n, k, r, encode_mbps(&c), top[0].spec);
    }
    return 0;
}

typedef struct { best_t b; prod_ctx_t px; } ptop_t;
static int ptop_cmp(const void *a, const void *b){
    return best_cmp(&((const ptop_t*)a)->b, &((const ptop_t*)b)->b);
}
static int sweep_product(int samples, uint64_t seed){
    rng_seed(seed);
    ptop_t top[NTOP]; int ntop = 0;
    long ncfg = 0, nbad = 0, nverified = 0;
    for(int D = 2; D <= 3; D++){
        int dim_lo = 2, dim_hi = (D == 2) ? 5 : 3;
        int r_hi = (D == 2) ? 3 : 2;
        int total = 1;
        for(int i = 0; i < D; i++) total *= (dim_hi - dim_lo + 1);
        for(int dc = 0; dc < total; dc++){
            int dims[PROD_MAXD];
            int tmp = dc;
            for(int i = 0; i < D; i++){ dims[i] = dim_lo + tmp % (dim_hi - dim_lo + 1); tmp /= (dim_hi - dim_lo + 1); }
            for(int rc = 0; rc < (int)pow(r_hi, D); rc++){
                int rs[PROD_MAXD]; tmp = rc;
                for(int i = 0; i < D; i++){ rs[i] = 1 + tmp % r_hi; tmp /= r_hi; }
                for(int s = 0; s < samples; s++){
                    prod_ctx_t px; memset(&px, 0, sizeof px);
                    px.D = D; px.ntot = 1;
                    int k = 1, dmin_formula = 1;
                    for(int i = 0; i < D; i++){
                        px.dims[i] = dims[i]; px.rs[i] = rs[i];
                        px.gs[i] = rand_poly(rs[i]);
                        px.nax[i] = dims[i] + rs[i];
                        px.ntot *= px.nax[i];
                        k *= dims[i];
                        dmin_formula *= axis_dmin(dims[i], rs[i], px.gs[i]);
                    }
                    int n = px.ntot;
                    if(n > 64 || k > 25) continue;
                    int rtot = n - k;
                    ncfg++;
                    code_t c; c.n = n; c.k = k; c.r = rtot; c.pf = prod_parity; c.ctx = &px;
                    snprintf(c.spec, sizeof c.spec, "D=%d dims=%d", D, dims[0]);
                    { char *p = c.spec + strlen(c.spec);
                      for(int i = 1; i < D; i++) p += sprintf(p, "x%d", dims[i]);
                      p += sprintf(p, " r=");
                      for(int i = 0; i < D; i++) p += sprintf(p, "%d%s", rs[i], i+1<D?",":"");
                      p += sprintf(p, " g=");
                      for(int i = 0; i < D; i++) p += sprintf(p, "0x%llx%s", (unsigned long long)px.gs[i], i+1<D?",":"");
                    }
                    int dmin;
                    if(k <= 16){
                        uint64_t admin = 0;
                        dmin = dmin_exact(&c, &admin);
                        nverified++;
                        if(dmin != dmin_formula){ nbad++; continue; }
                    } else {
                        dmin = dmin_formula;
                    }
                    ptop_t cand; memset(&cand, 0, sizeof cand);
                    cand.b.dmin = dmin; cand.b.bmax = -1; cand.b.n = n; cand.b.k = k; cand.b.r = rtot;
                    strcpy(cand.b.fam, "product"); strcpy(cand.b.spec, c.spec);
                    cand.px = px;
                    if(ntop < NTOP){ top[ntop++] = cand; }
                    else if(ptop_cmp(&cand, &top[NTOP-1]) < 0) top[NTOP-1] = cand;
                    else continue;
                    qsort(top, ntop, sizeof *top, ptop_cmp);
                }
            }
        }
    }
    /* burst-test only the top candidates by d_min (the parity function
     * is too slow to burst-test every config). */
    for(int i = 0; i < ntop; i++){
        code_t c; c.n = top[i].b.n; c.k = top[i].b.k; c.r = top[i].b.r;
        c.pf = prod_parity; c.ctx = &top[i].px;
        top[i].b.bmax = burst_bmax(&c, 12);
    }
    qsort(top, ntop, sizeof *top, ptop_cmp);
    printf("SUMMARY fam=product configs=%ld formula_mismatches=%ld brute_verified=%ld\n", ncfg, nbad, nverified);
    for(int i = 0; i < ntop; i++)
        printf("TOP rank=%d fam=%s n=%d k=%d r=%d dmin=%d bmax=%d admin=%llu %s\n",
            i+1, top[i].b.fam, top[i].b.n, top[i].b.k, top[i].b.r,
            top[i].b.dmin, top[i].b.bmax, (unsigned long long)top[i].b.admin, top[i].b.spec);
    return 0;
}

static const char *nonlin_name(int kind){
    switch(kind){ case 0: return "mul"; case 1: return "addmsg"; case 2: return "addsum"; case 3: return "sbox"; case 4: return "fletcher"; }
    return "?";
}
static int sweep_nonlin(int k, int r, int count, uint64_t seed, int do_decode){
    rng_seed(seed);
    int n = k + r;
    best_t top[NTOP]; int ntop = 0;
    int hist[65]; memset(hist, 0, sizeof hist);
    int kind_best[5]; for(int q = 0; q < 5; q++) kind_best[q] = -1;
    char kind_spec[5][160]; memset(kind_spec, 0, sizeof kind_spec);
    long tried = 0;
    for(int kind = 0; kind <= 4; kind++){
        int cnt = (kind == 4) ? 1 : count; /* fletcher is fixed */
        for(int i = 0; i < cnt; i++){
            nonlin_ctx_t nx; memset(&nx, 0, sizeof nx);
            nx.r = r; nx.kind = kind;
            nx.p = rand_poly(r) & ((r >= 64) ? ~0ULL : ((1ULL << r) - 1));
            if(kind == 0){
                do { nx.mult = rng_next() | 1; } while((nx.mult & 1) == 0);
                nx.mult &= ((r >= 64) ? ~0ULL : ((1ULL << r) - 1));
                if(nx.mult == 1) continue;
            }
            if(kind == 3){
                uint8_t perm[16];
                for(int j = 0; j < 16; j++) perm[j] = (uint8_t)j;
                for(int j = 15; j > 0; j--){ int t2 = (int)rng_below(j+1); uint8_t tmp2 = perm[j]; perm[j] = perm[t2]; perm[t2] = tmp2; }
                memcpy(nx.sbox, perm, 16);
            }
            code_t c; c.n = n; c.k = k; c.r = r; c.pf = nonlin_parity; c.ctx = &nx;
            snprintf(c.spec, sizeof c.spec, "kind=%s P=0x%llx mult=0x%llx",
                nonlin_name(kind), (unsigned long long)nx.p, (unsigned long long)nx.mult);
            tried++;
            int t = -1, b = -1;
            int d = nonlin_analyze(&c, (do_decode && k <= 8) ? &t : NULL, (do_decode && k <= 8) ? &b : NULL);
            /* for k=10, decode test only for the most promising: dmin>=4 */
            if(do_decode && k > 8 && d >= 4){ int t2, b2; nonlin_analyze(&c, &t2, &b2); t = t2; b = b2; }
            if(d <= 64) hist[d]++;
            if(d > kind_best[kind]){ kind_best[kind] = d; snprintf(kind_spec[kind], sizeof kind_spec[kind], "%s", c.spec); }
            best_t bt; memset(&bt, 0, sizeof bt);
            bt.dmin = d; bt.bmax = b; bt.n = n; bt.k = k; bt.r = r;
            strcpy(bt.fam, "nonlin"); strcpy(bt.spec, c.spec);
            top_insert(top, &ntop, &bt);
            (void)t;
        }
    }
    printf("SUMMARY fam=nonlin n=%d k=%d r=%d tried=%ld hist:", n, k, r, tried);
    for(int d = 0; d <= 64; d++) if(hist[d]) printf(" d%d=%d", d, hist[d]);
    printf(" (note: dmin here is exact pairwise distance; t/b from decode test, k<=8 only)\n");
    for(int kind = 0; kind <= 4; kind++)
        printf("KIND kind=%s best_dmin=%d %s\n", nonlin_name(kind), kind_best[kind], kind_spec[kind]);
    top_print("TOP", top, ntop);
    return 0;
}

/* ---- low-weight message enumeration + syndrome certification ---- */
/* Enumerate all messages of weight 1..W; return min codeword weight found.
 * Every codeword of weight <= W has a message of weight <= W, so this is
 * exact (finds the true d_min) whenever the true d_min <= W. */
static int dmin_lowmsg(const code_t *c, int W, uint64_t *wit_msg){
    int k = c->k;
    uint64_t basis[64];
    for(int i = 0; i < k; i++) basis[i] = code_encode(c, 1ULL << i);
    int best = c->n + 1;
    uint64_t wit = 0;
    for(int w = 1; w <= W && w <= k; w++){
        int pos[64];
        for(int i = 0; i < w; i++) pos[i] = i;
        for(;;){
            uint64_t cw = 0, m = 0;
            for(int i = 0; i < w; i++){ cw ^= basis[pos[i]]; m |= 1ULL << pos[i]; }
            int cw_w = popcnt64(cw);
            if(cw_w < best){ best = cw_w; wit = m; }
            int i;
            for(i = w - 1; i >= 0; i--){
                if(pos[i] < k - w + i){ pos[i]++; for(int j = i + 1; j < w; j++) pos[j] = pos[j-1] + 1; break; }
            }
            if(i < 0) break;
        }
    }
    if(wit_msg) *wit_msg = wit;
    return best;
}
/* Syndrome-uniqueness test for all error patterns of weight <= t.
 * Returns 1 if every syndrome is nonzero and distinct, which certifies
 * d_min >= 2t+1. Else returns 0 and *wit_cw = a codeword of weight <= 2t
 * (the XOR of two colliding error patterns, or the zero-syndrome pattern
 * itself). */
static int certify_t(const code_t *c, int t, uint64_t *wit_cw){
    int n = c->n;
    size_t cap = 4096, npat = 0;
    se_t *arr = malloc(cap * sizeof *arr);
    if(!arr) return -1;
    for(int w = 1; w <= t; w++){
        int pos[64];
        for(int i = 0; i < w; i++) pos[i] = i;
        for(;;){
            uint64_t e = 0;
            for(int i = 0; i < w; i++) e |= 1ULL << (n - 1 - pos[i]);
            if(npat == cap){ cap *= 2; arr = realloc(arr, cap * sizeof *arr); if(!arr) return -1; }
            arr[npat].s = code_syndrome(c, e);
            arr[npat].e = e;
            npat++;
            int i;
            for(i = w - 1; i >= 0; i--){
                if(pos[i] < n - w + i){ pos[i]++; for(int j = i + 1; j < w; j++) pos[j] = pos[j-1] + 1; break; }
            }
            if(i < 0) break;
        }
    }
    qsort(arr, npat, sizeof *arr, cmp_se);
    int ok = 1;
    uint64_t wit = 0;
    if(npat > 0 && arr[0].s == 0){ ok = 0; wit = arr[0].e; }
    for(size_t i = 1; ok && i < npat; i++)
        if(arr[i].s == arr[i-1].s){ ok = 0; wit = arr[i].e ^ arr[i-1].e; }
    free(arr);
    if(!ok && wit_cw) *wit_cw = wit;
    return ok;
}
static int cmd_verify(int argc, char **argv){
    /* verify cyclic g= r= n= W= tmax= | verify rotxor P= M= a= b= r= n= W= tmax= */
    const char *fam = argv[2];
    int n = arg_int(argc, argv, "n", 64);
    int W = arg_int(argc, argv, "W", 6);
    int tmax = arg_int(argc, argv, "tmax", 4);
    int r = arg_int(argc, argv, "r", 16);
    code_t c; c.n = n; c.k = n - r; c.r = r;
    cyclic_ctx_t cx; rotxor_ctx_t rx;
    if(!strcmp(fam, "cyclic")){
        unsigned long long g = 0;
        for(int i = 0; i < argc; i++) if(!strncmp(argv[i], "g=", 2)) g = strtoull(argv[i]+2, NULL, 0);
        cx.g = g; cx.r = r;
        c.pf = cyclic_parity; c.ctx = &cx;
        snprintf(c.spec, sizeof c.spec, "g=0x%llx", g);
    } else if(!strcmp(fam, "rotxor")){
        unsigned long long P = 0, M = 0;
        for(int i = 0; i < argc; i++){
            if(!strncmp(argv[i], "P=", 2)) P = strtoull(argv[i]+2, NULL, 0);
            if(!strncmp(argv[i], "M=", 2)) M = strtoull(argv[i]+2, NULL, 0);
        }
        rx.p = P; rx.r = r; rx.a = arg_int(argc, argv, "a", 0);
        rx.b = arg_int(argc, argv, "b", 0); rx.m = M; rx.init = 0;
        c.pf = rotxor_parity; c.ctx = &rx;
        snprintf(c.spec, sizeof c.spec, "P=0x%llx a=%d b=%d M=0x%llx", P, rx.a, rx.b, M);
    } else { fprintf(stderr, "verify: family must be cyclic|rotxor\n"); return 2; }
    printf("VERIFY fam=%s n=%d k=%d r=%d %s\n", fam, c.n, c.k, c.r, c.spec);
    rng_seed(7);
    eval_t e = eval_linear(&c, 1, 0);
    printf("VERIFY sampled_dmin=%d%s bmax=%d\n", e.dmin, e.sampled ? "(ub)" : "", e.bmax);
    uint64_t wit_msg = 0;
    int lm = dmin_lowmsg(&c, W, &wit_msg);
    printf("VERIFY lowmsg_W%d min_cw_weight=%d witness_msg=0x%llx\n", W, lm, (unsigned long long)wit_msg);
    for(int t = 1; t <= tmax; t++){
        uint64_t wit_cw = 0;
        int ok = certify_t(&c, t, &wit_cw);
        if(ok) printf("VERIFY certify t=%d PASS (dmin>=%d)\n", t, 2*t+1);
        else printf("VERIFY certify t=%d FAIL witness_cw=0x%llx weight=%d\n", t, (unsigned long long)wit_cw, popcnt64(wit_cw));
    }
    return 0;
}

/* ---------------- self-test ---------------- */
static int fails = 0;
static void check(const char *name, int cond){
    printf("SELFTEST %s %s\n", cond ? "ok  " : "FAIL", name);
    if(!cond) fails++;
}
static int cmd_selftest(void){
    /* 1. CRC-16/CCITT-FALSE check value 0x29B1 on "123456789" */
    {
        rotxor_ctx_t rx; rx.p = 0x1021; rx.r = 16; rx.a = 0; rx.b = 0; rx.m = 0; rx.init = 0xFFFF;
        uint64_t s = 0xFFFF;
        const char *msg = "123456789";
        for(int i = 0; msg[i]; i++)
            for(int j = 7; j >= 0; j--){
                int bit = (msg[i] >> j) & 1;
                int fb = (int)(((s >> 15) & 1ULL) ^ (uint64_t)bit);
                s = (s << 1) & 0xFFFF;
                if(fb) s ^= 0x1021;
            }
        (void)rx;
        check("crc16-ccitt-false check value 0x29B1", s == 0x29B1);
    }
    /* 2. rotxor with zero params == plain cyclic, same d_min */
    {
        cyclic_ctx_t cx; cx.g = 0x12b | 0x100; cx.r = 8; /* g=0x12b has degree 8 already */
        cx.g = 0x12b;
        code_t c1; c1.n = 24; c1.k = 16; c1.r = 8; c1.pf = cyclic_parity; c1.ctx = &cx;
        rotxor_ctx_t rx; rx.p = 0x2b; rx.r = 8; rx.a = 0; rx.b = 0; rx.m = 0; rx.init = 0;
        code_t c2; c2.n = 24; c2.k = 16; c2.r = 8; c2.pf = rotxor_parity; c2.ctx = &rx;
        uint64_t a1, a2;
        int d1 = dmin_exact(&c1, &a1), d2 = dmin_exact(&c2, &a2);
        check("rotxor(a=b=M=0) dmin == cyclic dmin", d1 == d2);
        check("rotxor(a=b=M=0) admin == cyclic admin", a1 == a2);
    }
    /* 3. product d_min formula vs brute force on small grids */
    {
        rng_seed(12345);
        int ok = 1;
        for(int trial = 0; trial < 12 && ok; trial++){
            prod_ctx_t px; memset(&px, 0, sizeof px);
            px.D = 2; px.dims[0] = 2 + (int)rng_below(3); px.dims[1] = 2 + (int)rng_below(3);
            px.rs[0] = 1 + (int)rng_below(3); px.rs[1] = 1 + (int)rng_below(3);
            px.gs[0] = rand_poly(px.rs[0]); px.gs[1] = rand_poly(px.rs[1]);
            px.nax[0] = px.dims[0] + px.rs[0]; px.nax[1] = px.dims[1] + px.rs[1];
            px.ntot = px.nax[0] * px.nax[1];
            int k = px.dims[0] * px.dims[1];
            code_t c; c.n = px.ntot; c.k = k; c.r = px.ntot - k; c.pf = prod_parity; c.ctx = &px;
            uint64_t admin;
            int dbrute = dmin_exact(&c, &admin);
            int dformula = axis_dmin(px.dims[0], px.rs[0], px.gs[0]) * axis_dmin(px.dims[1], px.rs[1], px.gs[1]);
            if(dbrute != dformula) ok = 0;
        }
        check("product dmin formula == brute force (12 random 2D grids)", ok);
    }
    /* 4. shortened BCH meets designed distance */
    {
        cyclic_ctx_t cx; cx.g = 0xef; cx.r = 7;
        code_t c; c.n = 24; c.k = 17; c.r = 7; c.pf = cyclic_parity; c.ctx = &cx;
        uint64_t admin; int d = dmin_exact(&c, &admin);
        check("shortened BCH m7t1 n=24 dmin>=3", d >= 3);
        cx.g = 0x68ed; cx.r = 14;
        c.n = 32; c.k = 18; c.r = 14;
        d = dmin_exact(&c, &admin);
        check("shortened BCH m7t2 n=32 dmin>=5", d >= 5);
    }
    /* 5. Hamming(7,4): g=x^3+x+1, dmin 3, bmax 1 */
    {
        cyclic_ctx_t cx; cx.g = 0xB; cx.r = 3;
        code_t c; c.n = 7; c.k = 4; c.r = 3; c.pf = cyclic_parity; c.ctx = &cx;
        uint64_t admin; int d = dmin_exact(&c, &admin);
        check("Hamming(7,4) dmin==3", d == 3);
        check("Hamming(7,4) bmax==1", burst_bmax(&c, 4) == 1);
    }
    /* 6. single parity: dmin 2 */
    {
        cyclic_ctx_t cx; cx.g = 0x3; cx.r = 1;
        code_t c; c.n = 9; c.k = 8; c.r = 1; c.pf = cyclic_parity; c.ctx = &cx;
        uint64_t admin;
        check("single parity dmin==2", dmin_exact(&c, &admin) == 2);
    }
    printf("SELFTEST %s (%d failures)\n", fails ? "FAILED" : "ALL PASS", fails);
    return fails ? 1 : 0;
}

/* ---------------- scale-up eval of one spec ---------------- */
static int cmd_scale(int argc, char **argv){
    /* eval a cyclic/rotxor spec at larger n with sampled d_min */
    const char *fam = argv[2];
    int n = arg_int(argc, argv, "n", 64);
    if(!strcmp(fam, "cyclic")){
        unsigned long long g = 0;
        for(int i = 0; i < argc; i++) if(!strncmp(argv[i], "g=", 2)) g = strtoull(argv[i]+2, NULL, 0);
        int r = arg_int(argc, argv, "r", 16);
        cyclic_ctx_t cx; cx.g = g; cx.r = r;
        code_t c; c.n = n; c.k = n - r; c.r = r; c.pf = cyclic_parity; c.ctx = &cx;
        snprintf(c.spec, sizeof c.spec, "g=0x%llx", g);
        rng_seed(7);
        eval_t e = eval_linear(&c, 1, 1);
        print_eval("SCALE", "cyclic", &c, e);
    } else if(!strcmp(fam, "rotxor")){
        unsigned long long P = 0, M = 0;
        for(int i = 0; i < argc; i++){
            if(!strncmp(argv[i], "P=", 2)) P = strtoull(argv[i]+2, NULL, 0);
            if(!strncmp(argv[i], "M=", 2)) M = strtoull(argv[i]+2, NULL, 0);
        }
        int r = arg_int(argc, argv, "r", 16);
        int a = arg_int(argc, argv, "a", 0), b = arg_int(argc, argv, "b", 0);
        rotxor_ctx_t rx; rx.p = P; rx.r = r; rx.a = a; rx.b = b; rx.m = M; rx.init = 0;
        code_t c; c.n = n; c.k = n - r; c.r = r; c.pf = rotxor_parity; c.ctx = &rx;
        snprintf(c.spec, sizeof c.spec, "P=0x%llx a=%d b=%d M=0x%llx", P, a, b, M);
        rng_seed(7);
        eval_t e = eval_linear(&c, 1, 1);
        print_eval("SCALE", "rotxor", &c, e);
    } else { fprintf(stderr, "scale: family must be cyclic|rotxor\n"); return 2; }
    return 0;
}

/* ---------------- main ---------------- */
int main(int argc, char **argv){
    if(argc < 2){
        fprintf(stderr, "usage: randfec selftest|baseline|sweep <fam> [k=v...]|scale <fam> [k=v...]\n");
        fprintf(stderr, "  sweep cyclic|rotxor: n= r= count= seed=\n");
        fprintf(stderr, "  sweep product: samples= seed=\n");
        fprintf(stderr, "  sweep nonlin: k= r= count= seed=\n");
        fprintf(stderr, "  scale cyclic: g= r= n= | scale rotxor: P= M= a= b= r= n=\n");
        return 2;
    }
    if(!strcmp(argv[1], "verify")) return cmd_verify(argc, argv);
    if(!strcmp(argv[1], "selftest")) return cmd_selftest();
    if(!strcmp(argv[1], "baseline")) return cmd_baseline();
    if(!strcmp(argv[1], "scale")) return cmd_scale(argc, argv);
    if(!strcmp(argv[1], "sweep") && argc >= 3){
        const char *fam = argv[2];
        uint64_t seed = (uint64_t)arg_int(argc, argv, "seed", 1);
        if(!strcmp(fam, "cyclic"))
            return sweep_cyclic(arg_int(argc, argv, "n", 24), arg_int(argc, argv, "r", 8),
                                arg_int(argc, argv, "count", 1000), seed,
                                arg_int(argc, argv, "lowmsg", 0));
        if(!strcmp(fam, "rotxor"))
            return sweep_rotxor(arg_int(argc, argv, "n", 24), arg_int(argc, argv, "r", 8),
                                arg_int(argc, argv, "count", 1000), seed);
        if(!strcmp(fam, "product"))
            return sweep_product(arg_int(argc, argv, "samples", 10), seed);
        if(!strcmp(fam, "nonlin"))
            return sweep_nonlin(arg_int(argc, argv, "k", 8), arg_int(argc, argv, "r", 8),
                                arg_int(argc, argv, "count", 200), seed,
                                arg_int(argc, argv, "decode", 1));
        fprintf(stderr, "unknown sweep family %s\n", fam);
        return 2;
    }
    fprintf(stderr, "unknown command %s\n", argv[1]);
    return 2;
}
