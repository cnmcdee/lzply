// rq_bench.cc — M2.2 RaptorQ validation bench (foxsen/raptorq, RFC 6330).
//
// Modes:
//   roundtrip K T              encode + decode with no loss, verify bytes.
//   overhead  K T R trials seed [datafile]
//                              send K+R symbols; receive exactly K+r for
//                              r in {0,1,2,3,5} (random subset), count real
//                              decode success (decode()==true AND every
//                              lost source symbol recovers byte-identical).
//   timing    K T R trials seed
//                              encode once + decode timing (lost = R/2 syms).
//
// Source data: splitmix64 PRNG bytes (seeded), or the first K*T bytes of
// datafile when given (roundtrip/overhead). Encoding is done ONCE per run;
// only the received subset varies per trial, so the decode-success curve
// is a pure function of the erasure pattern (as in p2/p3 discipline the
// same trace is what all schemes would see).
//
// Build (on hot_house):
//   g++ -O2 -std=c++11 -I/root/raptorq/foxsen rq_bench.cc \
//     /root/raptorq/foxsen/{Encoder,Decoder,Generators,Helper,StdAfx,Symbol}.cpp \
//     -o rq_bench
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <string>
#include <vector>
#include <algorithm>
#include <chrono>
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
static void fill_rand(char *p, size_t n) {
    while (n >= 8) { uint64_t v = sm_next(); memcpy(p, &v, 8); p += 8; n -= 8; }
    if (n) { uint64_t v = sm_next(); memcpy(p, &v, n); }
}

// random subset of size n from [0,total): Fisher-Yates prefix.
static std::vector<int> rand_subset(int total, int n) {
    std::vector<int> idx(total);
    for (int i = 0; i < total; i++) idx[i] = i;
    for (int i = 0; i < n; i++) {
        int j = i + (int)(sm_next() % (uint64_t)(total - i));
        std::swap(idx[i], idx[j]);
    }
    idx.resize(n);
    return idx;
}

