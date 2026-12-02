/* uep.h - UEP codec plus the part-wise decode helper used by uep_diag. */
#ifndef EXP_UEP_H
#define EXP_UEP_H

#include "ecc_iface.h"

ecc_codec_t *uep_new(int crit_bytes, int t_hi, int t_lo);

/* Decode and report per-part success: bit 1 = critical prefix decoded,
   bit 2 = remainder decoded. Returns the bitmask (0..3). */
int uep_decode_parts(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                     size_t orig_len, uint8_t *out);

#endif /* EXP_UEP_H */
