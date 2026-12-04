/* bch_cuda_stub.c - CPU-only fallback for the CUDA BCH entry points.
 *
 * Defines the three symbols bch.c references (bch_cuda_available,
 * bch_cuda_encode, bch_cuda_decode) for builds without nvcc, so a
 * CPU-only link always resolves. The stub reports "no GPU": the
 * caller in bch.c then takes the CPU path, exactly as it does when
 * a CUDA build is present but no device is found.
 *
 * This exists because the weak-symbol fallback it replaces does not
 * work on macOS: bch.c declares these functions
 * __attribute__((weak)), expecting them to resolve to NULL when no
 * CUDA object is linked. GNU ld does that; macOS ld64 does not --
 * a weak declaration is a weak definition, not a weak import, so
 * the link fails with undefined _bch_cuda_available/_encode/_decode
 * symbols. Defining the symbols outright removes all reliance on
 * linker-specific weak-symbol behaviour, on every platform.
 *
 * The stub is built only when nvcc is absent (see the Makefile:
 * CUDA_STUB_OBJ is empty whenever CUDA_OBJ is set), so the symbols
 * are defined exactly once in every build.
 */
#include <stddef.h>
#include <stdint.h>

#include "bch.h"
#include "bch_cuda.h"

int bch_cuda_available(void)
{
    return 0;
}

size_t bch_cuda_encode(const uint8_t *data, size_t len,
                       const bch_poly_t *p, uint8_t *out)
{
    (void)data;
    (void)len;
    (void)p;
    (void)out;
    return 0;
}

int bch_cuda_decode(const uint8_t *in, size_t len, size_t orig_len,
                    const bch_poly_t *p, uint8_t *out, int *corrected)
{
    (void)in;
    (void)len;
    (void)orig_len;
    (void)p;
    (void)out;
    (void)corrected;
    return -2;
}
