/* bwt.c - BWT + MTF + run-length tokens + rANS prototype.
 * Classic bzip2-style pipeline, written from scratch: suffix array by
 * doubling with counting sort, Burrows-Wheeler transform, move-to-front,
 * runs of >=4 identical MTF values tokenised as (value, 256, k),
 * rANS over a 257-symbol alphabet.
 * Usage: bwt c in out | bwt d in out
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "rans.h"

#define NSYM 257
#define RUN_SYM 256

static uint8_t *slurp(const char *path, size_t *n) {
    FILE *f = fopen(path, "rb");
    if (!f) { perror(path); exit(2); }
    fseek(f, 0, SEEK_END);
    long sz = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *b = malloc(sz ? (size_t)sz : 1);
    if (!b) exit(2);
    if (sz && fread(b, 1, (size_t)sz, f) != (size_t)sz) exit(2);
    fclose(f);
    *n = (size_t)sz;
    return b;
}

static void spit(const char *path, const uint8_t *b, size_t n) {
    FILE *f = fopen(path, "wb");
    if (!f) { perror(path); exit(2); }
    if (n && fwrite(b, 1, n, f) != n) exit(2);
    fclose(f);
}

static void put32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24);
}
static uint32_t get32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
           ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* Counting-sort SA by key array key[SA[i]] (keys in [0, kmax]).
 * sa2 is scratch. */
static void csort(int32_t *sa, int32_t *sa2, const int32_t *key, size_t n,
                  int32_t kmax, int32_t *cnt) {
    memset(cnt, 0, (size_t)(kmax + 1) * sizeof *cnt);
    for (size_t i = 0; i < n; i++) cnt[key[sa[i]]]++;
    int32_t sum = 0;
    for (int32_t k = 0; k <= kmax; k++) {
        int32_t c = cnt[k];
        cnt[k] = sum;
        sum += c;
    }
    for (size_t i = 0; i < n; i++) {
        int32_t s = sa[i];
        sa2[cnt[key[s]]++] = s;
    }
    memcpy(sa, sa2, n * sizeof *sa);
}

/* Suffix array of the CYCLIC rotations, by doubling with wraparound
 * rank lookups: rotation i is compared via data[i+k mod n], so the
 * order is rotation order (what BWT needs), not linear-suffix order.
 * A linear sort puts "a" before "a bandana", but cyclically
 * "a bandanabanan" < "abanana bandan"; a sentinel does not fix this
 * either ("a$" < "a bandana$" truncates the comparison). Periodic
 * rotations stay tied, which is harmless: identical rotations have
 * identical BWT chars. */
static int32_t *build_sa(const uint8_t *d, size_t n) {
    int32_t *sa = malloc(n * sizeof *sa);
    int32_t *sa2 = malloc(n * sizeof *sa2);
    int32_t *rank = malloc(n * sizeof *rank);
    int32_t *tmp = malloc(n * sizeof *tmp);
    int32_t *key = malloc(n * sizeof *key);
    int32_t *cnt = malloc((n + 258) * sizeof *cnt);
    if (!sa || !sa2 || !rank || !tmp || !key || !cnt) exit(2);
    int32_t maxrank = 0;
    for (size_t i = 0; i < n; i++) {
        sa[i] = (int32_t)i;
        rank[i] = d[i];
        if (d[i] > maxrank) maxrank = d[i];
    }
    for (size_t k = 1; k < n; k *= 2) {
        /* sort by second key rank[(i+k) % n], then first key rank[i];
         * (i+k) % n without division: i+k < 2n always (k < n). */
        for (size_t i = 0; i + k < n; i++) key[i] = rank[i + k] + 1;
        for (size_t i = n - k; i < n; i++) key[i] = rank[i + k - n] + 1;
        csort(sa, sa2, key, n, maxrank + 1, cnt);
        for (size_t i = 0; i < n; i++) key[i] = rank[i] + 1;
        csort(sa, sa2, key, n, maxrank + 1, cnt);
        tmp[sa[0]] = 0;
        int32_t r = 0;
        for (size_t i = 1; i < n; i++) {
            int32_t x = sa[i - 1], y = sa[i];
            size_t x2 = (size_t)x + k; if (x2 >= n) x2 -= n;
            size_t y2 = (size_t)y + k; if (y2 >= n) y2 -= n;
            if (rank[x] != rank[y] || rank[x2] != rank[y2]) r++;
            tmp[y] = r;
        }
        memcpy(rank, tmp, n * sizeof *rank);
        maxrank = r;
        if (maxrank == (int32_t)n - 1) break;
    }
    free(sa2); free(rank); free(tmp); free(key); free(cnt);
    return sa;
}

