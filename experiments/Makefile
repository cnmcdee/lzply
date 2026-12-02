# experiments/Makefile - prototypes for the lzply compression research.
# Built with max cores via -j; each tool is standalone: `tool c in out`,
# `tool d in out`. Shared rANS core in rans.o.
CC = gcc
CFLAGS = -O3 -Wall -Wextra -march=native
LDLIBS = -llz -lm

TOOLS = rans_tool lzrans bwt ppm dict bchcheck
all: $(TOOLS)

rans.o: rans.c rans.h
	$(CC) $(CFLAGS) -c -o $@ rans.c

rans_tool: rans_tool.o rans.o
	$(CC) $(CFLAGS) -o $@ rans_tool.o rans.o

lzrans.o: lzrans.c rans.h
	$(CC) $(CFLAGS) -c -o $@ lzrans.c

lzrans: lzrans.o rans.o
	$(CC) $(CFLAGS) -o $@ lzrans.o rans.o

bwt.o: bwt.c rans.h
	$(CC) $(CFLAGS) -c -o $@ bwt.c

bwt: bwt.o rans.o
	$(CC) $(CFLAGS) -o $@ bwt.o rans.o

ppm.o: ppm.c
	$(CC) $(CFLAGS) -c -o $@ ppm.c

ppm: ppm.o
	$(CC) $(CFLAGS) -o $@ ppm.o $(LDLIBS)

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
