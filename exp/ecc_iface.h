/* ecc_iface.h - generic error-correction codec interface for the lzply
 * experiments harness (exp/). Every family under test implements this
 * interface so bench.c measures them all the same way: encode a blob,
 * corrupt the stored bytes, decode, and check exact recovery (SHA-256).
 *
 * A codec is a whole-blob transform: encode(data) -> stored bytes,
 * decode(stored) -> data or failure. Block structure inside is the
 * codec's business; the harness only sees blob in / blob out.
 */
#ifndef EXP_ECC_IFACE_H
#define EXP_ECC_IFACE_H

#include <stddef.h>
#include <stdint.h>

typedef struct ecc_codec ecc_codec_t;
struct ecc_codec {
    const char *name;   /* short id, e.g. "bch-t32" (used in CSV output) */
    const char *desc;   /* human-readable description */
    size_t block_data;  /* nominal data bytes per code block (0 = whole blob) */
    /* encode data[0..len) -> malloc'd *out; return stored length, 0 on error.
       Sets c->overhead = stored/len - 1. */
    size_t (*encode)(ecc_codec_t *c, const uint8_t *data, size_t len,
                     uint8_t **out);
    /* decode stored[0..slen) -> out[0..orig_len); 0 = exact recovery,
       -1 = failure. *corrected = bits/symbols corrected if known, else -1. */
    int (*decode)(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                  size_t orig_len, uint8_t *out, long *corrected);
    /* Optional second-chance recovery: given the expected SHA-256 of the
       original data, try harder (e.g. BCH pass-2 candidates) and use the
       first candidate that verifies. 0 = rescued, -1 = not. May be NULL. */
    int (*recover_verified)(ecc_codec_t *c, const uint8_t *stored,
                            size_t slen, size_t orig_len,
                            const uint8_t want_sha[32], uint8_t *out);
    double overhead;    /* from the last encode() call */
    void (*destroy)(ecc_codec_t *c);
    void *priv;
};

#endif /* EXP_ECC_IFACE_H */
