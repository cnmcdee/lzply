/* lzrans.c - LZ77 + rANS prototype for the lzply compression research.
 * Hash-chain match finder (1 MiB window), lazy matching (`c`) or
 * optimal parsing (`o`, DP over match costs; per candidate only its
 * full length is considered), deflate-style length codes (29) and
 * log2 distance codes (21, dist up to 2^20). Three streams: litlen
 * (286 symbols: 0-255 literal, 256-284 length code, 285 end), dist
 * (21 symbols), extra bits (raw LSB-first). Each token stream is
 * rANS-coded with its own transmitted freq table.
 * Usage: lzrans c|o in out | lzrans d in out
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "rans.h"

#define WINDOW (1u << 20)
#define MAX_MATCH 258
#define MIN_MATCH 3
#define HASH_BITS 16
#define HASH_SIZE (1u << HASH_BITS)
#define LITLEN_END 285

static const int len_base[29] = {3,4,5,6,7,8,9,10,11,13,15,17,19,23,27,31,35,
                                 43,51,59,67,83,99,115,131,163,195,227,258};
static const int len_extra[29] = {0,0,0,0,0,0,0,0,1,1,1,1,2,2,2,2,3,3,3,3,
                                  4,4,4,4,5,5,5,5,0};

static int len_code_of(int len) {
    int c = 0;
    while (c < 28 && len >= len_base[c + 1]) c++;
    return c;
}

/* dist 1..2^20 -> code 0..19, extra bits = code, base = 1<<code */
static int dist_code_of(uint32_t d) { return 31 - __builtin_clz(d); }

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

/* ---- bit writer (LSB-first) ---- */
typedef struct { uint8_t *buf; size_t len, cap; uint32_t acc; int nbits; } bitw_t;
static void bitw_put(bitw_t *w, uint32_t v, int n) {
    w->acc |= v << w->nbits;
    w->nbits += n;
    while (w->nbits >= 8) {
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 4096;
            w->buf = realloc(w->buf, w->cap);
            if (!w->buf) exit(2);
        }
        w->buf[w->len++] = (uint8_t)(w->acc & 0xff);
        w->acc >>= 8;
        w->nbits -= 8;
    }
}
static void bitw_flush(bitw_t *w) {
    if (w->nbits) {
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 4096;
            w->buf = realloc(w->buf, w->cap);
            if (!w->buf) exit(2);
        }
        w->buf[w->len++] = (uint8_t)(w->acc & 0xff);
        w->acc = 0; w->nbits = 0;
    }
}

/* ---- bit reader (LSB-first) ---- */
typedef struct { const uint8_t *buf; size_t len, pos; uint32_t acc; int nbits; } bitr_t;
static uint32_t bitr_get(bitr_t *r, int n) {
    while (r->nbits < n) {
        uint32_t b = r->pos < r->len ? r->buf[r->pos++] : 0;
        r->acc |= b << r->nbits;
        r->nbits += 8;
    }
    uint32_t v = n == 32 ? r->acc : (r->acc & ((n == 0) ? 0u : ((1u << n) - 1)));
    r->acc >>= n;
    r->nbits -= n;
    return v;
}

/* ---- match finder ---- */
typedef struct {
    const uint8_t *data;
    size_t n;
    int32_t head[HASH_SIZE];
    int32_t *prev;
} mf_t;

