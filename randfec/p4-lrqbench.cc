// lrq_bench.cc — M2.2 libRaptorQ cross-check bench (RAW API, RFC 6330).
//
// Same protocol as rq_bench overhead mode, but with the canonical
// libRaptorQ implementation, to cross-check foxsen's decode-success
// curve with an independent implementation:
//   lrq_bench K T R trials seed
// K must be an exact RFC block size (e.g. 101, 1020); T multiple of 4.
// Sends K+R symbols; receives exactly K+e for e in {0,1,2,3,5} (random
// subset); success = decoder finishes with Error::NONE AND decoded
// bytes are byte-identical to the input. Reports mean decode time.
//
// Build (on hot_house):
//   g++ -O2 -std=c++11 -DEIGEN_MPL2_ONLY -I/usr/include/eigen3 \
//     -I/root/raptorq/libRaptorQ/src lrq_bench.cc -o lrq_bench \
//     /root/raptorq/libRaptorQ/build/lib/libRaptorQ.1.a \
//     /root/raptorq/libRaptorQ/build/librq_lz4_static.a -lpthread
#include "../src/RaptorQ/RaptorQ_v1_hdr.hpp"
#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cstdint>
#include <vector>

namespace RaptorQ = RaptorQ__v1;

static uint64_t sm_state;
static uint64_t sm_next() {
    uint64_t z = (sm_state += 0x9e3779b97f4a7c15ULL);
    z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
    z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
    return z ^ (z >> 31);
}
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

int main(int argc, char **argv) {
    if (argc < 6) {
        fprintf(stderr, "usage: lrq_bench K T R trials seed\n");
        return 2;
    }
    int K = atoi(argv[1]);
    int T = atoi(argv[2]);
    int R = atoi(argv[3]);
    int trials = atoi(argv[4]);
    sm_state = strtoull(argv[5], nullptr, 10);
    size_t mysize = (size_t)K * (size_t)T;

    RaptorQ::local_cache_size(5000000);

    // pick exact block size K
    RaptorQ::Block_Size block = RaptorQ::Block_Size::Block_10;
    bool found = false;
    for (auto blk : *RaptorQ::blocks) {
        if (static_cast<uint16_t>(blk) == K) { block = blk; found = true; break; }
    }
    if (!found) { fprintf(stderr, "K=%d is not a valid RFC block size\n", K); return 2; }

    // input: deterministic PRNG bytes
    std::vector<uint8_t> input(mysize);
    for (size_t i = 0; i < mysize; i += 8) {
        uint64_t v = sm_next();
        size_t n = mysize - i < 8 ? mysize - i : 8;
        memcpy(&input[i], &v, n);
    }

    auto t0 = std::chrono::steady_clock::now();
    RaptorQ::Encoder<typename std::vector<uint8_t>::iterator,
                     typename std::vector<uint8_t>::iterator> enc(block, (uint16_t)T);
    if (enc.set_data(input.begin(), input.end()) != mysize) {
        fprintf(stderr, "set_data failed\n"); return 1;
    }
    uint16_t syms = enc.symbols();
    if (syms != K) { fprintf(stderr, "encoder symbols %u != K %d\n", syms, K); return 1; }
    if (!enc.compute_sync()) { fprintf(stderr, "compute_sync failed\n"); return 1; }
    auto t1 = std::chrono::steady_clock::now();
    double enc_s = std::chrono::duration<double>(t1 - t0).count();
    printf("# libRaptorQ encode K=%d T=%d R=%d: %.3f s (%.2f MB/s)\n",
           K, T, R, enc_s, (double)mysize / enc_s / 1e6);

    // collect all K+R symbols: (esi, bytes)
    std::vector<std::pair<uint32_t, std::vector<uint8_t>>> all;
    for (auto it = enc.begin_source(); it != enc.end_source(); ++it) {
        std::vector<uint8_t> d(T, 0);
        auto dit = d.begin();
        auto w = (*it)(dit, d.end());
        if (w != (uint16_t)T) { fprintf(stderr, "source sym short\n"); return 1; }
        all.emplace_back((*it).id(), std::move(d));
    }
    auto rep_it = enc.begin_repair();
    auto rep_end = enc.end_repair(enc.max_repair());
    for (int i = 0; i < R && rep_it != rep_end; ++rep_it, ++i) {
        std::vector<uint8_t> d(T, 0);
        auto dit = d.begin();
        auto w = (*rep_it)(dit, d.end());
        if (w != (uint16_t)T) { fprintf(stderr, "repair sym short\n"); return 1; }
        all.emplace_back((*rep_it).id(), std::move(d));
    }
    if ((int)all.size() != K + R) { fprintf(stderr, "collected %zu != K+R\n", all.size()); return 1; }

    using Decoder_type = RaptorQ::Decoder<
        typename std::vector<uint8_t>::iterator,
        typename std::vector<uint8_t>::iterator>;
    const int extras[] = {0, 1, 2, 3, 5};
    printf("# overhead-curve K=%d T=%d sent=%d trials=%d\n", K, T, K + R, trials);
    for (int e : extras) {
        int recv_n = K + e;
        if (recv_n > K + R) continue;
        int okc = 0;
        double dec_s = 0;
        for (int tr = 0; tr < trials; tr++) {
            std::vector<int> got = rand_subset(K + R, recv_n);
            Decoder_type dec(block, (uint16_t)T, Decoder_type::Report::COMPLETE);
            for (int gi : got) {
                auto &sym = all[gi];
                auto sit = sym.second.begin();
                auto err = dec.add_symbol(sit, sym.second.end(), sym.first);
                if (err != RaptorQ::Error::NONE && err != RaptorQ::Error::NOT_NEEDED) {
                    fprintf(stderr, "add_symbol err %d\n", (int)err); return 1;
                }
            }
            dec.end_of_input(RaptorQ::Fill_With_Zeros::NO);
            auto a = std::chrono::steady_clock::now();
            auto res = dec.wait_sync();
            auto b = std::chrono::steady_clock::now();
            dec_s += std::chrono::duration<double>(b - a).count();
            if (res.error != RaptorQ::Error::NONE) continue;
            std::vector<uint8_t> out(mysize, 0);
            auto oit = out.begin();
            auto dout = dec.decode_bytes(oit, out.end(), 0, 0);
            if (dout.written == mysize && memcmp(out.data(), input.data(), mysize) == 0)
                okc++;
        }
        printf("recv K+%d: %d/%d = %.4f  mean-decode %.4f s (%.2f MB/s)\n",
               e, okc, trials, (double)okc / trials,
               dec_s / trials, (double)mysize / (dec_s / trials) / 1e6);
        fflush(stdout);
    }
    return 0;
}
