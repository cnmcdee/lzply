# experiments/Makefile - prototypes for the lzply compression research.
# Built with max cores via -j; each tool is standalone: `tool c in out`,
# `tool d in out`. Shared rANS core in rans.o.
CC = gcc
CFLAGS = -O3 -Wall -Wextra -march=native
LDLIBS = -llz -lm

TOOLS = rans_tool dict bchcheck
all: $(TOOLS)

rans.o: rans.c rans.h
	$(CC) $(CFLAGS) -c -o $@ rans.c

rans_tool: rans_tool.o rans.o
	$(CC) $(CFLAGS) -o $@ rans_tool.o rans.o

dict.o: dict.c
	$(CC) $(CFLAGS) -c -o $@ dict.c

dict: dict.o
	$(CC) $(CFLAGS) -o $@ dict.o

bchcheck.o: bchcheck.c ../bch.h
	$(CC) $(CFLAGS) -I.. -c -o $@ bchcheck.c

bchcheck: bchcheck.o ../bch.o ../bch_polys.h
	$(CC) $(CFLAGS) -o $@ bchcheck.o ../bch.o

clean:
	rm -f $(TOOLS) *.o

.PHONY: all clean
