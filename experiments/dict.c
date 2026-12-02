/* dict.c - word-dictionary transform (preprocessing stage for lzip).
 * Builds a per-file dictionary of the most frequent words (alnum runs
 * of length >= 3), replaces them with 2-byte codes, then the caller
 * pipes the output through lzip. The dictionary is transmitted in
 * the header, so the cost is honest.
 * Format: magic "DICT", u32 orig_len, u16 ndict, then ndict entries
 * (u8 len, bytes), then the transformed stream: 0xFF escape byte
 * introduces a 2-byte code (little-endian); a literal 0xFF in the
 * data is escaped as 0xFF 0xFF 0xFF (escape + code 0xFFFF = literal
 * 0xFF); other bytes pass through. Words are maximal [A-Za-z0-9_]
 * runs; only words in the dictionary are replaced.
 * Usage: dict c in out | dict d in out
 * (then: lzip -6 transformed; decode: lzip -d | dict d)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

#define ESC 0xFF
#define MAX_DICT 4096
#define MIN_WORD 3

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

static int is_word(int c) {
    return (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* word table entry */
typedef struct { char *w; uint32_t count; } went_t;

static int cmp_count(const void *a, const void *b) {
    uint32_t ca = ((const went_t *)a)->count, cb = ((const went_t *)b)->count;
    return ca < cb ? 1 : ca > cb ? -1 : 0;
}

static uint32_t hash_str(const char *s, size_t n) {
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < n; i++) { h ^= (uint8_t)s[i]; h *= 16777619u; }
    return h;
}

static int encode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    /* count words in a hash table (open addressing) */
    size_t hcap = 1 << 20;
    went_t *ht = calloc(hcap, sizeof *ht);
    if (!ht) return 2;
    size_t i = 0;
    while (i < n) {
        if (!is_word(in[i])) { i++; continue; }
        size_t j = i;
        while (j < n && is_word(in[j])) j++;
        size_t len = j - i;
        if (len >= MIN_WORD) {
            uint32_t h = hash_str((char *)in + i, len) & (hcap - 1);
            while (ht[h].w) {
                if (strlen(ht[h].w) == len &&
                    memcmp(ht[h].w, in + i, len) == 0) break;
                h = (h + 1) & (hcap - 1);
            }
            if (!ht[h].w) {
                ht[h].w = malloc(len + 1);
                memcpy(ht[h].w, in + i, len);
                ht[h].w[len] = 0;
            }
            ht[h].count++;
        }
        i = j;
    }
    /* collect, sort by count, keep the top MAX_DICT by SAVING:
     * saving = count * (len - 3) - (len + 1) [dict cost]; keep > 0 */
    went_t *all = malloc(hcap * sizeof *all);
    size_t na = 0;
    for (size_t k = 0; k < hcap; k++)
        if (ht[k].w) all[na++] = ht[k];
    qsort(all, na, sizeof *all, cmp_count);
    went_t *dict = malloc(MAX_DICT * sizeof *dict);
    size_t nd = 0;
    for (size_t k = 0; k < na && nd < MAX_DICT; k++) {
        size_t len = strlen(all[k].w);
        /* code costs 3 bytes (ESC + 2), word costs len; saving per
         * occurrence = len - 3; dict entry costs len + 1 bytes */
        int64_t saving = (int64_t)all[k].count * ((int64_t)len - 3) -
                         (int64_t)(len + 1);
        if (saving <= 0) continue; /* sorted by count, not saving */
        dict[nd++] = all[k];
    }
    /* rebuild a lookup hash for the kept dictionary: code = index */
    size_t lcap = 1 << 16;
    int32_t *look = malloc(lcap * sizeof *look);
    if (!look) return 2;
    for (size_t k = 0; k < lcap; k++) look[k] = -1;
    for (size_t k = 0; k < nd; k++) {
        size_t len = strlen(dict[k].w);
        uint32_t h = hash_str(dict[k].w, len) & (lcap - 1);
        while (look[h] >= 0) h = (h + 1) & (lcap - 1);
        look[h] = (int32_t)k;
    }
    /* transform */
    size_t cap = n + 1024;
    uint8_t *out = malloc(cap);
    if (!out) return 2;
    size_t o = 0;
    /* make room for the dictionary header */
    {
        size_t hdr = 10;
        for (size_t k = 0; k < nd; k++) hdr += 1 + strlen(dict[k].w);
        if (cap < hdr + 16) {
            cap = hdr + 16;
            out = realloc(out, cap);
            if (!out) return 2;
        }
    }
    /* header: magic, orig_len, ndict, entries */
    memcpy(out, "DICT", 4); o += 4;
    out[o++] = (uint8_t)(n & 0xff);
    out[o++] = (uint8_t)((n >> 8) & 0xff);
    out[o++] = (uint8_t)((n >> 16) & 0xff);
    out[o++] = (uint8_t)((n >> 24) & 0xff);
    out[o++] = (uint8_t)(nd & 0xff);
    out[o++] = (uint8_t)((nd >> 8) & 0xff);
    for (size_t k = 0; k < nd; k++) {
        size_t len = strlen(dict[k].w);
        out[o++] = (uint8_t)len;
        memcpy(out + o, dict[k].w, len);
        o += len;
    }
    /* growable body: recompute with room (header already written) */
    i = 0;
    while (i < n) {
        /* ensure room for the worst case (1 byte -> 3 bytes) + slack */
        if (o + 8 > cap) {
            cap *= 2;
            out = realloc(out, cap);
            if (!out) return 2;
        }
        if (is_word(in[i])) {
            size_t j = i;
            while (j < n && is_word(in[j])) j++;
            size_t len = j - i;
            int code = -1;
            if (len >= MIN_WORD) {
                uint32_t h = hash_str((char *)in + i, len) & (lcap - 1);
                while (look[h] >= 0) {
                    int32_t k = look[h];
                    if (strlen(dict[k].w) == len &&
                        memcmp(dict[k].w, in + i, len) == 0) { code = k; break; }
                    h = (h + 1) & (lcap - 1);
                }
            }
            if (code >= 0) {
                out[o++] = ESC;
                out[o++] = (uint8_t)(code & 0xff);
                out[o++] = (uint8_t)((code >> 8) & 0xff);
            } else {
                memcpy(out + o, in + i, len);
                o += len;
            }
            i = j;
        } else {
            uint8_t c = in[i++];
            if (c == ESC) {
                out[o++] = ESC;
                out[o++] = 0xFF;
                out[o++] = 0xFF;
            } else {
                out[o++] = c;
            }
        }
    }
    spit(outpath, out, o);
    fprintf(stderr, "dict: %zu words kept (of %zu distinct)\n", nd, na);
    return 0;
}

