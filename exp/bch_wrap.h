/* bch_wrap.h - constructors for the BCH baseline codecs (bch_wrap.c). */
#ifndef EXP_BCH_WRAP_H
#define EXP_BCH_WRAP_H

#include "ecc_iface.h"

ecc_codec_t *bch_ship_new(int t);
ecc_codec_t *bch_1k_new(int t);

#endif /* EXP_BCH_WRAP_H */
