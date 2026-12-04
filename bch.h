/* bch.h - binary BCH error correction for lzply.
 *
 * Systematic shortened primitive BCH codes over GF(2), using the
 * 82 narrow-sense generator polynomials embedded in bch_polys.h
 * (parents N = 2^m - 1, m = 7..22, t in {1,2,4,8,16,32}).
 *
 * Bit convention (shared by encoder and decoder):
 *   A block holds D data bytes (k = 8*D data bits) and r parity bits.
 *   The codeword is n = k + r bits, stored data-first then parity,
 *   each byte MSB-first, with zero-bit padding to a byte boundary.
 *   The codeword polynomial c(x) has the first stored bit as the
 *   coefficient of x^(n-1) and the last as the coefficient of x^0.
 *   The encoder makes c(x) divisible by g(x): parity =
 *   (data_poly * x^r) mod g(x), i.e. the standard cyclic (CRC-style)
 *   remainder. The decoder recomputes that remainder (the syndrome);
 *   nonzero means errors, which Berlekamp-Massey + Chien search
 *   locate as bit flips. Binary BCH needs no magnitude step.
 *
 * The data capacity of one block is floor((N - r)/8) bytes; a blob
 * longer than that is split into blocks of that size. The decoder
 * reconstructs block boundaries from blob_size + the poly, so no
 * per-block length is stored.
 */
#ifndef LZPLY_BCH_H
#define LZPLY_BCH_H

#include <stddef.h>
#include <stdint.h>
#include "bch_polys.h"

/* Look up a polynomial by id (0x0001..0x0052). NULL if unknown. */
const bch_poly_t *bch_poly_by_id(uint16_t id);

/* Auto-pick: smallest parent m with a poly for (m,t) whose codeword can
 * hold `data_bytes` of data, i.e. N >= 8*data_bytes + t*m. Returns NULL
 * if no parent covers it (data too large for m=22 at this t). */
const bch_poly_t *bch_poly_for_data(size_t data_bytes, int t);

/* Max data bytes one block of this poly can hold: floor((N - r)/8). */
size_t bch_max_data(const bch_poly_t *p);

/* Stored (codeword) bytes for a block holding data_len data bytes:
 * ceil((8*data_len + r)/8). */
size_t bch_block_stored_len(size_t data_len, const bch_poly_t *p);

/* Total stored bytes for a whole blob of len data bytes (all blocks). */
size_t bch_encoded_len(size_t len, const bch_poly_t *p);

/* -e level -> t. 0 -> 0 (no ECC), 1 -> 1, 2 -> 2, 3 -> 4, 4 -> 8,
 * 5 -> 16, 6 -> 32, 7 -> 32. Returns -1 for an invalid level. */
int bch_t_for_level(int level);

/* Encode one block: data_len <= bch_max_data(p). out must hold
 * bch_block_stored_len(data_len, p) bytes. Returns 0 on success. */
int bch_encode_block(const uint8_t *data, size_t data_len,
                     const bch_poly_t *p, uint8_t *out);

/* Decode one block: in_len must equal bch_block_stored_len(data_len, p).
 * out must hold data_len bytes. Returns 0 on success, -1 if
 * uncorrectable. *corrected (if non-NULL) = number of bits corrected. */
int bch_decode_block(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *out, int *corrected);

/* Encode a whole blob (splits into blocks of bch_max_data). out must
 * hold bch_encoded_len(len, p) bytes. Returns the stored length. */
size_t bch_encode(const uint8_t *data, size_t len, const bch_poly_t *p,
                  uint8_t *out);

/* Decode a whole blob: orig_len is the data length (blob_size). Returns
 * 0 on success, -1 if any block is uncorrectable. *corrected (if
 * non-NULL) = total bits corrected across blocks. */
int bch_decode(const uint8_t *in, size_t len, size_t orig_len,
               const bch_poly_t *p, uint8_t *out, int *corrected);

