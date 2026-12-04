/* chase_cuda.h - CUDA Chase-1 scan for deep repair (t=8, -e4).
 *
 * GPU mirror of bch_chase1_block (bch.c) for one block: one CUDA
 * thread per trial position runs Berlekamp-Massey + the
 * lambda-splits test; a second kernel runs the Chien search in
 * parallel for the few survivors; the host verifies each by the
 * syndrome-zero check (exactly equivalent to the CPU's
 * zero-remainder check: syndrome zero iff remainder zero, since
 * the syndrome's roots close under conjugation to the generator).
 *
 * Candidate order reproduces the CPU's: suspects first in order,
 * then ascending positions skipping suspects. Counts (trials,
 * split_pass, codewords) use the same definitions as
 * bch_chase_stats_t, so results are directly comparable.
 */
#ifndef LZPLY_CHASE_CUDA_H
#define LZPLY_CHASE_CUDA_H

#include <stddef.h>
#include <stdint.h>
#include "bch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 if a CUDA device is present, 0 otherwise. */
int chase_cuda_available(void);

/* Chase-1 for one block on the GPU (t=8 only; returns -2 for other t
 * or when CUDA is unavailable/fails). Same candidate contract as
 * bch_chase1_block: returns the number of distinct candidate blocks
 * in `cands` (each data_len bytes, 0..max_cands), or -1 on bad
 * input. `suspects` may be NULL (with nsuspects 0). Stats are the
 * same counts as bch_chase_stats_t. */
int chase_cuda_scan1(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     long *trials_out, long *split_pass_out,
                     long *codewords_out);

#ifdef __cplusplus
}
#endif

#endif /* LZPLY_CHASE_CUDA_H */