static uint32_t hash4(const uint8_t *p) {
    uint32_t v = (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
                 ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
    return (v * 2654435761u) >> (32 - HASH_BITS);
}

static void mf_insert(mf_t *m, size_t pos) {
    if (pos + 4 > m->n) return;
    uint32_t h = hash4(m->data + pos);
    m->prev[pos] = m->head[h];
    m->head[h] = (int32_t)pos;
}

/* Longest match at pos (limit capped by caller). Returns 0 if < 3. */
static int mf_find(mf_t *m, size_t pos, int limit, int max_chain,
                   int *dist_out) {
    if (pos + 4 > m->n) return 0;
    uint32_t h = hash4(m->data + pos);
    int32_t cand = m->head[h];
    int best = 2, bestd = 0, chain = 0;
    while (cand >= 0 && chain++ < max_chain) {
        size_t c = (size_t)cand;
        size_t d = pos - c;
        if (d > WINDOW) break;
        if (best >= 3) {
            /* quick reject: byte at best must match */
            if (c + (size_t)best >= m->n ||
                m->data[c + best] != m->data[pos + best]) {
                cand = m->prev[cand];
                continue;
            }
        }
        int l = 0;
        while (l < limit && pos + (size_t)l < m->n &&
               m->data[c + l] == m->data[pos + l]) l++;
        if (l > best) {
            best = l; bestd = (int)d;
            if (best >= limit) break;
        }
        cand = m->prev[cand];
    }
    *dist_out = bestd;
    return best >= MIN_MATCH ? best : 0;
}

/* ---- token streams ---- */
typedef struct {
    uint16_t *litlen; size_t nlit, clit;
    uint16_t *dist; size_t ndist, cdist;
    bitw_t bits;
} toks_t;

static void toks_init(toks_t *t, size_t n) {
    t->clit = n + 2; t->litlen = malloc(t->clit * 2);
    t->cdist = n / 3 + 2; t->dist = malloc(t->cdist * 2);
    t->nlit = t->ndist = 0;
    memset(&t->bits, 0, sizeof t->bits);
    if (!t->litlen || !t->dist) exit(2);
}
static void toks_lit(toks_t *t, uint8_t b) { t->litlen[t->nlit++] = b; }
static void toks_match(toks_t *t, int len, int dist) {
    int lc = len_code_of(len);
    t->litlen[t->nlit++] = (uint16_t)(256 + lc);
    int dc = dist_code_of((uint32_t)dist);
    t->dist[t->ndist++] = (uint16_t)dc;
    bitw_put(&t->bits, (uint32_t)(len - len_base[lc]), len_extra[lc]);
    bitw_put(&t->bits, (uint32_t)(dist - (1 << dc)), dc);
}

/* ---- lazy parse ---- */
static void parse_lazy(mf_t *m, toks_t *t) {
    size_t n = m->n, pos = 0;
    while (pos < n) {
        if (n - pos < MIN_MATCH) { toks_lit(t, m->data[pos++]); continue; }
        int d1 = 0;
        int l1 = mf_find(m, pos, (int)(n - pos < MAX_MATCH ? n - pos : MAX_MATCH),
                         128, &d1);
        if (l1 >= MIN_MATCH) {
            mf_insert(m, pos);
            int l2 = 0, d2 = 0;
            if (n - (pos + 1) >= MIN_MATCH)
                l2 = mf_find(m, pos + 1,
                             (int)(n - pos - 1 < MAX_MATCH ? n - pos - 1 : MAX_MATCH),
                             128, &d2);
            if (l2 > l1) { toks_lit(t, m->data[pos]); pos++; continue; }
            toks_match(t, l1, d1);
            for (int k = 1; k < l1; k++) mf_insert(m, pos + (size_t)k);
            pos += (size_t)l1;
        } else {
            toks_lit(t, m->data[pos]);
            mf_insert(m, pos);
            pos++;
        }
    }
}

/* ---- optimal parse (DP; per candidate only its full length) ---- */
static void parse_opt(mf_t *m, toks_t *t) {
    size_t n = m->n;
    double *cost = malloc((n + 1) * sizeof *cost);
    int32_t *ch_len = malloc((n + 1) * sizeof *ch_len);
    int32_t *ch_dist = malloc((n + 1) * sizeof *ch_dist);
    if (!cost || !ch_len || !ch_dist) exit(2);
    for (size_t i = 0; i <= n; i++) { cost[i] = 1e100; ch_len[i] = 0; ch_dist[i] = 0; }
    cost[0] = 0;
    for (size_t i = 0; i < n; i++) {
        if (cost[i] < 1e99 && n - i >= MIN_MATCH) {
            /* literal */
            if (cost[i] + 9.0 < cost[i + 1]) {
                cost[i + 1] = cost[i] + 9.0; ch_len[i + 1] = 0;
            }
            /* matches: walk the chain, full length per candidate */
            if (i + 4 <= n) {
                uint32_t h = hash4(m->data + i);
                int32_t cand = m->head[h];
                int chain = 0, best = 2;
                int limit = (int)(n - i < MAX_MATCH ? n - i : MAX_MATCH);
                while (cand >= 0 && chain++ < 32) {
                    size_t c = (size_t)cand;
                    size_t d = i - c;
                    if (d > WINDOW) break;
                    if (best >= 3 && (c + (size_t)best >= n ||
                        m->data[c + best] != m->data[i + best])) {
                        cand = m->prev[cand];
                        continue;
                    }
                    int l = 0;
                    while (l < limit && m->data[c + l] == m->data[i + l]) l++;
                    if (l >= MIN_MATCH && l > 2) {
                        int lc = len_code_of(l);
                        int dc = dist_code_of((uint32_t)d);
                        double mc = cost[i] + 8.0 + len_extra[lc] + 5.0 + dc;
                        if (mc < cost[i + (size_t)l]) {
                            cost[i + (size_t)l] = mc;
                            ch_len[i + (size_t)l] = l;
                            ch_dist[i + (size_t)l] = (int32_t)d;
                        }
                        if (l > best) best = l;
                    }
                    cand = m->prev[cand];
                }
            }
        }
        mf_insert(m, i);
    }
    /* reconstruct backwards, then reverse */
    size_t pos = n, nt = 0;
    uint16_t *rl = malloc((n + 1) * 2);
    int32_t *rd = malloc((n + 1) * 4);
    int32_t *rlen = malloc((n + 1) * 4);
    if (!rl || !rd || !rlen) exit(2);
    while (pos > 0) {
        int32_t l = ch_len[pos];
        if (l == 0) { rl[nt] = m->data[pos - 1]; rlen[nt] = 0; rd[nt] = 0; nt++; pos--; }
        else { rl[nt] = 0; rlen[nt] = l; rd[nt] = ch_dist[pos]; nt++; pos -= (size_t)l; }
    }
    for (size_t k = nt; k-- > 0;) {
        if (rlen[k] == 0) toks_lit(t, (uint8_t)rl[k]);
        else toks_match(t, rlen[k], rd[k]);
    }
    free(cost); free(ch_len); free(ch_dist); free(rl); free(rd); free(rlen);
}

static int encode(const char *inpath, const char *outpath, int optimal) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    mf_t m;
    m.data = in; m.n = n;
    memset(m.head, 0xff, sizeof m.head);
    m.prev = malloc((n ? n : 1) * sizeof *m.prev);
    if (!m.prev) return 2;
    toks_t t;
    toks_init(&t, n);
    if (optimal) parse_opt(&m, &t);
    else parse_lazy(&m, &t);
    t.litlen[t.nlit++] = LITLEN_END;
    bitw_flush(&t.bits);

    uint16_t freq_ll[286], freq_d[21];
    rans_freq_n(t.litlen, t.nlit, 286, freq_ll);
    rans_freq_n(t.dist, t.ndist, 21, freq_d);
    uint8_t *s_ll = malloc(2 * t.nlit + 64);
    uint8_t *s_d = malloc(2 * t.ndist + 64);
    if (!s_ll || !s_d) return 2;
    size_t sll_len = rans_encode_raw_n(t.litlen, t.nlit, freq_ll, 286, s_ll);
    size_t sd_len = rans_encode_raw_n(t.dist, t.ndist, freq_d, 21, s_d);

    size_t hdr = 4 + 4 + 1 + 20 + 286 * 2 + 21 * 2;
    size_t total = hdr + sll_len + sd_len + t.bits.len;
    uint8_t *out = malloc(total ? total : 1);
    if (!out) return 2;
    uint8_t *p = out;
    memcpy(p, "LZRA", 4); p += 4;
    put32(p, (uint32_t)n); p += 4;
    *p++ = optimal ? 1 : 0;
    put32(p, (uint32_t)t.nlit); p += 4;
    put32(p, (uint32_t)t.ndist); p += 4;
    put32(p, (uint32_t)t.bits.len); p += 4;
    put32(p, (uint32_t)sll_len); p += 4;
    put32(p, (uint32_t)sd_len); p += 4;
    for (int s = 0; s < 286; s++) { p[0] = (uint8_t)freq_ll[s]; p[1] = (uint8_t)(freq_ll[s] >> 8); p += 2; }
    for (int s = 0; s < 21; s++) { p[0] = (uint8_t)freq_d[s]; p[1] = (uint8_t)(freq_d[s] >> 8); p += 2; }
    memcpy(p, s_ll, sll_len); p += sll_len;
    memcpy(p, s_d, sd_len); p += sd_len;
    memcpy(p, t.bits.buf, t.bits.len); p += t.bits.len;
    spit(outpath, out, (size_t)(p - out));
    return 0;
}

