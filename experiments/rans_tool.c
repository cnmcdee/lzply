/* rans_tool.c - standalone rANS order-0 compressor: `rans_tool c in out`,
 * `rans_tool d in out`. Used for the ANS-family measurements. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rans.h"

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

int main(int argc, char **argv) {
    if (argc != 4 || (argv[1][0] != 'c' && argv[1][0] != 'd')) {
        fprintf(stderr, "usage: %s c|d in out\n", argv[0]);
        return 1;
    }
    size_t n;
    uint8_t *in = slurp(argv[2], &n);
    uint8_t *out = NULL;
    size_t on = 0;
    int rc = argv[1][0] == 'c' ? rans_encode(in, n, &out, &on)
                                : rans_decode(in, n, &out, &on);
    if (rc != 0) {
        fprintf(stderr, "%s: %s failed (bad input?)\n", argv[0], argv[1]);
        return 3;
    }
    spit(argv[3], out, on);
    return 0;
}
