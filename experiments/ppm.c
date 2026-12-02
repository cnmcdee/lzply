/* ppm.c - order-2 PPM + arithmetic coding prototype (context mixing).
 * Three context levels (order-2, order-1, order-0) with escape to the
 * next level; escape mass = number of distinct symbols seen in the
 * context. Order -1 is uniform over 256 symbols. The coder is the
 * classic Witten-Neal-Cleary 32-bit arithmetic coder (E1/E2/E3).
 * Counts are updated in ALL levels after every symbol, on both sides.
 * Usage: ppm c in out | ppm d in out
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define ESC 256
#define NSYM 257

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

/* ---- bit writer (MSB-first) ---- */
typedef struct {
    uint8_t *buf; size_t len, cap;
    uint32_t acc; int nbits;
} bitw_t;

static void bitw_put(bitw_t *w, int bit) {
    w->acc = (w->acc << 1) | (uint32_t)bit;
    if (++w->nbits == 8) {
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 65536;
            w->buf = realloc(w->buf, w->cap);
            if (!w->buf) exit(2);
        }
        w->buf[w->len++] = (uint8_t)w->acc;
        w->acc = 0; w->nbits = 0;
    }
}
static void bitw_flush(bitw_t *w) {
    if (w->nbits) {
        w->acc <<= (8 - w->nbits);
        if (w->len == w->cap) {
            w->cap = w->cap ? w->cap * 2 : 65536;
            w->buf = realloc(w->buf, w->cap);
            if (!w->buf) exit(2);
        }
        w->buf[w->len++] = (uint8_t)w->acc;
        w->acc = 0; w->nbits = 0;
    }
}

/* ---- bit reader (MSB-first, 0 past EOF) ---- */
typedef struct {
    const uint8_t *buf; size_t len, pos;
    uint32_t acc; int nbits;
} bitr_t;

static int bitr_get(bitr_t *r) {
    if (r->nbits == 0) {
        uint8_t b = r->pos < r->len ? r->buf[r->pos++] : 0;
        r->acc = b; r->nbits = 8;
    }
    int bit = (int)((r->acc >> 7) & 1);
    r->acc <<= 1; r->nbits--;
    return bit;
}

/* ---- arithmetic coder ---- */
typedef struct {
    uint32_t low, high;
    int follow;
    bitw_t *w;
} enc_t;

static void enc_bit(enc_t *e, int bit) {
    bitw_put(e->w, bit);
    while (e->follow > 0) { bitw_put(e->w, !bit); e->follow--; }
}

static void enc_symbol(enc_t *e, uint32_t cum_lo, uint32_t cum_hi, uint32_t total) {
    uint64_t range = (uint64_t)(e->high - e->low) + 1;
    e->high = e->low + (uint32_t)(range * cum_hi / total) - 1;
    e->low = e->low + (uint32_t)(range * cum_lo / total);
    for (;;) {
        if (e->high < 0x80000000u) {
            enc_bit(e, 0);
        } else if (e->low >= 0x80000000u) {
            enc_bit(e, 1);
            e->low -= 0x80000000u; e->high -= 0x80000000u;
        } else if (e->low >= 0x40000000u && e->high < 0xC0000000u) {
            e->follow++;
            e->low -= 0x40000000u; e->high -= 0x40000000u;
        } else break;
        e->low <<= 1; e->high = (e->high << 1) | 1;
    }
}

static void enc_flush(enc_t *e) {
    e->follow++;
    if (e->low < 0x40000000u) enc_bit(e, 0);
    else enc_bit(e, 1);
    bitw_flush(e->w);
}

typedef struct {
    uint32_t low, high, value;
    bitr_t *r;
} dec_t;

static void dec_init(dec_t *d, bitr_t *r) {
    d->low = 0; d->high = 0xFFFFFFFFu; d->value = 0; d->r = r;
    for (int i = 0; i < 32; i++) d->value = (d->value << 1) | (uint32_t)bitr_get(r);
}

static uint32_t dec_cum(dec_t *d, uint32_t total) {
    uint64_t range = (uint64_t)(d->high - d->low) + 1;
    return (uint32_t)(((uint64_t)(d->value - d->low + 1) * total - 1) / range);
}

