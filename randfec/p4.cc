// p4.cc — M2.2 RaptorQ file-recovery matrix (foxsen/raptorq, RFC 6330).
//
// One cell per invocation; the driver script runs the grid in parallel.
//   p4 K T R e burst trials seed mode [--real] [--srcfile path]
//
//   K,T   file = K source symbols of T bytes.
//   R     repair symbols transmitted (overhead R/K).
//   e     erasure rate: iid symbol loss prob (mode iid/gilbert), or
//         per-BLOCK failure prob q (mode block/blockburst).
//   burst mean burst length in symbols (gilbert) or blocks (blockburst);
//         0 = iid (ignored for block mode).
//   mode  iid | gilbert | block | blockburst
//         block: the K+R symbols are stored in ceil((K+R)/512) BCH blocks
//         of 512 symbols (T=1024: one m=22/t=8 BCH block = 512 KiB); each
//         block fails w.p. e and erases all its symbols. Repair symbols
//         live on the same media, so they fail with the same block model.
//         blockburst: block failures in Gilbert bursts (mean burst blocks).
//   --real    also run the REAL foxsen decode per trial (else model only).
//             Real decode verifies byte-identical recovery of every lost
//             source symbol. Encoding is done once per run.
//   --srcfile use the first K*T bytes of a real file as source data.
//
// Schemes, all evaluated on the SAME erasure mask per trial (paired):
//   bch   BCH-alone (R=0 column): file recovers iff 0 source symbols lost.
//         (A lost block is unrecoverable by inner BCH by construction:
//         the mask marks symbols the inner layer could not deliver.)
//   rs    outer-RS MDS bound: recovers iff #lost symbols <= R.
//         (Validated separately by rs_erase_test.c with a real GF(256)
//         erasure codec; plain GF(256) RS caps at K+R<=255, so at large K
//         this is the MDS bound a GF(2^16) RS would attain.)
//   rqmod RaptorQ count model: recovers iff #received >= K+2 (RFC 6330
//         rule of thumb; validated against real decodes in rq_bench /
//         lrq_bench: 0 failures in 3000 trials at K+2 across both impls).
//   rqreal real foxsen decode (--real only), byte-verified.
//
// Output: one line:
//   cell K=.. T=.. R=.. e=.. burst=.. mode=.. trials=.. bch=.. rs=.. rqmod=..
//        rqreal=..(-1 if not run) rq_only=.. rs_only=.. rqmod_agree=..
// where rq_only = trials where rqreal ok but rs not (and vice versa),
// rqmod_agree = trials where rqmod prediction == rqreal outcome.
//
// Build (on hot_house):
//   g++ -O2 -std=c++11 -I/root/raptorq/foxsen p4.cc \
//     /root/raptorq/foxsen/{Encoder,Decoder,Generators,Helper,StdAfx,Symbol}.cpp \
//     -o p4
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <cmath>
#include <string>
#include <vector>
#include "Encoder.h"
#include "Decoder.h"
#include "Symbol.h"

