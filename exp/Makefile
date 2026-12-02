# exp/Makefile - build the ECC experiments harness (bench).
# Links the real lzply BCH + SHA-256 from the repo root.
CC ?= gcc
CFLAGS ?= -O2 -Wall -Wextra -march=native
CPPFLAGS ?= -I. -I..

SRCS = bench.c bch_wrap.c interleave.c ldpc.c polar.c uep.c \
       ../bch.c ../sha256.c
OBJS = $(SRCS:.c=.o)

bench: $(OBJS)
	$(CC) $(CFLAGS) -o $@ $(OBJS) -lm

ldpc_diag: ldpc_diag.c ldpc.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ ldpc_diag.c ldpc.c -lm

pass2_diag: pass2_diag.c ../bch.c ../sha256.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ pass2_diag.c ../bch.c ../sha256.c -lm

uep_diag: uep_diag.c uep.c bch_wrap.c ../bch.c ../sha256.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -o $@ uep_diag.c uep.c bch_wrap.c ../bch.c ../sha256.c -lm

%.o: %.c
	$(CC) $(CFLAGS) $(CPPFLAGS) -c $< -o $@

clean:
	rm -f bench ldpc_diag pass2_diag uep_diag $(OBJS)

.PHONY: clean
