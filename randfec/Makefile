randfec: randfec.c
	gcc -O2 -std=c11 -Wall -Wextra -march=native -o randfec randfec.c -lm

selftest: randfec
	./randfec selftest

baseline: randfec
	./randfec baseline

clean:
	rm -f randfec

.PHONY: selftest baseline clean

# Phase 2: decoder-centric Monte Carlo + GPU d_min search
p2: p2.c ../bch.c ../bch.h ../bch_polys.h
	gcc -O2 -std=c11 -Wall -Wextra -march=native -D_POSIX_C_SOURCE=200809L -o p2 p2.c ../bch.c -lm

cuda_dmin: cuda_dmin.cu
	/usr/local/cuda/bin/nvcc -O3 -std=c++17 -arch=sm_86 -o cuda_dmin cuda_dmin.cu

p3: p3.c ../bch.c ../bch.h ../bch_polys.h fit_params.h
	gcc -O2 -std=c11 -Wall -Wextra -march=native -D_POSIX_C_SOURCE=200809L -o p3 p3.c ../bch.c -lm

# Phase 2, Milestone 2.2: RaptorQ outer layer (foxsen real decode)
p4: p4.cc
	g++ -O2 -std=c++11 -Wall -Wextra -march=native -I/root/raptorq/foxsen -o p4 p4.cc /root/raptorq/foxsen/Encoder.cpp /root/raptorq/foxsen/Decoder.cpp /root/raptorq/foxsen/Generators.cpp /root/raptorq/foxsen/Helper.cpp /root/raptorq/foxsen/StdAfx.cpp /root/raptorq/foxsen/Symbol.cpp

rq_bench: p4-bench.cc
	g++ -O2 -std=c++11 -Wall -Wextra -march=native -I/root/raptorq/foxsen -o rq_bench p4-bench.cc /root/raptorq/foxsen/Encoder.cpp /root/raptorq/foxsen/Decoder.cpp /root/raptorq/foxsen/Generators.cpp /root/raptorq/foxsen/Helper.cpp /root/raptorq/foxsen/StdAfx.cpp /root/raptorq/foxsen/Symbol.cpp

lrq_bench: p4-lrqbench.cc
	g++ -O2 -std=c++11 -Wall -Wextra -march=native -DEIGEN_MPL2_ONLY -I/usr/include/eigen3 -I/root/raptorq/libRaptorQ/src -o lrq_bench p4-lrqbench.cc /root/raptorq/libRaptorQ/build/lib/libRaptorQ.1.a /root/raptorq/libRaptorQ/build/librq_lz4_static.a -lpthread

rs_erase_test: rs_erase_test.c
	gcc -O2 -std=c11 -Wall -Wextra -march=native -o rs_erase_test rs_erase_test.c

# Phase 2, Milestone 2.3: short-LDPC assessment (two builds, one source)
ldpc_test: ldpc_test.c ../bch.c ../bch.h ../bch_polys.h
	gcc -O2 -std=c11 -Wall -Wextra -march=native -D_POSIX_C_SOURCE=200809L -o ldpc_test ldpc_test.c ../bch.c -lm

ldpc_test64: ldpc_test.c ../bch.c ../bch.h ../bch_polys.h
	gcc -O2 -std=c11 -Wall -Wextra -march=native -D_POSIX_C_SOURCE=200809L -DLDPC_N=64 -DLDPC_R=16 -DLDPC_K=48 -DLDPC_DV=3 -DLDPC_DC=12 -o ldpc_test64 ldpc_test.c ../bch.c -lm