static int decode(const char *inpath, const char *outpath) {
    size_t n;
    uint8_t *in = slurp(inpath, &n);
    if (n < 10 || memcmp(in, "DICT", 4) != 0) {
        fprintf(stderr, "dict: bad magic/header\n");
        return 3;
    }
    uint32_t orig = (uint32_t)in[4] | ((uint32_t)in[5] << 8) |
                    ((uint32_t)in[6] << 16) | ((uint32_t)in[7] << 24);
    uint32_t nd = (uint32_t)in[8] | ((uint32_t)in[9] << 8);
    size_t p = 10;
    char **dict = malloc((nd ? nd : 1) * sizeof *dict);
    if (!dict) return 2;
    for (uint32_t k = 0; k < nd; k++) {
        if (p >= n) { fprintf(stderr, "dict: truncated dict\n"); return 3; }
        size_t len = in[p++];
        if (p + len > n) { fprintf(stderr, "dict: truncated dict\n"); return 3; }
        dict[k] = malloc(len + 1);
        memcpy(dict[k], in + p, len);
        dict[k][len] = 0;
        p += len;
    }
    uint8_t *out = malloc(orig ? orig : 1);
    if (!out) return 2;
    size_t o = 0;
    while (p < n) {
        uint8_t c = in[p++];
        if (c == ESC) {
            if (p + 1 >= n) { fprintf(stderr, "dict: truncated code\n"); return 3; }
            uint32_t code = (uint32_t)in[p] | ((uint32_t)in[p + 1] << 8);
            p += 2;
            if (code == 0xFFFF) {
                if (o >= orig) return 3;
                out[o++] = ESC;
            } else {
                if (code >= nd) { fprintf(stderr, "dict: bad code\n"); return 3; }
                size_t len = strlen(dict[code]);
                if (o + len > orig) return 3;
                memcpy(out + o, dict[code], len);
                o += len;
            }
        } else {
            if (o >= orig) return 3;
            out[o++] = c;
        }
    }
    if (o != orig) {
        fprintf(stderr, "dict: short output %zu != %u\n", o, orig);
        return 3;
    }
    spit(outpath, out, o);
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
