/* gilsim.c - simulate a Gilbert 2-state burst channel and print the
 * same error-pattern statistics fit.py computes on real damage, so a
 * fitted model can be validated by direct comparison.
 * Usage: gilsim <a> <b> <p0> <q1> <nbits> <seed>
 * a = P(G->B), b = P(B->G), p0 = flip prob in G, q1 = flip prob in B.
 * Prints: BER, lag-1/2/4/8 P(11), mean 1-run, mean 0-run, window
 * weight histogram for w=32 and w=64 (weights 0..8, 9+), P(w>2),
 * P(w>4), max 1-run. Same definitions as fit.py.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>

static uint64_t rng_s;
static void rng_seed(uint64_t s){ rng_s = s ? s : 0x9E3779B97F4A7C15ULL; }
static uint64_t rng_next(void){
    uint64_t x = rng_s; x ^= x >> 12; x ^= x << 25; x ^= x >> 27;
    rng_s = x; return x * 0x2545F4914F6CDD1DULL;
}
static double rng_uniform(void){ return (rng_next() >> 11) * (1.0 / 9007199254740992.0); }

int main(int argc, char **argv){
    if(argc < 7){ fprintf(stderr, "usage: gilsim <a> <b> <p0> <q1> <nbits> <seed>\n"); return 1; }
    double a = atof(argv[1]), b = atof(argv[2]), p0 = atof(argv[3]), q1 = atof(argv[4]);
    long nbits = atol(argv[5]);
    rng_seed(strtoull(argv[6], NULL, 0));
    double f = a / (a + b);
    int state = (rng_uniform() < f) ? 1 : 0;
    uint8_t *x = malloc(nbits ? nbits : 1);
    long ones = 0;
    for(long i = 0; i < nbits; i++){
        double fp = state ? q1 : p0;
        int bit = (rng_uniform() < fp) ? 1 : 0;
        x[i] = (uint8_t)bit; ones += bit;
        double u = rng_uniform();
        state = state ? ((u < b) ? 0 : 1) : ((u < a) ? 1 : 0);
    }
    /* lag-k joint P(11) */
    double j1 = 0, j2 = 0, j4 = 0, j8 = 0, j64 = 0, j256 = 0;
    for(long i = 0; i + 256 < nbits; i++){
        if(x[i]){
            if(x[i+1]) j1++;
            if(x[i+2]) j2++;
            if(x[i+4]) j4++;
            if(x[i+8]) j8++;
            if(x[i+64]) j64++;
            if(x[i+256]) j256++;
        }
    }
    /* run lengths */
    long nruns1 = 0, sumrun1 = 0, maxrun1 = 0, nruns0 = 0, sumrun0 = 0, cur = 1;
    for(long i = 1; i < nbits; i++){
        if(x[i] == x[i-1]) cur++;
        else {
            if(x[i-1]){ nruns1++; sumrun1 += cur; if(cur > maxrun1) maxrun1 = cur; }
            else { nruns0++; sumrun0 += cur; }
            cur = 1;
        }
    }
    if(x[nbits-1]){ nruns1++; sumrun1 += cur; if(cur > maxrun1) maxrun1 = cur; }
    else { nruns0++; sumrun0 += cur; }
    printf("GILSIM a=%.6g b=%.6g p0=%.6g q1=%.6g nbits=%ld ber=%.6g\n",
        a, b, p0, q1, nbits, (double)ones / (double)nbits);
    printf("  lag1=%.6g lag2=%.6g lag4=%.6g lag8=%.6g lag64=%.6g lag256=%.6g meanrun1=%.3f meanrun0=%.3f maxrun1=%ld\n",
        j1 / (double)(nbits - 256), j2 / (double)(nbits - 256),
        j4 / (double)(nbits - 256), j8 / (double)(nbits - 256),
        j64 / (double)(nbits - 256), j256 / (double)(nbits - 256),
        nruns1 ? (double)sumrun1 / nruns1 : 0.0,
        nruns0 ? (double)sumrun0 / nruns0 : 0.0, maxrun1);
    for(int W = 32; W <= 64; W *= 2){
        long nw = nbits / W;
        long hist[10] = {0};
        for(long w = 0; w < nw; w++){
            int s = 0;
            for(int i = 0; i < W; i++) s += x[w * W + i];
            hist[s <= 8 ? s : 9]++;
        }
        long gt2 = 0, gt4 = 0;
        for(int i = 3; i < 10; i++) gt2 += hist[i];
        for(int i = 5; i < 10; i++) gt4 += hist[i];
        printf("  win%d hist:", W);
        for(int i = 0; i < 10; i++) printf(" %.4f", (double)hist[i] / (double)nw);
        printf(" P(>2)=%.4f P(>4)=%.4f\n", (double)gt2 / nw, (double)gt4 / nw);
    }
    return 0;
}
