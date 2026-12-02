/* bench.c - corruption-matrix harness for the lzply ECC experiments.
 *
 * One invocation = one codec x one corruption setting x N trials.
 * Each trial: take a window of the corpus blob, encode it, corrupt the
 * stored bytes (random bit flips at a BER, or randomized byte bursts),
 * decode, and check exact recovery (memcmp + SHA-256). On decode
 * failure, the codec's recover_verified hook (if any) gets one shot
 * with the expected SHA -- that is how BCH pass 2 is credited.
 *
 * Usage:
 *   bench --codec NAME --blob FILE [--size N] [--trials N] [--seed S]
 *         (--ber X | --burst LEN,COUNT | --clean | --speed)
 *         [--out results.csv]
 *
 * CSV (appended to --out, or stdout if omitted):
 *   codec,corpus,blob_size,trials,mode,param,success,rescued,rate,
 *   enc_MBps,dec_MBps,peak_rss_kb,overhead_pct
 *
 * Exit 0 on a completed run (even if recovery is 0 -- that is data),
 * 2 on usage/codec errors.
 */
#define _POSIX_C_SOURCE 200809L
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include <inttypes.h>
#include <time.h>
#include <libgen.h>
#include <sys/resource.h>

#include "ecc_iface.h"
#include "sha256.h"

/* ---- codec factory (one constructor per family file) ---- */
ecc_codec_t *bch_ship_new(int t);
ecc_codec_t *bch_1k_new(int t);
ecc_codec_t *interleave_new(int depth, int t);
ecc_codec_t *ldpc_new(int rate_pct);
ecc_codec_t *polar_new(int rate_pct, int design_exp);
ecc_codec_t *uep_new(int crit_bytes, int t_hi, int t_lo);

static ecc_codec_t *make_codec(const char *name)
{
    int v;
    if (sscanf(name, "bch-t%d", &v) == 1)
        return bch_ship_new(v);
    if (sscanf(name, "bch1k-t%d", &v) == 1)
        return bch_1k_new(v);
    int d, t;
    if (sscanf(name, "intlv-d%d-bch1k-t%d", &d, &t) == 2)
        return interleave_new(d, t);
    if (sscanf(name, "ldpc-r%d", &v) == 1)
        return ldpc_new(v);
    int dexp;
    if (sscanf(name, "polar-r%d-d%d", &v, &dexp) == 2)
        return polar_new(v, dexp);
    if (sscanf(name, "polar-r%d", &v) == 1)
        return polar_new(v, 2);
    int cb, th, tl;
    if (sscanf(name, "uep-c%d-h%d-l%d", &cb, &th, &tl) == 3)
        return uep_new(cb, th, tl);
    return NULL;
}

/* ---- xorshift64* RNG ---- */
static uint64_t rs = 0x12345678abcdefULL;
static inline uint64_t xr(void)
{
    rs ^= rs << 13;
    rs ^= rs >> 7;
    rs ^= rs << 17;
    return rs;
}

static double now_s(void)
{
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return ts.tv_sec + ts.tv_nsec * 1e-9;
}

static uint8_t *read_file(const char *path, size_t *len_out)
{
    FILE *f = fopen(path, "rb");
    if (!f)
        return NULL;
    fseek(f, 0, SEEK_END);
    long n = ftell(f);
    fseek(f, 0, SEEK_SET);
    if (n <= 0) {
        fclose(f);
        return NULL;
    }
    uint8_t *buf = (uint8_t *)malloc((size_t)n);
    if (!buf) {
        fclose(f);
        return NULL;
    }
    if (fread(buf, 1, (size_t)n, f) != (size_t)n) {
        free(buf);
        fclose(f);
        return NULL;
    }
    fclose(f);
    *len_out = (size_t)n;
    return buf;
}

static void usage(void)
{
    fprintf(stderr,
        "usage: bench --codec NAME --blob FILE [--size N] [--trials N]\n"
        "            [--seed S] (--ber X | --burst LEN,COUNT | --clean | --speed)\n"
        "            [--out results.csv]\n"
        "  codecs: bch-t{2,4,8,16,32} bch1k-t{8,16,32}\n"
        "          intlv-d{16,32,64}-bch1k-t{8,16,32} ldpc-r{90,95}\n"
        "          polar-r{90,95} uep-c{1024,4096}-h{16,32}-l{2,4}\n");
}

