/* rans.h - rANS entropy coder shared by the lzply experiments.
 * 12-bit probabilities (scale 4096), 23-bit renormalisation window.
 * Two layers:
 *   - stream layer: rans_freq / rans_encode_raw / rans_decode_raw work
 *     on a raw byte stream with a caller-supplied freq table (for
 *     multi-stream coders, e.g. LZ token streams).
 *   - file layer: rans_encode / rans_decode wrap one stream with a
 *     header (magic "RANS", u32 orig_len, 256 x u16 freq table).
 */
#ifndef EXP_RANS_H
#define EXP_RANS_H
#include <stddef.h>
#include <stdint.h>

#define RANS_PROB_BITS 12
#define RANS_PROB_SCALE (1u << RANS_PROB_BITS)
#define RANS_L (1u << 23)

/* Count + normalise frequencies of `in` to sum RANS_PROB_SCALE.
 * Symbols present get >= 1. */
void rans_freq(const uint8_t *in, size_t n, uint16_t *freq /*[256]*/);

/* Encode `in` with `freq`; `out` must hold 2*n + 64 bytes. Returns
 * bytes written. */
size_t rans_encode_raw(const uint8_t *in, size_t n, const uint16_t *freq,
                       uint8_t *out);

/* Decode `in_len` bytes into `out` (out_len bytes). Returns 0 ok, -1 bad. */
int rans_decode_raw(const uint8_t *in, size_t in_len, const uint16_t *freq,
                    uint8_t *out, size_t out_len);

/* Whole-file wrap: mallocs *out. Returns 0 ok, -1 bad. */
int rans_encode(const uint8_t *in, size_t n, uint8_t **out, size_t *out_len);
int rans_decode(const uint8_t *in, size_t n, uint8_t **out, size_t *out_len);

#endif

/* General-alphabet layer (uint16_t symbols, nsym <= 1024): for token
 * streams such as literal/length (286 symbols) and distance (21). */
void rans_freq_n(const uint16_t *in, size_t n, int nsym, uint16_t *freq);
size_t rans_encode_raw_n(const uint16_t *in, size_t n, const uint16_t *freq,
                         int nsym, uint8_t *out /* 2*n+64 */);
int rans_decode_raw_n(const uint8_t *in, size_t in_len, const uint16_t *freq,
                      int nsym, uint16_t *out, size_t out_len);