/* Two-pass silent repair (pass 2): maximum candidate decodings
 * returned by bch_decode_block_candidates / bch_decode_candidates.
 * Candidates are NOT hash-verified; the caller must verify each
 * (e.g. SHA-256) and use the first that passes. */
#define BCH_PASS2_MAX_CANDS 16

/* Pass-2 recovery for one block: fills `cands` (each data_len bytes)
 * with up to max_cands candidate decoded blocks. Returns the number
 * of candidates (0..max_cands), or -1 on bad input. Method: residual-BM
 * (reconstruct the true error set from the pass-1 positions plus the
 * residual syndrome), then a bounded flip-and-redecode fallback.
 * Candidates are NOT verified; the caller must check each. */
int bch_decode_block_candidates(const uint8_t *in, size_t in_len,
                                size_t data_len, const bch_poly_t *p,
                                uint8_t *cands, int max_cands);

/* Pass-2 recovery for a whole blob: fills `cands` (each orig_len bytes)
 * with up to max_cands candidate decoded blobs. Returns the number of
 * candidates (0..max_cands), or -1 on bad input. Blocks that decode
 * cleanly in pass 1 keep their pass-1 result; blocks that fail pass 1
 * (or, when none fail, each block in turn -- the hash failed, so one
 * miscorrected) are retried with bch_decode_block_candidates, one
 * block varied at a time. Candidates are NOT verified; the caller
 * must check each. */
int bch_decode_candidates(const uint8_t *in, size_t len, size_t orig_len,
                          const bch_poly_t *p, uint8_t *cands,
                          int max_cands);

/* Brute-force remainder (bit-by-bit long division), used by the unit
 * test to cross-check the table-driven encoder. rem_out must hold
 * (r+7)/8 bytes; returns 0 on success. */
int bch_remainder_bruteforce(const uint8_t *data, size_t data_len,
                             const bch_poly_t *p, uint8_t *rem_out);

/* ------------------------------------------------------------------ */
/* Deep repair: Chase / list decoding past t (lzply_deep_repair).      */
/*                                                                     */
/* The standard decoder corrects up to t bit errors per block. Past    */
/* t it fails or miscorrects. The Chase levels below recover data      */
/* past t by trial flips, verified against an external oracle (the     */
/* caller CRC16/SHA-256-checks every candidate; nothing here is ever   */
/* returned as "the" answer).                                          */
/*                                                                     */
/* Method. Flipping one bit at position p changes the syndrome by      */
/* the column col(p): S_j ^= alpha^(j*(n-1-p)), j = 1..2t. A trial     */
/* flip is GOOD (it hit a true error, leaving t errors) iff the        */
/* Berlekamp-Massey locator for the flipped syndrome splits            */
/* completely over GF(2^m) with all roots at in-range positions and    */
/* the corrected word has zero remainder. The splitting test is a      */
/* gcd with x^(2^m) - x (m repeated squarings mod the locator): it     */
/* costs O(m*t^2) field operations per trial, versus O(n*t) for a      */
/* full Chien search, so it filters the trials cheaply and Chien       */
/* runs only for the rare survivors (a random degree-L locator         */
/* splits with probability ~1/L!).                                     */
/*                                                                     */
/* Bounds (all documented, all enforced):                             */
/*   chase1: at most nbits trials (one per codeword bit position),     */
/*     suspects first, then an exhaustive ascending scan.              */
/*   chase2: pairs (s, q) with s from a bounded first-element list    */
/*     (the suspect set, then ascending bit positions, at most         */
/*     BCH_CHASE2_FIRST_MAX entries) and q over all positions, plus    */
/*     pairs within the suspect set: at most                          */
/*     BCH_CHASE2_FIRST_MAX*nbits + 496 trials.                        */
/*   candidates: at most BCH_CHASE_MAX_CANDS distinct decoded blocks  */
/*     per call. A wall-clock deadline (monotonic seconds, < 0 =       */
/*     none) stops a scan early; stats.partial says so, and            */
/*     stats.trials says how far the scan got.                         */
/*                                                                     */
/* "Least-reliable bits": with hard-decision input there is no         */
/* channel reliability, so suspicion comes from the decoder itself:    */
/* the Chien roots of the failed decode, the residual-BM difference    */
/* set, and their neighbours. Those positions are tried first          */
/* (chase1 phase A). For chase2 they head the first-element list,      */
/* followed by a positional prefix, because the failed decode's        */
/* roots provably do NOT overlap the true errors for random            */
/* patterns: the failed decode's root set and the true error set       */
/* have the same syndrome, so they differ by a codeword of weight      */
/* >= 2t+1, which forces zero overlap when the failed decode           */
/* returns a full root set. A suspect is therefore no more likely      */
/* than any other position to be a true error, and chase2's            */
/* recovery rate scales with the size of the first-element list:       */
/* roughly 1 - (1 - (t+2)/nbits)^F for F first elements on a           */
/* weight-(t+2) pattern. The list is what buys the rate.               */
/* ------------------------------------------------------------------ */