// Decode the given received set; verify every lost source symbol.
// Returns 1 on full byte-identical recovery, 0 otherwise.
// lost[] lists source ESIs not received (may be empty -> trivially 1).
static int try_decode(int K, int T, char **src,
                      const std::vector<int> &recv_esi,
                      char **recv_data, Symbol **repairs,
                      const std::vector<int> &lost) {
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
    (void)repairs;
    return good;
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: rq_bench roundtrip K T | overhead K T R trials seed [datafile] | timing K T R trials seed\n");
        return 2;
    }
    std::string mode = argv[1];
    int K = argc > 2 ? atoi(argv[2]) : 0;
    int T = argc > 3 ? atoi(argv[3]) : 0;
    if (K < 1 || T < 1 || (T % 4) != 0) { fprintf(stderr, "bad K/T (T must be %%4==0)\n"); return 2; }

    // ---- source data ----
    char **src = new char*[K];
    for (int i = 0; i < K; i++) { src[i] = new char[T]; }
    sm_state = 0x123456789abcdefULL;
    const char *datafile = nullptr;
    if (mode == "overhead" && argc > 8) datafile = argv[8];
    if (datafile) {
        FILE *f = fopen(datafile, "rb");
        if (!f) { fprintf(stderr, "cannot open %s\n", datafile); return 2; }
        size_t need = (size_t)K * (size_t)T, got = 0;
        for (int i = 0; i < K && got < need; i++) {
            size_t r = fread(src[i], 1, (size_t)T, f);
            got += r;
            if (r < (size_t)T) { // pad short file deterministically
                fill_rand(src[i] + r, (size_t)T - r);
            }
        }
        fclose(f);
        fprintf(stderr, "# source: %s (%zu bytes used)\n", datafile, got);
    } else {
        for (int i = 0; i < K; i++) fill_rand(src[i], (size_t)T);
    }

    // ---- encode once ----
    auto t0 = std::chrono::steady_clock::now();
    int R = 10;
    if (mode == "overhead") R = atoi(argv[4]);
    if (mode == "timing") R = atoi(argv[4]);
    Encoder *enc = new Encoder();
    if (!enc->init(K, T)) { fprintf(stderr, "encoder init failed K=%d T=%d\n", K, T); return 1; }
    Symbol **repairs = enc->encode(src, R);
    auto t1 = std::chrono::steady_clock::now();
    if (!repairs) { fprintf(stderr, "encode failed\n"); return 1; }
    double enc_s = std::chrono::duration<double>(t1 - t0).count();
    printf("# encode K=%d T=%d R=%d: %.3f s (%.2f MB/s)\n", K, T, R,
           enc_s, (double)K * T / enc_s / 1e6);

    if (mode == "roundtrip") {
        // receive all K source symbols: trivial path (no decode needed),
        // plus a decode with exactly K symbols incl. 1 repair, 1 source lost.
        std::vector<int> esi; std::vector<char*> data;
        for (int i = 1; i < K; i++) { esi.push_back(i); data.push_back(src[i]); }
        esi.push_back(K); data.push_back((char*)repairs[0]->data);
        std::vector<int> lost; lost.push_back(0);
        int ok = try_decode(K, T, src, esi, data.data(), repairs, lost);
        printf("roundtrip lost-src0+repair0: %s\n", ok ? "PASS" : "FAIL");
        // full loss of all source, K repairs? only R available; use R=K? skip.
        // verify repair symbols are deterministic: re-encode and compare.
        Encoder *enc2 = new Encoder();
        enc2->init(K, T);
        Symbol **rep2 = enc2->encode(src, R);
        int det = 1;
        for (int i = 0; i < R && det; i++)
            if (memcmp(rep2[i]->data, repairs[i]->data, (size_t)T) != 0) det = 0;
        printf("roundtrip encode-deterministic: %s\n", det ? "PASS" : "FAIL");
        return (ok && det) ? 0 : 1;
    }

    if (mode == "timing") {
        int trials = atoi(argv[5]);
        uint64_t seed = strtoull(argv[6], nullptr, 10);
        sm_state = seed;
        int lost_n = R / 2;
        double dec_s = 0; int okc = 0;
        for (int tr = 0; tr < trials; tr++) {
            // lose lost_n source symbols, receive rest + all repairs
            std::vector<int> lost = rand_subset(K, lost_n);
            std::vector<char> islost(K, 0);
            for (int x : lost) islost[x] = 1;
            std::vector<int> esi; std::vector<char*> data;
            for (int i = 0; i < K; i++) if (!islost[i]) { esi.push_back(i); data.push_back(src[i]); }
            for (int i = 0; i < R; i++) { esi.push_back(K + i); data.push_back((char*)repairs[i]->data); }
            auto a = std::chrono::steady_clock::now();
            okc += try_decode(K, T, src, esi, data.data(), repairs, lost);
            auto b = std::chrono::steady_clock::now();
            dec_s += std::chrono::duration<double>(b - a).count();
        }
        printf("timing K=%d T=%d R=%d lost=%d trials=%d decode-ok=%d/%d "
               "mean-decode %.4f s (%.2f MB/s)\n",
               K, T, R, lost_n, trials, okc, trials,
               dec_s / trials, (double)K * T / (dec_s / trials) / 1e6);
        return 0;
    }

    if (mode == "overhead") {
        int trials = atoi(argv[5]);
        uint64_t seed = strtoull(argv[6], nullptr, 10);
        sm_state = seed;
        const int extras[] = {0, 1, 2, 3, 5};
        printf("# overhead-curve K=%d T=%d sent=%d trials=%d seed=%llu\n",
               K, T, K + R, trials, (unsigned long long)seed);
        for (int e : extras) {
            int recv_n = K + e;
            if (recv_n > K + R) continue;
            int okc = 0;
            for (int tr = 0; tr < trials; tr++) {
                std::vector<int> got = rand_subset(K + R, recv_n);
                std::vector<char*> data; data.reserve(recv_n);
                std::vector<char> islost(K, 0);
                std::vector<int> lost;
                for (int i = 0; i < K; i++) islost[i] = 1;
                for (int id : got) {
                    if (id < K) { data.push_back(src[id]); islost[id] = 0; }
                    else data.push_back((char*)repairs[id - K]->data);
                }
                for (int i = 0; i < K; i++) if (islost[i]) lost.push_back(i);
                okc += try_decode(K, T, src, got, data.data(), repairs, lost);
            }
            printf("recv K+%d: %d/%d = %.4f\n", e, okc, trials, (double)okc / trials);
            fflush(stdout);
        }
        return 0;
    }

    fprintf(stderr, "unknown mode %s\n", mode.c_str());
    return 2;
}
