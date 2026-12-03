// rs_erase_test.c — validate the MDS count rule used by p4's RS control.
//
// A real Reed-Solomon erasure codec over GF(2^8) (poly 0x11D, generator 2):
// K source symbols x T bytes; R parity symbols, parity row j = sum_i
// (alpha^(j*i)) * src_i (Vandermonde, systematic). Erasure decode: take
// any K surviving symbols, invert the KxK Vandermonde submatrix over
// GF(256), reconstruct the source symbols, byte-compare with the original.
//
//   rs_erase_test K R T trials seed
//
// Prints: n_le_R (patterns with #lost<=R) and how many recovered
// byte-identical; n_gt_R patterns (#lost in R+1..R+3) and how many the
// decoder *detected* as unrecoverable vs silently wrong (must be 0 wrong).
// A wrong recovery would invalidate the count rule; a detected failure
// confirms it. (A pattern with #lost>R is information-theoretically
// unrecoverable for an MDS code, so "failure" is the correct outcome.)
//
// Note: plain GF(256) RS caps at K+R <= 255 symbols. p4's RS control at
// K>255 is therefore the MDS *bound* (a GF(2^16) RS attains it to 65535
// symbols); this test validates the bound's logic at small scale.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint8_t gf_exp[512], gf_log[256];
static void gf_init(void) {
    int x = 1;
    for (int i = 0; i < 255; i++) {
        gf_exp[i] = (uint8_t)x; gf_log[x] = (uint8_t)i;
        x <<= 1; if (x & 0x100) x ^= 0x11D;
    }
    for (int i = 255; i < 512; i++) gf_exp[i] = gf_exp[i - 255];
}
static uint8_t gf_mul(uint8_t a, uint8_t b) {
    if (!a || !b) return 0;
    return gf_exp[gf_log[a] + gf_log[b]];
}
static uint8_t gf_div(uint8_t a, uint8_t b) {
    if (!a) return 0;
    return gf_exp[gf_log[a] - gf_log[b] + 255];
}
static uint8_t gf_pow(uint8_t a, int e) {
    if (e == 0) return 1;
    if (!a) return 0;
    return gf_exp[(gf_log[a] * e) % 255];
}