int main(int argc, char **argv)
{
    const char *codec_name = NULL, *blob_path = NULL, *out_path = NULL;
    size_t win_size = 65536;
    long trials = 200;
    uint64_t seed = 0x12345678abcdefULL;
    enum { M_BER, M_BURST, M_CLEAN, M_SPEED } mode = M_BER;
    double ber = 1e-3;
    long burst_len = 256, burst_count = 1;
    int nopass2 = 0;

    for (int i = 1; i < argc; i++) {
        if (!strcmp(argv[i], "--codec") && i + 1 < argc)
            codec_name = argv[++i];
        else if (!strcmp(argv[i], "--blob") && i + 1 < argc)
            blob_path = argv[++i];
        else if (!strcmp(argv[i], "--out") && i + 1 < argc)
            out_path = argv[++i];
        else if (!strcmp(argv[i], "--size") && i + 1 < argc)
            win_size = (size_t)strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--trials") && i + 1 < argc)
            trials = strtol(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--seed") && i + 1 < argc)
            seed = strtoull(argv[++i], NULL, 0);
        else if (!strcmp(argv[i], "--ber") && i + 1 < argc) {
            mode = M_BER;
            ber = strtod(argv[++i], NULL);
        } else if (!strcmp(argv[i], "--burst") && i + 1 < argc) {
            mode = M_BURST;
            char *a = argv[++i];
            burst_len = strtol(a, NULL, 0);
            char *comma = strchr(a, ',');
            burst_count = comma ? strtol(comma + 1, NULL, 0) : 1;
        } else if (!strcmp(argv[i], "--nopass2")) {
            nopass2 = 1;
        } else if (!strcmp(argv[i], "--clean")) {
            mode = M_CLEAN;
        } else if (!strcmp(argv[i], "--speed")) {
            mode = M_SPEED;
        } else {
            usage();
            return 2;
        }
    }
    if (!codec_name || !blob_path) {
        usage();
        return 2;
    }

    size_t file_len = 0;
    uint8_t *file = read_file(blob_path, &file_len);
    if (!file || file_len <= win_size) {
        fprintf(stderr, "bench: cannot read blob %s (need > %zu bytes)\n",
                blob_path, win_size);
        return 2;
    }
    rs = seed ^ 0x9e3779b97f4a7c15ULL;

    double t0 = now_s();
    ecc_codec_t *c = make_codec(codec_name);
    double init_s = now_s() - t0;
    if (!c) {
        fprintf(stderr, "bench: unknown codec %s\n", codec_name);
        return 2;
    }

    const char *corpus = strrchr(blob_path, '/');
    corpus = corpus ? corpus + 1 : blob_path;

    uint8_t *win = (uint8_t *)malloc(win_size);
    uint8_t *stored = NULL, *rx = NULL, *out = NULL;
    uint8_t want_sha[32];
    if (!win) return 2;
    out = (uint8_t *)malloc(win_size);
    if (!out) return 2;

    long success = 0, rescued = 0;
    double enc_s = 0, dec_s = 0;
    double overhead = 0;
    int have_overhead = 0;

    if (mode == M_SPEED) {
        /* encode/decode the whole file in windows, 5 passes */
        long passes = 5;
        size_t nw = file_len / win_size;
        double te0 = now_s();
        for (long p = 0; p < passes; p++)
            for (size_t w = 0; w < nw; w++) {
                free(stored);
                stored = NULL;
                size_t sl = c->encode(c, file + w * win_size, win_size, &stored);
                if (!sl) {
                    fprintf(stderr, "bench: encode failed in speed mode\n");
                    return 2;
                }
                if (!have_overhead) {
                    overhead = c->overhead;
                    have_overhead = 1;
                }
            }
        double te1 = now_s();
        double td0 = now_s();
        for (long p = 0; p < passes; p++)
            for (size_t w = 0; w < nw; w++) {
                size_t sl = c->encode(c, file + w * win_size, win_size, &stored);
                long corr = -1;
                if (c->decode(c, stored, sl, win_size, out, &corr) != 0 ||
                    memcmp(out, file + w * win_size, win_size) != 0) {
                    fprintf(stderr, "bench: speed-mode roundtrip FAILED\n");
                    return 2;
                }
            }
        double td1 = now_s();
        double bytes = (double)passes * nw * win_size;
        double enc_mb = bytes / (te1 - te0) / 1e6;
        double dec_mb = bytes / (td1 - td0) / 1e6;
        struct rusage ru;
        getrusage(RUSAGE_SELF, &ru);
        fprintf(stderr,
            "SPEED %-28s corpus=%s win=%zu init=%.2fs enc=%.1f MB/s "
            "dec=%.1f MB/s rss=%ld KiB overhead=%.2f%%\n",
            codec_name, corpus, win_size, init_s, enc_mb, dec_mb,
            ru.ru_maxrss, overhead * 100.0);
        FILE *f = out_path ? fopen(out_path, "a") : stdout;
        if (f) {
            fprintf(f, "%s,%s,%zu,%ld,speed,init=%.2fs,0,0,1.000,"
                       "%.2f,%.2f,%ld,%.4f\n",
                    codec_name, corpus, win_size, passes, init_s, enc_mb,
                    dec_mb, ru.ru_maxrss, overhead * 100.0);
            if (f != stdout)
                fclose(f);
        }
        return 0;
    }

    /* corruption trials */
    uint64_t ber_thr = (uint64_t)(ber * 18446744073709551616.0);
    rx = (uint8_t *)malloc(1 << 20); /* grown below if needed */
    for (long tr = 0; tr < trials; tr++) {
        size_t off = (size_t)(xr() % (file_len - win_size + 1));
        memcpy(win, file + off, win_size);
        lzply_sha256(win, win_size, want_sha);

        double te0 = now_s();
        size_t slen = c->encode(c, win, win_size, &stored);
        double te1 = now_s();
        if (!slen) {
            fprintf(stderr, "bench: encode failed trial %ld\n", tr);
            return 2;
        }
        if (!have_overhead) {
            overhead = c->overhead;
            have_overhead = 1;
        }
        if (tr == 0) {
            free(rx);
            rx = (uint8_t *)malloc(slen);
            if (!rx)
                return 2;
        }
        memcpy(rx, stored, slen);

        /* corrupt the stored bytes */
        if (mode == M_BER) {
            for (size_t i = 0; i < slen; i++) {
                uint8_t m = 0;
                for (int b = 0; b < 8; b++)
                    if (xr() < ber_thr)
                        m |= (uint8_t)(1u << b);
                rx[i] ^= m;
            }
        } else if (mode == M_BURST) {
            for (long b = 0; b < burst_count; b++) {
                if ((size_t)burst_len >= slen)
                    continue;
                size_t start = (size_t)(xr() % (slen - (size_t)burst_len + 1));
                for (long k = 0; k < burst_len; k++)
                    rx[start + k] = (uint8_t)(xr() & 0xff);
            }
        }

        double td0 = now_s();
        long corr = -1;
        int rc = c->decode(c, rx, slen, win_size, out, &corr);
        int ok = (rc == 0 && memcmp(out, win, win_size) == 0);
        if (!ok && !nopass2 && c->recover_verified) {
            if (c->recover_verified(c, rx, slen, win_size, want_sha, out) == 0) {
                ok = 1;
                rescued++;
            }
        }
        double td1 = now_s();
        enc_s += te1 - te0;
        dec_s += td1 - td0;
        if (ok)
            success++;
        free(stored);
        stored = NULL;
    }

    struct rusage ru;
    getrusage(RUSAGE_SELF, &ru);
    double rate = trials ? (double)success / (double)trials : 0;
    double enc_mb = enc_s > 0 ? (double)trials * win_size / enc_s / 1e6 : 0;
    double dec_mb = dec_s > 0 ? (double)trials * win_size / dec_s / 1e6 : 0;
    char param[64];
    if (mode == M_BER)
        snprintf(param, sizeof param, "ber=%g", ber);
    else if (mode == M_BURST)
        snprintf(param, sizeof param, "burst=%ldx%ld", burst_len, burst_count);
    else
        snprintf(param, sizeof param, "clean");
    const char *mname =
        mode == M_BER ? "ber" : mode == M_BURST ? "burst" : "clean";
    FILE *f = out_path ? fopen(out_path, "a") : stdout;
    if (f) {
        fprintf(f, "%s,%s,%zu,%ld,%s,%s,%ld,%ld,%.4f,%.2f,%.2f,%ld,%.4f\n",
                codec_name, corpus, win_size, trials, mname, param, success,
                rescued, rate, enc_mb, dec_mb, ru.ru_maxrss,
                overhead * 100.0);
        if (f != stdout)
            fclose(f);
    }
    fprintf(stderr, "%-28s %-12s %-14s %4ld trials rate=%.3f rescued=%ld "
                    "enc=%.0fMB/s dec=%.0fMB/s ovh=%.2f%% rss=%ldKiB\n",
            codec_name, corpus, param, trials, rate, rescued, enc_mb, dec_mb,
            overhead * 100.0, ru.ru_maxrss);
    return 0;
}