static void dec_update(dec_t *d, uint32_t cum_lo, uint32_t cum_hi, uint32_t total) {
    uint64_t range = (uint64_t)(d->high - d->low) + 1;
    d->high = d->low + (uint32_t)(range * cum_hi / total) - 1;
    d->low = d->low + (uint32_t)(range * cum_lo / total);
    for (;;) {
        if (d->high < 0x80000000u) {
            /* no shift */
        } else if (d->low >= 0x80000000u) {
            d->value -= 0x80000000u; d->low -= 0x80000000u; d->high -= 0x80000000u;
        } else if (d->low >= 0x40000000u && d->high < 0xC0000000u) {
            d->value -= 0x40000000u; d->low -= 0x40000000u; d->high -= 0x40000000u;
        } else break;
        d->low <<= 1; d->high = (d->high << 1) | 1;
        d->value = (d->value << 1) | (uint32_t)bitr_get(d->r);
    }
}

/* ---- PPM model ----
 * cnt0[256], cnt1[256][256], cnt2[65536][256] (uint32), totals and
 * distinct-symbol counts per context. ~64 MB for cnt2. */
static uint32_t *cnt2; /* [65536][256] */
static uint32_t cnt1[256][256];
static uint32_t cnt0[256];
static uint32_t tot2[65536];
static uint32_t tot1[256];
static uint32_t tot0;
static uint32_t dist2[65536];
static uint32_t dist1[256];
static uint32_t dist0;

static void model_reset(void) {
    memset(cnt1, 0, sizeof cnt1);
    memset(cnt0, 0, sizeof cnt0);
    memset(tot2, 0, sizeof tot2);
    memset(tot1, 0, sizeof tot1);
    memset(dist2, 0, sizeof dist2);
    memset(dist1, 0, sizeof dist1);
    tot0 = 0; dist0 = 0;
    if (cnt2) memset(cnt2, 0, (size_t)65536 * 256 * sizeof *cnt2);
}

static void model_update(int b, int p2, int p1) {
    uint32_t c2 = (uint32_t)((p2 << 8) | p1);
    uint32_t *row2 = cnt2 + (size_t)c2 * 256;
    if (row2[b] == 0) dist2[c2]++;
    row2[b]++;
    tot2[c2]++;
    if (cnt1[p1][b] == 0) dist1[p1]++;
    cnt1[p1][b]++;
    tot1[p1]++;
    if (cnt0[b] == 0) dist0++;
    cnt0[b]++;
    tot0++;
}

/* Cumulative interval of symbol s (0..255) or ESC in a level.
 * cnt: per-symbol counts; dist: escape mass; tot: symbol total.
 * total = tot + dist. Returns 0 if the symbol has freq 0. */
static int level_interval(const uint32_t *cnt, uint32_t dist, uint32_t tot,
                          int s, uint32_t *lo, uint32_t *hi, uint32_t *total) {
    *total = tot + dist;
    uint32_t acc = 0;
    if (s == ESC) {
        for (int i = 0; i < 256; i++) acc += cnt[i];
        *lo = acc; *hi = acc + dist;
        return dist > 0;
    }
    for (int i = 0; i < s; i++) acc += cnt[i];
    *lo = acc; *hi = acc + cnt[s];
    return cnt[s] > 0;
}

/* Find the symbol for a cum value in a level; fills lo/hi/total. */
static int level_lookup(const uint32_t *cnt, uint32_t dist, uint32_t tot,
                        uint32_t cum, uint32_t *lo, uint32_t *hi,
                        uint32_t *total) {
    *total = tot + dist;
    uint32_t acc = 0;
    for (int i = 0; i < 256; i++) {
        uint32_t f = cnt[i];
        if (cum < acc + f) { *lo = acc; *hi = acc + f; return i; }
        acc += f;
    }
    *lo = acc; *hi = acc + dist;
    return ESC;
}