/* Syndrome S_1..S_2t of the received word (for the CUDA Chase scan).
 * Returns 0 with S filled, 1 if the remainder is zero (clean word),
 * -1 on bad input. S must hold 2*t uint32_t. */
int bch_block_syndrome(const uint8_t *in, size_t in_len, size_t data_len,
                       const bch_poly_t *p, uint32_t *S);

/* Maximum distinct candidate blocks returned per chase call. */
#define BCH_CHASE_MAX_CANDS 64
/* Maximum suspect positions considered by chase2. */
#define BCH_CHASE_MAX_SUSPECTS 32
/* Maximum first elements in a chase2 pair scan (suspects, then a
 * positional prefix). Trial count is bounded by this times nbits. */
#define BCH_CHASE2_FIRST_MAX 128

typedef struct {
    long trials;         /* BM runs (one per trial flip / flip pair) */
    long split_pass;     /* trials whose locator splits over GF(2^m) */
    long codewords;      /* trials yielding a valid (zero-remainder) codeword */
    long candidates;     /* distinct candidate blocks returned */
    int partial;         /* scan stopped early (deadline hit) */
} bch_chase_stats_t;

/* Monotonic seconds (CLOCK_MONOTONIC), for repair time budgets. */
double bch_now(void);

/* Suspect positions for a block the standard decoder failed on:
 * Chien roots of the failed decode, residual-BM difference
 * positions, and neighbours of the roots -- in that priority order,
 * deduplicated, capped at max_pos. Returns the count (0 when the
 * failed decode yields no usable positions). Does not modify `in`.
 * `pos` must hold max_pos entries. */
int bch_suspect_positions(const uint8_t *in, size_t in_len, size_t data_len,
                          const bch_poly_t *p, size_t *pos, int max_pos);

/* Chase-1 for one block: single-bit trial flips. Tries the suspect
 * positions first (in order), then every other bit position in
 * ascending order. Returns the number of distinct candidate decoded
 * blocks in `cands` (each data_len bytes, 0..max_cands), or -1 on
 * bad input. Returns 0 when the standard decoder already succeeds
 * (nothing to chase). `suspects` may be NULL (with nsuspects 0).
 * `deadline` is an absolute bch_now() time, or < 0 for no deadline.
 * Stats are zeroed on entry (NULL is allowed). */
int bch_chase1_block(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     bch_chase_stats_t *stats, double deadline);

/* Chase-2 for one block: two-bit trial flips. First all pairs within
 * the suspect set, then (first-element, any-position) pairs where
 * the first element ranges over a bounded list: the suspects, then
 * ascending bit positions, capped at BCH_CHASE2_FIRST_MAX entries.
 * Same return contract as bch_chase1_block. `suspects` may be NULL
 * (with nsuspects 0); the positional prefix still runs. */
int bch_chase2_block(const uint8_t *in, size_t in_len, size_t data_len,
                     const bch_poly_t *p, uint8_t *cands, int max_cands,
                     const size_t *suspects, int nsuspects,
                     bch_chase_stats_t *stats, double deadline);

#endif /* LZPLY_BCH_H */
