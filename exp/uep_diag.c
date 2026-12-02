/* uep_diag.c - diagnostic for the UEP codec (NOT part of bench).
 * Reports BOTH whole-blob exact recovery AND critical-prefix survival
 * per corruption setting, so the graceful-degradation claim can be
 * judged: a prefix that survives while the rest fails is only useful
 * with a salvage mode, but it is the metric UEP exists for.
 * Usage: uep_diag <codec> <blob> <size> <trials> (--ber X | --burst L,C)
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "ecc_iface.h"
#include "uep.h"

static uint64_t rs = 0x13579bdf2468aceULL;
static inline uint64_t xr(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

int main(int argc, char **argv)
{
    if (argc < 6) {
        fprintf(stderr,
                "usage: uep_diag <codec> <blob> <size> <trials> "
                "(--ber X | --burst L,C)\n");
        return 2;
    }
    const char *codec_name = argv[1];
    const char *blob_path = argv[2];
    size_t win_size = (size_t)strtoull(argv[3], NULL, 0);
    long trials = strtol(argv[4], NULL, 0);
    double ber = 0;
    long burst_len = 0, burst_count = 0;
    int is_burst = 0;
    if (!strcmp(argv[5], "--ber") && argc > 6)
        ber = strtod(argv[6], NULL);
    else if (!strcmp(argv[5], "--burst") && argc > 6) {
        is_burst = 1;
        burst_len = strtol(argv[6], NULL, 0);
        char *comma = strchr(argv[6], ',');
        burst_count = comma ? strtol(comma + 1, NULL, 0) : 1;
    } else {
        fprintf(stderr, "uep_diag: need --ber X or --burst L,C\n");
        return 2;
    }
    FILE *f = fopen(blob_path, "rb");
    if (!f) {
        fprintf(stderr, "uep_diag: cannot open %s\n", blob_path);
        return 2;
    }
    fseek(f, 0, SEEK_END);
    long file_len = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *file = (uint8_t *)malloc((size_t)file_len);
    if (!file || fread(file, 1, (size_t)file_len, f) != (size_t)file_len)
        return 2;
    fclose(f);

    ecc_codec_t *c = NULL;
    /* parse the codec name the same way bench does */
    int cb, th, tl;
    if (sscanf(codec_name, "uep-c%d-h%d-l%d", &cb, &th, &tl) != 3) {
        fprintf(stderr, "uep_diag: bad codec %s\n", codec_name);
        return 2;
    }
    c = uep_new(cb, th, tl);
    if (!c) {
        fprintf(stderr, "uep_diag: uep_new failed\n");
        return 2;
    }
    uint8_t *win = (uint8_t *)malloc(win_size);
    uint8_t *out = (uint8_t *)malloc(win_size);
    uint8_t *stored = NULL, *rx = NULL;
    long whole = 0, prefix = 0;
    uint64_t ber_thr = (uint64_t)(ber * 18446744073709551616.0);
    for (long tr = 0; tr < trials; tr++) {
        size_t off = (size_t)(xr() % ((size_t)file_len - win_size + 1));
        memcpy(win, file + off, win_size);
        size_t slen = c->encode(c, win, win_size, &stored);
        if (!slen) {
            fprintf(stderr, "uep_diag: encode failed\n");
            return 2;
        }
        if (tr == 0) {
            rx = (uint8_t *)malloc(slen);
            if (!rx)
                return 2;
        }
        memcpy(rx, stored, slen);
        if (is_burst) {
            for (long b = 0; b < burst_count; b++) {
                if ((size_t)burst_len >= slen)
                    continue;
                size_t start =
                    (size_t)(xr() % (slen - (size_t)burst_len + 1));
                for (long k = 0; k < burst_len; k++)
                    rx[start + k] = (uint8_t)(xr() & 0xff);
            }
        } else {
            for (size_t i = 0; i < slen; i++) {
                uint8_t m = 0;
                for (int b = 0; b < 8; b++)
                    if (xr() < ber_thr)
                        m |= (uint8_t)(1u << b);
                rx[i] ^= m;
            }
        }
        int mask = uep_decode_parts(c, rx, slen, win_size, out);
        if (mask == 3 && memcmp(out, win, win_size) == 0)
            whole++;
        if (mask & 1)
            prefix++;
        free(stored);
        stored = NULL;
    }
    printf("%s %s trials=%ld whole=%.4f prefix=%.4f overhead=%.2f%%\n",
           codec_name, is_burst ? "burst" : "ber", trials,
           (double)whole / (double)trials, (double)prefix / (double)trials,
           c->overhead * 100.0);
    return 0;
}
