/* chase_cuda_stub.c - CPU-only fallback for the CUDA Chase-1 entry points.
 *
 * Defines the two symbols deep_repair.c references (chase_cuda_available,
 * chase_cuda_scan1) for builds without nvcc, so a CPU-only link always
 * resolves. The stub reports "no GPU": the caller in deep_repair.c then
 * takes the CPU Chase-1 path, exactly as it does when a CUDA build is
 * present but no device is found.
 *
 * This exists for the same reason as bch_cuda_stub.c: the weak-symbol
 * fallback it replaces does not work on macOS. deep_repair.c declares
 * these functions __attribute__((weak)), expecting them to resolve to
 * NULL when no CUDA object is linked. GNU ld does that; macOS ld64
 * does not -- a weak declaration is a weak definition, not a weak
 * import, so the link fails with undefined _chase_cuda_available /
 * _chase_cuda_scan1 symbols (run 7 on main, both arm64 and x86_64).
 * Defining the symbols outright removes all reliance on
 * linker-specific weak-symbol behaviour, on every platform.
 *
 * The stub is built only when nvcc is absent (see the Makefile:
 * CUDA_STUB_OBJ is empty whenever CHASE_CUDA_OBJ is set), so the
 * symbols are defined exactly once in every build.
 */
#include <stddef.h>
#include <stdint.h>

#include "bch.h"
#include "chase_cuda.h"

int chase_cuda_available(void)
{
    return 0;
}

int chase_cuda_scan1(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     long *trials_out, long *split_pass_out,
                     long *codewords_out)
{
    (void)in;
    (void)in_len;
    (void)data_len;
    (void)p;
    (void)cands;
    (void)max_cands;
    (void)suspects;
    (void)nsuspects;
    (void)trials_out;
    (void)split_pass_out;
    (void)codewords_out;
    return -2;
}