static int decode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    size_t hdr = 4 + 4 + 1 + 20 + 286 * 2 + 21 * 2;
    if (n < hdr || memcmp(in, "LZRA", 4) != 0) {
        fprintf(stderr, "lzrans: bad magic/header\n");
        return 3;
    }
    const uint8_t *p = in + 4;
    uint32_t orig = get32(p); p += 4;
    p++; /* mode */
    uint32_t nlit = get32(p); p += 4;
    uint32_t ndist = get32(p); p += 4;
    uint32_t ebits = get32(p); p += 4;
    uint32_t sll_len = get32(p); p += 4;
    uint32_t sd_len = get32(p); p += 4;
    uint16_t freq_ll[286], freq_d[21];
    for (int s = 0; s < 286; s++) { freq_ll[s] = (uint16_t)(p[0] | (p[1] << 8)); p += 2; }
    for (int s = 0; s < 21; s++) { freq_d[s] = (uint16_t)(p[0] | (p[1] << 8)); p += 2; }
    if ((size_t)(p - in) + sll_len + sd_len + ebits != n) {
        fprintf(stderr, "lzrans: truncated file\n");
        return 3;
    }
    uint16_t *litlen = malloc((nlit ? nlit : 1) * 2);
    uint16_t *dist = malloc((ndist ? ndist : 1) * 2);
    if (!litlen || !dist) return 2;
    if (rans_decode_raw_n(p, sll_len, freq_ll, 286, litlen, nlit) != 0) {
        fprintf(stderr, "lzrans: litlen stream corrupt\n");
        return 3;
    }
    p += sll_len;
    if (rans_decode_raw_n(p, sd_len, freq_d, 21, dist, ndist) != 0) {
        fprintf(stderr, "lzrans: dist stream corrupt\n");
        return 3;
    }
    p += sd_len;
    uint8_t *out = malloc(orig ? orig : 1);
    if (!out) return 2;
    bitr_t br = { p, ebits, 0, 0, 0 };
    size_t opos = 0, di = 0;
    for (uint32_t i = 0; i < nlit; i++) {
        uint16_t s = litlen[i];
        if (s < 256) {
            if (opos >= orig) { fprintf(stderr, "lzrans: overrun\n"); return 3; }
            out[opos++] = (uint8_t)s;
        } else if (s == LITLEN_END) {
            break;
        } else {
            int lc = s - 256;
            if (lc < 0 || lc > 28 || di >= ndist) {
                fprintf(stderr, "lzrans: bad token\n");
                return 3;
            }
            int len = len_base[lc] + (int)bitr_get(&br, len_extra[lc]);
            int dc = dist[di++];
            if (dc < 0 || dc > 20) { fprintf(stderr, "lzrans: bad dist\n"); return 3; }
            int d = (1 << dc) + (int)bitr_get(&br, dc);
            if ((size_t)d > opos || opos + (size_t)len > orig) {
                fprintf(stderr, "lzrans: bad match\n");
                return 3;
            }
            for (int k = 0; k < len; k++) {
                out[opos] = out[opos - (size_t)d];
                opos++;
            }
        }
    }
    if (opos != orig) {
        fprintf(stderr, "lzrans: short output %zu != %u\n", opos, orig);
        return 3;
    }
    spit(outpath, out, opos);
    return 0;
}

int main(int argc, char **argv) {
    if (argc != 4) {
        fprintf(stderr, "usage: %s c|o|d in out\n", argv[0]);
        return 1;
    }
    if (argv[1][0] == 'c') return encode(argv[2], argv[3], 0);
    if (argv[1][0] == 'o') return encode(argv[2], argv[3], 1);
    if (argv[1][0] == 'd') return decode(argv[2], argv[3]);
    fprintf(stderr, "usage: %s c|o|d in out\n", argv[0]);
    return 1;
}
