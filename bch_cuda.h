/* bch_cuda.h - CUDA BCH remainder for lzply.
 *
 * GPU fast path for the BCH remainder (bch_encode / bch_decode).
 * The remainder is GF(2)-linear, so parallel-CRC-style chunking
 * applies: split each block into 4096-byte chunks, compute each
 * chunk's partial remainder (zero initial state) on the GPU, then
 * combine with a precomputed advance-by-4096-bytes table
 * (Adv(S) = the state S advanced by 4096 zero bytes; built on the
 * device by repeated squaring from Adv_1).
 *
 * Chunking puts the short chunk FIRST in each block, so every combine
 * step advances by exactly 4096 bytes -- no arbitrary-length advance
 * table is ever needed.
 *
 * Encode is fully GPU (remainder per block -> parity bytes). Decode
 * uses the GPU remainder for the clean path (remainder zero -> copy
 * the data out); a block with a nonzero remainder falls back to the
 * CPU bch_decode_block (Berlekamp-Massey + Chien), so correction
 * behaviour is identical to the CPU path.
 *
 * All functions fall back gracefully: bch_cuda_encode returns 0 and
 * bch_cuda_decode returns -2 on any CUDA problem, and bch.c treats
 * those as "use the CPU path". bch_cuda_available() is 0 when no
 * CUDA device is present. A CPU-only build links bch_cuda_stub.c,
 * which defines these three functions to report "no GPU", so the
 * references always resolve. (bch.c also declares them
 * __attribute__((weak)) as a fallback for out-of-tree consumers;
 * the build itself does not rely on weak-symbol resolution, which
 * macOS ld64 does not provide for declarations.)
 */
#ifndef LZPLY_BCH_CUDA_H
#define LZPLY_BCH_CUDA_H

#include <stddef.h>
#include <stdint.h>
#include "bch.h"

#ifdef __cplusplus
extern "C" {
#endif

/* 1 if a CUDA device is present and usable, 0 otherwise. */
int bch_cuda_available(void);

/* Encode a whole blob on the GPU (same contract as bch_encode).
 * Returns the stored length, or 0 on any failure (caller: use CPU). */
size_t bch_cuda_encode(const uint8_t *data, size_t len,
                       const bch_poly_t *p, uint8_t *out);

/* Decode a whole blob on the GPU (same contract as bch_decode).
 * Returns 0 on success, -1 if any block is uncorrectable, -2 on an
 * internal/CUDA error (caller: fall back to the CPU path). */
int bch_cuda_decode(const uint8_t *in, size_t len, size_t orig_len,
                    const bch_poly_t *p, uint8_t *out, int *corrected);

#ifdef __cplusplus
}
#endif

#endif /* LZPLY_BCH_CUDA_H */
