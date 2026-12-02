/* rs.h - Reed-Solomon error correction for lz_rs (LZRS v1).
 *
 * RS(255, 255-p) over GF(2^8), primitive polynomial 0x11D, primitive
 * element alpha = 2, first consecutive root fcr = 0, i.e. the
 * generator is g(x) = prod_{i=0}^{p-1} (x - alpha^i). Systematic
 * encoding: codeword = data || parity, first byte = highest-degree
 * coefficient. A block corrects up to p/2 symbol (byte) errors.
 *
 * Blocks are shortened: the last block of a buffer holds fewer than
 * k = 255-p data bytes; it is encoded as if zero-padded to k bytes,
 * but only the data bytes present plus the p parity bytes are stored.
 * The decoder reconstructs the zero pad (those symbols were never
 * stored, so they cannot be corrupt) and, after correction, checks
 * the pad is still zero -- a miscorrection that flips a pad symbol
 * is rejected outright.
 *
 * The codec is self-contained: encoder and decoder share the same
 * generator, so no external RS implementation is needed. A wrong
 * decode that slips past the syndrome check is still caught by the
 * SHA-256 check in lzrs_entry_decode -- no data is ever returned
 * unless it hashes correctly, exactly like the BCH two-pass rule.
 */
#ifndef LZRS_RS_H
#define LZRS_RS_H

#include <stddef.h>
#include <stdint.h>

#define RS_N 255                /* codeword length (symbols) */
#define RS_MAX_PARITY 32        /* level 4 */

/* -r level -> parity symbols per 255-byte block. 0 -> 0 (no RS),
 * 1 -> 8, 2 -> 16, 3 -> 24, 4 -> 32. Returns -1 for an invalid
 * level. Correctable symbol errors per block = parity/2. */
int rs_parity_for_level(int level);

/* Data symbols per block for this parity: 255 - parity. */
int rs_data_per_block(int parity);

/* Total stored bytes for a buffer of len data bytes (all blocks).
 * 0 when len == 0. */
size_t rs_encoded_len(size_t len, int parity);

/* Encode one block: data_len <= rs_data_per_block(parity). out must
 * hold data_len + parity bytes (data, then parity). Returns 0 on
 * success, -1 on a bad parity or an oversize block. */
int rs_encode_block(const uint8_t *data, size_t data_len,
                    int parity, uint8_t *out);

/* Decode one block: in_len must equal data_len + parity. out must
 * hold data_len bytes. Returns 0 on success, -1 if uncorrectable
 * (or if the zero pad of a shortened block came back nonzero, i.e.
 * a miscorrection). *corrected (if non-NULL) = number of symbols
 * corrected. */
int rs_decode_block(const uint8_t *in, size_t in_len, size_t data_len,
                    int parity, uint8_t *out, int *corrected);

/* Encode a whole buffer (splits into blocks of rs_data_per_block).
 * out must hold rs_encoded_len(len, parity) bytes. Returns the
 * stored length. */
size_t rs_encode(const uint8_t *data, size_t len, int parity,
                 uint8_t *out);

/* Decode a whole buffer: data_len is the original data length.
 * Returns 0 on success, -1 if any block is uncorrectable or the
 * lengths do not match. *corrected (if non-NULL) = total symbols
 * corrected across blocks. */
int rs_decode(const uint8_t *in, size_t in_len, size_t data_len,
              int parity, uint8_t *out, int *corrected);

#endif /* LZRS_RS_H */
