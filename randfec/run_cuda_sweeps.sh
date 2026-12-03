#!/bin/bash
# Phase 2 CUDA sweeps: 1M random cyclic candidates each, d_min certified.
cd /root/lzply/randfec || exit 1
run() { # name args...
    local name="$1"; shift
    ./cuda_dmin sweep "$@" > "results/cuda-$name.log" 2>&1
}
run sweep-128r24t2 128 24 2 1000000 0x1111 results/cuda-sweep-128r24t2.txt &
run sweep-96r24t2   96 24 2 1000000 0x2222 results/cuda-sweep-96r24t2.txt &
run sweep-64r32t3   64 32 3 1000000 0x3333 results/cuda-sweep-64r32t3.txt &
run sweep-96r32t3   96 32 3 1000000 0x4444 results/cuda-sweep-96r32t3.txt &
run sweep-64r16t2   64 16 2 1000000 0x5555 results/cuda-sweep-64r16t2.txt &
./cuda_dmin cpu 128 24 2 2000 0x1111 > results/cuda-cpu-128r24t2.log 2>&1 &
./cuda_dmin cpu 64 32 3 2000 0x3333 > results/cuda-cpu-64r32t3.log 2>&1 &
./cuda_dmin cpu 96 32 3 2000 0x4444 > results/cuda-cpu-96r32t3.log 2>&1 &
wait
echo "ALL CUDA SWEEPS DONE $(date -u +%FT%TZ)"