static int encode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    cnt2 = malloc((size_t)65536 * 256 * sizeof *cnt2);
    if (!cnt2) return 2;
    model_reset();
    bitw_t w;
    memset(&w, 0, sizeof w);
    enc_t e = { 0, 0xFFFFFFFFu, 0, &w };
    int p2 = 0, p1 = 0;
    for (size_t i = 0; i < n; i++) {
        int b = in[i];
        uint32_t c2 = (uint32_t)((p2 << 8) | p1);
        uint32_t *row2 = cnt2 + (size_t)c2 * 256;
        uint32_t lo, hi, total;
        int done = 0;
        if (tot2[c2] > 0) {
            if (level_interval(row2, dist2[c2], tot2[c2], b, &lo, &hi, &total)) {
                enc_symbol(&e, lo, hi, total);
                done = 1;
            } else {
                level_interval(row2, dist2[c2], tot2[c2], ESC, &lo, &hi, &total);
                enc_symbol(&e, lo, hi, total);
            }
        }
        if (!done && tot1[p1] > 0) {
            if (level_interval(cnt1[p1], dist1[p1], tot1[p1], b, &lo, &hi, &total)) {
                enc_symbol(&e, lo, hi, total);
                done = 1;
            } else {
                level_interval(cnt1[p1], dist1[p1], tot1[p1], ESC, &lo, &hi, &total);
                enc_symbol(&e, lo, hi, total);
            }
        }
        if (!done && tot0 > 0) {
            if (level_interval(cnt0, dist0, tot0, b, &lo, &hi, &total)) {
                enc_symbol(&e, lo, hi, total);
                done = 1;
            } else {
                level_interval(cnt0, dist0, tot0, ESC, &lo, &hi, &total);
                enc_symbol(&e, lo, hi, total);
            }
        }
        if (!done) {
            /* order -1: uniform over 256 */
            enc_symbol(&e, (uint32_t)b, (uint32_t)b + 1, 256);
        }
        model_update(b, p2, p1);
        p2 = p1; p1 = b;
    }
    enc_flush(&e);
    size_t total_out = 8 + w.len;
    uint8_t *out = malloc(total_out ? total_out : 1);
    if (!out) return 2;
    memcpy(out, "PPM2", 4);
    out[4] = (uint8_t)(n & 0xff);
    out[5] = (uint8_t)((n >> 8) & 0xff);
    out[6] = (uint8_t)((n >> 16) & 0xff);
    out[7] = (uint8_t)((n >> 24) & 0xff);
    memcpy(out + 8, w.buf, w.len);
    spit(outpath, out, total_out);
    return 0;
}

static int decode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    if (n < 8 || memcmp(in, "PPM2", 4) != 0) {
        fprintf(stderr, "ppm: bad magic/header\n");
        return 3;
    }
    uint32_t orig = (uint32_t)in[4] | ((uint32_t)in[5] << 8) |
                    ((uint32_t)in[6] << 16) | ((uint32_t)in[7] << 24);
    cnt2 = malloc((size_t)65536 * 256 * sizeof *cnt2);
    if (!cnt2) return 2;
    model_reset();
    bitr_t br = { in + 8, n - 8, 0, 0, 0 };
    dec_t d;
    dec_init(&d, &br);
    uint8_t *out = malloc(orig ? orig : 1);
    if (!out) return 2;
    int p2 = 0, p1 = 0;
    for (uint32_t i = 0; i < orig; i++) {
        int b = -1;
        uint32_t c2 = (uint32_t)((p2 << 8) | p1);
        uint32_t *row2 = cnt2 + (size_t)c2 * 256;
        uint32_t lo, hi, total, cum;
        if (tot2[c2] > 0) {
            cum = dec_cum(&d, tot2[c2] + dist2[c2]);
            int s = level_lookup(row2, dist2[c2], tot2[c2], cum, &lo, &hi, &total);
            dec_update(&d, lo, hi, total);
            if (s != ESC) b = s;
        }
        if (b < 0 && tot1[p1] > 0) {
            cum = dec_cum(&d, tot1[p1] + dist1[p1]);
            int s = level_lookup(cnt1[p1], dist1[p1], tot1[p1], cum, &lo, &hi, &total);
            dec_update(&d, lo, hi, total);
            if (s != ESC) b = s;
        }
        if (b < 0 && tot0 > 0) {
            cum = dec_cum(&d, tot0 + dist0);
            int s = level_lookup(cnt0, dist0, tot0, cum, &lo, &hi, &total);
            dec_update(&d, lo, hi, total);
            if (s != ESC) b = s;
        }
        if (b < 0) {
            cum = dec_cum(&d, 256);
            b = (int)cum;
            dec_update(&d, cum, cum + 1, 256);
        }
        out[i] = (uint8_t)b;
        model_update(b, p2, p1);
        p2 = p1; p1 = b;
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