static uint64_t sm;
static uint64_t rnd64(void) {
    uint64_t z = (sm += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}

// Invert an n x n GF(256) matrix (Gauss-Jordan). Returns 0 ok, -1 singular.
static int gf_invert(uint8_t *a, int n) {
    uint8_t *aug = malloc((size_t)n * 2 * n);
    for (int i = 0; i < n; i++) {
        for (int j = 0; j < n; j++) aug[i * 2 * n + j] = a[i * n + j];
        for (int j = 0; j < n; j++) aug[i * 2 * n + n + j] = (i == j);
    }
    for (int col = 0; col < n; col++) {
        int piv = -1;
        for (int r = col; r < n; r++) if (aug[r * 2 * n + col]) { piv = r; break; }
        if (piv < 0) { free(aug); return -1; }
        if (piv != col) for (int j = 0; j < 2 * n; j++) {
            uint8_t t = aug[col * 2 * n + j]; aug[col * 2 * n + j] = aug[piv * 2 * n + j]; aug[piv * 2 * n + j] = t;
        }
        uint8_t inv = gf_div(1, aug[col * 2 * n + col]);
        for (int j = 0; j < 2 * n; j++) aug[col * 2 * n + j] = gf_mul(aug[col * 2 * n + j], inv);
        for (int r = 0; r < n; r++) {
            if (r == col) continue;
            uint8_t f = aug[r * 2 * n + col];
            if (!f) continue;
            for (int j = 0; j < 2 * n; j++)
                aug[r * 2 * n + j] ^= gf_mul(f, aug[col * 2 * n + j]);
        }
    }
    for (int i = 0; i < n; i++)
        for (int j = 0; j < n; j++) a[i * n + j] = aug[i * 2 * n + n + j];
    free(aug);
    return 0;
}

int main(int argc, char **argv) {
    if (argc < 6) { fprintf(stderr, "usage: rs_erase_test K R T trials seed\n"); return 2; }
    int K = atoi(argv[1]), R = atoi(argv[2]), T = atoi(argv[3]);
    int trials = atoi(argv[4]);
    sm = strtoull(argv[5], NULL, 10);
    if (K < 1 || R < 1 || K + R > 255 || T < 1) { fprintf(stderr, "bad args (need K+R<=255)\n"); return 2; }
    gf_init();
    int N = K + R;

    uint8_t *src = malloc((size_t)K * T);
    uint8_t *par = malloc((size_t)R * T);
    for (size_t i = 0; i < (size_t)K * T; i++) src[i] = (uint8_t)rnd64();
    // parity j: sum_i alpha^(j*i) * src_i  (Vandermonde rows j=0..R-1)
    for (int j = 0; j < R; j++) {
        for (int t = 0; t < T; t++) {
            uint8_t acc = 0;
            for (int i = 0; i < K; i++) acc ^= gf_mul(gf_pow(2, j * i), src[(size_t)i * T + t]);
            par[(size_t)j * T + t] = acc;
        }
    }
    // coefficient rows: source row i = unit vector e_i; parity row j = Vandermonde row j
    uint8_t *coef = malloc((size_t)N * K);
    for (int i = 0; i < K; i++) for (int j = 0; j < K; j++) coef[(size_t)i * K + j] = (i == j);
    for (int j = 0; j < R; j++) for (int i = 0; i < K; i++) coef[(size_t)(K + j) * K + i] = gf_pow(2, j * i);

    int le_ok = 0, le_tot = 0, gt_fail = 0, gt_tot = 0, gt_wrong = 0;
    uint8_t *mat = malloc((size_t)K * K);
    uint8_t *rec = malloc((size_t)K * T);
    int *avail = malloc(sizeof(int) * N);
    for (int tr = 0; tr < trials; tr++) {
        // random erasure count: half the trials <= R, half in R+1..R+3
        int nlost;
        if (tr % 2 == 0) nlost = (int)(rnd64() % (R + 1));
        else nlost = R + 1 + (int)(rnd64() % 3);
        if (nlost > N) nlost = N;
        // random subset lost
        int *idx = malloc(sizeof(int) * N);
        for (int i = 0; i < N; i++) idx[i] = i;
        for (int i = 0; i < nlost; i++) {
            int j = i + (int)(rnd64() % (N - i));
            int tmp = idx[i]; idx[i] = idx[j]; idx[j] = tmp;
        }
        char *lost = calloc(N, 1);
        for (int i = 0; i < nlost; i++) lost[idx[i]] = 1;
        free(idx);
        // survivors (first K of them)
        int nav = 0;
        for (int i = 0; i < N; i++) if (!lost[i]) avail[nav++] = i;
        int ok = 0, wrong = 0;
        if (nav >= K) {
            for (int i = 0; i < K; i++)
                memcpy(&mat[(size_t)i * K], &coef[(size_t)avail[i] * K], K);
            if (gf_invert(mat, K) == 0) {
                // rec[t] = sum_i mat[s][i] * sym_i[t]
                for (int s = 0; s < K; s++) {
                    for (int t = 0; t < T; t++) {
                        uint8_t acc = 0;
                        for (int i = 0; i < K; i++) {
                            int si = avail[i];
                            uint8_t sym = si < K ? src[(size_t)si * T + t] : par[(size_t)(si - K) * T + t];
                            acc ^= gf_mul(mat[(size_t)s * K + i], sym);
                        }
                        rec[(size_t)s * T + t] = acc;
                    }
                }
                if (memcmp(rec, src, (size_t)K * T) == 0) ok = 1; else wrong = 1;
            }
        }
        if (nlost <= R) { le_tot++; le_ok += ok; if (wrong) { printf("WRONG recovery at #lost=%d<=R!\n", nlost); return 1; } }
        else { gt_tot++; gt_fail += !ok; gt_wrong += wrong; }
        free(lost);
    }
    printf("rs_erase K=%d R=%d T=%d trials=%d: #lost<=R: %d/%d byte-identical; "
           "#lost>R: %d/%d detected-failure, %d silent-wrong\n",
           K, R, T, trials, le_ok, le_tot, gt_fail, gt_tot, gt_wrong);
    return (le_ok == le_tot && gt_wrong == 0) ? 0 : 1;
}
