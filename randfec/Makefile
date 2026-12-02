randfec: randfec.c
	gcc -O2 -std=c11 -Wall -Wextra -march=native -o randfec randfec.c -lm

selftest: randfec
	./randfec selftest

baseline: randfec
	./randfec baseline

clean:
	rm -f randfec

.PHONY: selftest baseline clean