static int encode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    uint32_t primary = 0;
    uint8_t *bwt = malloc(n ? n : 1);
    if (!bwt) return 2;
    if (n > 0) {
        int32_t *sa = build_sa(in, n);
        for (size_t i = 0; i < n; i++) {
            size_t sv = (size_t)sa[i];
            if (sv == 0) primary = (uint32_t)i;
            bwt[i] = in[(sv + n - 1) % n];
        }
        free(sa);
    }
    /* MTF */
    uint8_t *mtf = malloc(n ? n : 1);
    uint8_t lst[256];
    for (int i = 0; i < 256; i++) lst[i] = (uint8_t)i;
    for (size_t i = 0; i < n; i++) {
        uint8_t c = bwt[i];
        int pos = 0;
        while (lst[pos] != c) pos++;
        mtf[i] = (uint8_t)pos;
        memmove(lst + 1, lst, (size_t)pos);
        lst[0] = c;
    }
    free(bwt);
    /* run tokenisation into 257-symbol stream */
    uint16_t *tok = malloc((2 * n + 2) * sizeof *tok);
    if (!tok) return 2;
    size_t nt = 0, i = 0;
    while (i < n) {
        size_t j = i + 1;
        while (j < n && mtf[j] == mtf[i]) j++;
        size_t run = j - i;
        if (run < 4) {
            for (size_t k = 0; k < run; k++) tok[nt++] = mtf[i];
        } else {
            tok[nt++] = mtf[i];
            size_t rem = run - 1;
            while (rem > 0) {
                size_t chunk = rem > 255 ? 255 : rem;
                tok[nt++] = RUN_SYM;
                tok[nt++] = (uint16_t)chunk;
                rem -= chunk;
            }
        }
        i = j;
    }
    free(mtf);
    uint16_t freq[NSYM];
    rans_freq_n(tok, nt, NSYM, freq);
    uint8_t *stream = malloc(2 * nt + 64);
    if (!stream) return 2;
    size_t slen = rans_encode_raw_n(tok, nt, freq, NSYM, stream);
    size_t hdr = 4 + 4 + 4 + 4 + NSYM * 2;
    uint8_t *out = malloc(hdr + slen);
    if (!out) return 2;
    uint8_t *p = out;
    memcpy(p, "BWTX", 4); p += 4;
    put32(p, (uint32_t)n); p += 4;
    put32(p, primary); p += 4;
    put32(p, (uint32_t)nt); p += 4;
    for (int s = 0; s < NSYM; s++) {
        p[0] = (uint8_t)freq[s]; p[1] = (uint8_t)(freq[s] >> 8); p += 2;
    }
    memcpy(p, stream, slen); p += slen;
    spit(outpath, out, (size_t)(p - out));
    return 0;
}

static int decode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    size_t hdr = 4 + 4 + 4 + 4 + NSYM * 2;
    if (n < hdr || memcmp(in, "BWTX", 4) != 0) {
        fprintf(stderr, "bwt: bad magic/header\n");
        return 3;
    }
    const uint8_t *p = in + 4;
    uint32_t orig = get32(p); p += 4;
    uint32_t primary = get32(p); p += 4;
    uint32_t nt = get32(p); p += 4;
    uint16_t freq[NSYM];
    for (int s = 0; s < NSYM; s++) {
        freq[s] = (uint16_t)(p[0] | (p[1] << 8)); p += 2;
    }
    uint16_t *tok = malloc((nt ? nt : 1) * sizeof *tok);
    if (!tok) return 2;
    if (rans_decode_raw_n(p, n - hdr, freq, NSYM, tok, nt) != 0) {
        fprintf(stderr, "bwt: token stream corrupt\n");
        return 3;
    }
    /* expand runs to MTF values */
    uint8_t *mtf = malloc(orig ? orig : 1);
    if (!mtf) return 2;
    size_t m = 0;
    uint8_t last = 0;
    for (uint32_t i = 0; i < nt; i++) {
        uint16_t s = tok[i];
        if (s == RUN_SYM) {
            if (i + 1 >= nt) { fprintf(stderr, "bwt: truncated run\n"); return 3; }
            uint16_t k = tok[++i];
            if (m + k > orig) { fprintf(stderr, "bwt: run overrun\n"); return 3; }
            memset(mtf + m, last, k);
            m += k;
        } else {
            if (m >= orig) { fprintf(stderr, "bwt: mtf overrun\n"); return 3; }
            last = (uint8_t)s;
            mtf[m++] = last;
        }
    }
    if (m != orig) { fprintf(stderr, "bwt: short mtf %zu != %u\n", m, orig); return 3; }
    free(tok);
    /* inverse MTF */
    uint8_t *bwt = malloc(orig ? orig : 1);
    uint8_t lst[256];
    for (int i = 0; i < 256; i++) lst[i] = (uint8_t)i;
    for (size_t k = 0; k < orig; k++) {
        uint8_t c = lst[mtf[k]];
        bwt[k] = c;
        memmove(lst + 1, lst, mtf[k]);
        lst[0] = c;
    }
    free(mtf);
    /* inverse BWT via LF-mapping */
    uint8_t *out = malloc(orig ? orig : 1);
    if (!out) return 2;
    if (orig > 0) {
        int32_t cnt[256] = {0};
        for (size_t k = 0; k < orig; k++) cnt[bwt[k]]++;
        int32_t C[256];
        int32_t sum = 0;
        for (int c = 0; c < 256; c++) { C[c] = sum; sum += cnt[c]; }
        int32_t *lf = malloc(orig * sizeof *lf);
        if (!lf) return 2;
        int32_t occ[256] = {0};
        for (size_t k = 0; k < orig; k++) {
            uint8_t c = bwt[k];
            lf[k] = C[c] + occ[c]++;
        }
        size_t idx = primary;
        for (size_t k = orig; k-- > 0;) {
            out[k] = bwt[idx];
            idx = (size_t)lf[idx];
        }
        free(lf);
    }
    spit(outpath, out, orig);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4 || (argv[1][0] != 'c' && argv[1][0] != 'd')) {
        fprintf(stderr, "usage: %s c|d in out\n", argv[0]);
        return 1;
    }
    return argv[1][0] == 'c' ? encode(argv[2], argv[3])
                              : decode(argv[2], argv[3]);
}
