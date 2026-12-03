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
