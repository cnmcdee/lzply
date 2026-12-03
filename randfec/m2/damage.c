/* damage.c - apply realistic corruption to a real lzply archive.
 *
 * Usage:
 *   damage <orig> <out> iid <ber> <seed>
 *   damage <orig> <out> runs <runlen_bytes> <runs_per_MB> <xor:ff|rand|zero> <seed>
 *   damage <orig> <out> mix <ber_bg> <runlen_bytes> <runs_per_MB> <xor> <seed>
 *
 * Modes mirror the project's own test corrupters (tests/corrupt_bits.c
 * = scattered single-bit flips, tests/corrupt_run.c = contiguous byte
 * run XOR 0xff) but with calibrated rates and exact BER accounting:
 * the reported BER is measured by comparing orig vs out byte by byte,
 * not by counting what was requested (overlapping runs, random-xor
 * bytes that happen to equal the original, etc. all show up in the
 * measured number). Deterministic for a given seed.
 *
 * The XOR of orig vs out is exactly the channel error pattern on the
 * stored BCH codeword bits, so fit.py can fit a channel model to it.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <math.h>

static uint64_t rng_s;
static void rng_seed(uint64_t s){ rng_s = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void){
    uint64_t x = rng_s; x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_s = x; return x * 0x2545F4914F6CDD1DULL;
}
static double rng_uniform(void){ return (rng_next() >> 11) * (1.0 / 9007199254740992.0); }

static uint8_t *read_all(const char *path, long *size_out){
    FILE *f = fopen(path, "rb");
    if(!f){ perror("open"); exit(1); }
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    uint8_t *buf = malloc(n ? n : 1);
    if(!buf){ fprintf(stderr, "oom\n"); exit(1); }
    if(n && fread(buf, 1, n, f) != (size_t)n){ fprintf(stderr, "short read\n"); exit(1); }
    fclose(f);
    *size_out = n;
    return buf;
}

int main(int argc, char **argv){
    if(argc < 5){ fprintf(stderr, "usage: damage <orig> <out> iid|runs|mix ...\n"); return 1; }
    long size;
    uint8_t *orig = read_all(argv[1], &size);
    uint8_t *out = malloc(size ? size : 1);
    memcpy(out, orig, size);
    const char *mode = argv[3];
    long runs_done = 0;

    if(!strcmp(mode, "iid")){
        double ber = atof(argv[4]);
        rng_seed(strtoull(argv[5], NULL, 0));
        /* geometric skipping: gap in bits ~ Geom(ber) */
        double log1m = log(1.0 - ber);
        long pos = (long)(log(1.0 - rng_uniform()) / log1m); /* first flip bit */
        while(pos < 8 * size){
            out[pos / 8] ^= (uint8_t)(1u << (7 - (pos % 8)));
            long gap = (long)(log(1.0 - rng_uniform()) / log1m) + 1;
            pos += gap;
        }
    } else if(!strcmp(mode, "runs") || !strcmp(mode, "mix")){
        double ber_bg = 0.0;
        long runlen; double per_mb; const char *xorname; uint64_t seed;
        if(!strcmp(mode, "runs")){
            runlen = atol(argv[4]); per_mb = atof(argv[5]);
            xorname = argv[6]; seed = strtoull(argv[7], NULL, 0);
        } else {
            ber_bg = atof(argv[4]); runlen = atol(argv[5]); per_mb = atof(argv[6]);
            xorname = argv[7]; seed = strtoull(argv[8], NULL, 0);
        }
        rng_seed(seed);
        if(ber_bg > 0.0){
            double log1m = log(1.0 - ber_bg);
            long pos = (long)(log(1.0 - rng_uniform()) / log1m);
            while(pos < 8 * size){
                out[pos / 8] ^= (uint8_t)(1u << (7 - (pos % 8)));
                long gap = (long)(log(1.0 - rng_uniform()) / log1m) + 1;
                pos += gap;
            }
        }
        long nruns = (long)(per_mb * ((double)size / 1048576.0) + 0.5);
        for(long r = 0; r < nruns; r++){
            long start = (long)(rng_uniform() * (double)(size - runlen + 1));
            if(start < 0) start = 0;
            for(long i = 0; i < runlen && start + i < size; i++){
                uint8_t m;
                if(!strcmp(xorname, "ff")) m = 0xff;
                else if(!strcmp(xorname, "rand")) m = (uint8_t)rng_next();
                else if(!strcmp(xorname, "zero")) m = out[start + i]; /* set byte to 0 */
                else { fprintf(stderr, "bad xor %s\n", xorname); return 1; }
                out[start + i] ^= m;
            }
            runs_done++;
        }
    } else { fprintf(stderr, "bad mode %s\n", mode); return 1; }

    /* exact measured stats: compare orig vs out */
    long bytes_changed = 0, bits = 0;
    for(long i = 0; i < size; i++){
        uint8_t d = orig[i] ^ out[i];
        if(d){ bytes_changed++; bits += __builtin_popcount(d); }
    }
    FILE *f = fopen(argv[2], "wb");
    if(!f){ perror("open out"); return 1; }
    if(size && fwrite(out, 1, size, f) != (size_t)size){ fprintf(stderr, "short write\n"); return 1; }
    fclose(f);
    printf("DAMAGE mode=%s size=%ld bytes_changed=%ld bits_flipped=%ld ber=%.6g runs=%ld\n",
        mode, size, bytes_changed, bits,
        size ? (double)bits / (8.0 * (double)size) : 0.0, runs_done);
    return 0;
}
