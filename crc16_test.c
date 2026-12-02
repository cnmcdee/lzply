/* crc16_test.c - unit test for crc16_of (CRC-16/CCITT-FALSE).
 *
 * Checks the standard test vectors (empty -> 0xFFFF,
 * "123456789" -> 0x29B1, "A" -> 0xB915), single-bit sensitivity
 * (flipping any one bit of a buffer changes the CRC), and a
 * cross-check against an independent bit-by-bit reference
 * implementation on random buffers.
 *
 * Usage: ./crc16_test [seed]
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdint.h>
#include "lzply_lib.h"

static int fails = 0;
static int checks = 0;
#define CHECK(cond, ...) do { \
    checks++; \
    if (!(cond)) { fails++; printf("FAIL: " __VA_ARGS__); printf("\n"); } \
} while (0)

static uint64_t rng_state = 0xabcdef123456789ULL;
static uint64_t xr(void)
{
    rng_state ^= rng_state << 13;
    rng_state ^= rng_state >> 7;
    rng_state ^= rng_state << 17;
    return rng_state;
}

/* Independent reference: bit-by-bit CRC-16/CCITT-FALSE. */
static uint16_t crc16_ref(const uint8_t *p, size_t n)
{
    uint16_t c = 0xFFFFu;
    size_t i;
    int b;
    for (i = 0; i < n; i++) {
        c ^= (uint16_t)((uint16_t)p[i] << 8);
        for (b = 0; b < 8; b++)
            c = (c & 0x8000u) ? (uint16_t)((c << 1) ^ 0x1021u)
                              : (uint16_t)(c << 1);
    }
    return c;
}

int main(int argc, char **argv)
{
    if (argc > 1)
        rng_state = strtoull(argv[1], NULL, 0) ^ 0x9e3779b97f4a7c15ULL;

    /* Standard vectors. */
    CHECK(crc16_of(NULL, 0) == 0xFFFF, "empty -> 0xFFFF (got %04x)",
          (unsigned)crc16_of(NULL, 0));
    CHECK(crc16_of((const uint8_t *)"123456789", 9) == 0x29B1,
          "\"123456789\" -> 0x29B1 (got %04x)",
          (unsigned)crc16_of((const uint8_t *)"123456789", 9));
    CHECK(crc16_of((const uint8_t *)"A", 1) == 0xB915,
          "\"A\" -> 0xB915 (got %04x)",
          (unsigned)crc16_of((const uint8_t *)"A", 1));

    /* Cross-check against the bit-by-bit reference on random
     * buffers of many lengths (including 0, 1, and odd sizes). */
    {
        static const size_t lens[] = { 0, 1, 2, 3, 7, 8, 15, 16, 31, 64,
                                       100, 257, 1000, 4096 };
        size_t li;
        for (li = 0; li < sizeof(lens) / sizeof(lens[0]); li++) {
            size_t n = lens[li];
            uint8_t *buf = malloc(n ? n : 1);
            size_t i;
            for (i = 0; i < n; i++)
                buf[i] = (uint8_t)(xr() & 0xff);
            CHECK(crc16_of(buf, n) == crc16_ref(buf, n),
                  "ref mismatch len %zu: table %04x ref %04x",
                  n, (unsigned)crc16_of(buf, n),
                  (unsigned)crc16_ref(buf, n));
            free(buf);
        }
    }

    /* Single-bit sensitivity: flipping any one bit of a buffer
     * must change the CRC (a CRC that ignores a bit is broken). */
    {
        uint8_t buf[64];
        size_t i;
        int b;
        for (i = 0; i < sizeof buf; i++)
            buf[i] = (uint8_t)(xr() & 0xff);
        for (i = 0; i < sizeof buf; i++) {
            for (b = 0; b < 8; b++) {
                uint16_t before = crc16_of(buf, sizeof buf);
                uint16_t after;
                buf[i] ^= (uint8_t)(1u << b);
                after = crc16_of(buf, sizeof buf);
                buf[i] ^= (uint8_t)(1u << b);
                CHECK(before != after,
                      "bit flip at byte %zu bit %d did not change CRC",
                      i, b);
            }
        }
    }

    /* Determinism: same input, same output, twice. */
    {
        uint8_t buf[128];
        size_t i;
        for (i = 0; i < sizeof buf; i++)
            buf[i] = (uint8_t)(xr() & 0xff);
        CHECK(crc16_of(buf, sizeof buf) == crc16_of(buf, sizeof buf),
              "determinism");
    }

    printf("TOTAL: %d checks, %d fails\n", checks, fails);
    return fails ? 1 : 0;
}