static uint64_t sm_state;
static uint64_t sm_next() {
    uint64_t z = (sm_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
static double sm_unif() { return (sm_next() >> 11) * (1.0 / 9007199254740992.0); }
static void fill_rand(char *p, size_t n) {
    while (n >= 8) { uint64_t v = sm_next(); memcpy(p, &v, 8); p += 8; n -= 8; }
    if (n) { uint64_t v = sm_next(); memcpy(p, &v, n); }
}

static int try_decode(int K, int T, char **src,
                      const std::vector<int> &recv_esi,
                      char **recv_data, const std::vector<int> &lost) {
    int n = (int)recv_esi.size();
    if (n < K) return 0;
    int *esi = new int[n];
    for (int i = 0; i < n; i++) esi[i] = recv_esi[i];
    Decoder *dec = new Decoder();
    if (!dec->init(K, T)) { delete dec; delete[] esi; return 0; }
    bool ok = dec->decode(recv_data, n, esi);
    int good = 0;
    if (ok) {
        good = 1;
        for (int x : lost) {
            Symbol *s = dec->recover(x);
            if (!s || memcmp(s->data, src[x], (size_t)T) != 0) { good = 0; if (s) delete s; break; }
            delete s;
        }
    }
    delete dec;
    delete[] esi;
    return good;
}

int main(int argc, char **argv) {
    if (argc < 9) {
        fprintf(stderr, "usage: p4 K T R e burst trials seed mode [--real] [--srcfile path]\n");
        return 2;
    }
    int K = atoi(argv[1]);
    int T = atoi(argv[2]);
    int R = atoi(argv[3]);
    double e = atof(argv[4]);
    double burst = atof(argv[5]);
    int trials = atoi(argv[6]);
    uint64_t seed = strtoull(argv[7], nullptr, 10);
    std::string mode = argv[8];
    bool real = false;
    const char *srcfile = nullptr;
    for (int i = 9; i < argc; i++) {
        if (!strcmp(argv[i], "--real")) real = true;
        else if (!strcmp(argv[i], "--srcfile") && i + 1 < argc) srcfile = argv[++i];
    }
    if (K < 1 || T < 1 || (T % 4) != 0 || R < 0 || e < 0 || e > 1 || trials < 1) {
        fprintf(stderr, "bad args\n"); return 2;
    }
    int N = K + R;
    const int BLK = 512; // symbols per m=22 BCH block at T=1024
    int nblocks = (N + BLK - 1) / BLK;

    sm_state = seed ? seed : 0x9E3779B97F4A7C15ULL;

    // ---- source + encode (only needed for --real) ----
    char **src = nullptr;
    Symbol **repairs = nullptr;
    Encoder *enc = nullptr;
    if (real) {
        src = new char*[K];
        for (int i = 0; i < K; i++) src[i] = new char[T];
        if (srcfile) {
            FILE *f = fopen(srcfile, "rb");
            if (!f) { fprintf(stderr, "cannot open %s\n", srcfile); return 2; }
            size_t need = (size_t)K * (size_t)T, got = 0;
            for (int i = 0; i < K && got < need; i++) {
                size_t r = fread(src[i], 1, (size_t)T, f);
                got += r;
                if (r < (size_t)T) fill_rand(src[i] + r, (size_t)T - r);
            }
            fclose(f);
        } else {
            for (int i = 0; i < K; i++) fill_rand(src[i], (size_t)T);
        }
        enc = new Encoder();
        if (!enc->init(K, T)) { fprintf(stderr, "encoder init failed\n"); return 1; }
        repairs = enc->encode(src, R);
        if (R > 0 && !repairs) { fprintf(stderr, "encode failed\n"); return 1; }
    }

    long bch_ok = 0, rs_ok = 0, rqmod_ok = 0, rqreal_ok = 0;
    long rq_only = 0, rs_only = 0, agree = 0;
    std::vector<char> lost(N);
    std::vector<int> recv_esi; recv_esi.reserve(N);
    std::vector<char*> recv_data; recv_data.reserve(N);
    std::vector<int> lost_src; lost_src.reserve(K);

    double b_gil = 0, a_gil = 0; // Gilbert params (per symbol or per block)
    if ((mode == "gilbert" || mode == "blockburst") && burst > 0) {
        b_gil = 1.0 / burst;
        a_gil = e * b_gil / (1.0 - e);
        if (a_gil > 1) a_gil = 1;
    }

    for (int tr = 0; tr < trials; tr++) {
        // ---- generate mask over all N transmitted symbols ----
        std::fill(lost.begin(), lost.end(), 0);
        if (mode == "iid") {
            for (int i = 0; i < N; i++) lost[i] = sm_unif() < e;
        } else if (mode == "gilbert") {
            int state = (sm_unif() < e) ? 1 : 0; // start from stationary
            for (int i = 0; i < N; i++) {
                lost[i] = state;
                if (state) { if (sm_unif() < b_gil) state = 0; }
                else { if (sm_unif() < a_gil) state = 1; }
            }
        } else if (mode == "block") {
            for (int b = 0; b < nblocks; b++) {
                if (sm_unif() < e) {
                    int lo = b * BLK, hi = lo + BLK < N ? lo + BLK : N;
                    for (int i = lo; i < hi; i++) lost[i] = 1;
                }
            }
        } else if (mode == "blockburst") {
            int state = (sm_unif() < e) ? 1 : 0;
            for (int b = 0; b < nblocks; b++) {
                if (state) {
                    int lo = b * BLK, hi = lo + BLK < N ? lo + BLK : N;
                    for (int i = lo; i < hi; i++) lost[i] = 1;
                }
                if (state) { if (sm_unif() < b_gil) state = 0; }
                else { if (sm_unif() < a_gil) state = 1; }
            }
        } else { fprintf(stderr, "unknown mode %s\n", mode.c_str()); return 2; }

        int n_lost = 0, n_lost_src = 0;
        for (int i = 0; i < N; i++) n_lost += lost[i];
        for (int i = 0; i < K; i++) n_lost_src += lost[i];
        int n_recv = N - n_lost;

        int bch = (n_lost_src == 0) ? 1 : 0;
        int rs = (n_lost <= R) ? 1 : 0;
        // RaptorQ needs K+2 received symbols to decode *when something is
        // missing*; if all K source symbols arrived, recovery is trivial.
        int rqmod = (n_lost_src == 0 || n_recv >= K + 2) ? 1 : 0;
        if (R == 0) rqmod = bch;
        bch_ok += bch; rs_ok += rs; rqmod_ok += rqmod;

        if (real) {
            recv_esi.clear(); recv_data.clear(); lost_src.clear();
            for (int i = 0; i < K; i++) {
                if (!lost[i]) { recv_esi.push_back(i); recv_data.push_back(src[i]); }
                else lost_src.push_back(i);
            }
            for (int i = 0; i < R; i++) {
                if (!lost[K + i]) { recv_esi.push_back(K + i); recv_data.push_back((char*)repairs[i]->data); }
            }
            int rqr = 0;
            if (R == 0) rqr = bch;
            else if (n_lost_src == 0) rqr = 1; // all source present: trivial
            else if ((int)recv_esi.size() >= K) rqr = try_decode(K, T, src, recv_esi, recv_data.data(), lost_src);
            else rqr = 0;
            rqreal_ok += rqr;
            if (rqr && !rs) rq_only++;
            if (!rqr && rs) rs_only++;
            if (rqr == rqmod) agree++;
        }
    }

    printf("cell K=%d T=%d R=%d e=%.4g burst=%.4g mode=%s trials=%d seed=%llu "
           "bch=%ld rs=%ld rqmod=%ld rqreal=%ld rq_only=%ld rs_only=%ld agree=%ld\n",
           K, T, R, e, burst, mode.c_str(), trials, (unsigned long long)seed,
           bch_ok, rs_ok, rqmod_ok, real ? rqreal_ok : -1,
           rq_only, rs_only, real ? agree : -1);
    fflush(stdout);
    return 0;
}
