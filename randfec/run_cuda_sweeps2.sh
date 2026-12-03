#!/bin/bash
# Phase 2 CUDA sweeps, round 2 (after the n>64 syndrome fix).
cd /root/lzply/randfec || exit 1
run() { local name="$1"; shift; ./cuda_dmin sweep "$@" > "results/cuda-$name.log" 2>&1; }
run sweep-128r24t2 128 24 2 1000000 0x1111 results/cuda-sweep-128r24t2.txt &
run sweep-96r24t2   96 24 2 1000000 0x2222 results/cuda-sweep-96r24t2.txt &
run sweep-96r32t3   96 32 3 1000000 0x4444 results/cuda-sweep-96r32t3.txt &
run sweep-128r16t2 128 16 2 1000000 0x6666 results/cuda-sweep-128r16t2.txt &
run sweep-128r16t3 128 16 3 1000000 0x7777 results/cuda-sweep-128r16t3.txt &
run sweep-128r32t3 128 32 3 1000000 0x8888 results/cuda-sweep-128r32t3.txt &
./cuda_dmin cpu 128 24 2 2000 0x1111 > results/cuda-cpu-128r24t2.log 2>&1 &
./cuda_dmin cpu 96 24 2 2000 0x2222 > results/cuda-cpu-96r24t2.log 2>&1 &
./cuda_dmin cpu 96 32 3 500 0x4444 > results/cuda-cpu-96r32t3.log 2>&1 &
./cuda_dmin cpu 64 16 2 20000 0x5555 > results/cuda-cpu-64r16t2.log 2>&1 &
wait
echo "ALL CUDA SWEEPS ROUND 2 DONE $(date -u +%FT%TZ)"
