/* uep.c - unequal error protection over small-block BCH.
 *
 * The blob is split into a critical prefix (the first C bytes -- the
 * lzip header and the start of the LZMA stream, where an error costs
 * the most) protected at BCH t_hi, and the remainder at t_lo, both
 * with m=13 small blocks. Stored = prefix_stored + rest_stored; the
 * split point is recomputed from C and orig_len, so no per-entry
 * metadata is needed beyond the codec parameters.
 *
 * Two things to know before judging it:
 *  - Exact recovery is dominated by the WEAK tier: UEP cannot beat
 *    uniform BCH at the same total overhead on whole-blob recovery,
 *    because the weak tier fails first. The fair comparison is
 *    t_lo == the uniform baseline t, with t_hi > t_lo costing only
 *    a little extra overhead (the prefix is short).
 *  - The win, if any, is graceful degradation: the prefix survives
 *    when the rest does not. That only helps lzply if it gains a
 *    salvage mode (today the entry SHA gates all-or-nothing
 *    extraction), so prefix survival is reported separately by
 *    uep_diag.c, not by bench.c.
 * Pass 2 is not wired: the recovery oracle is the whole-blob SHA,
 * which cannot verify a prefix candidate on its own.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ecc_iface.h"
#include "bch_wrap.h"
#include "uep.h"

typedef struct {
    ecc_codec_t *hi; /* bch1k-t{t_hi} */
    ecc_codec_t *lo; /* bch1k-t{t_lo} */
    int crit_bytes;
    int t_hi, t_lo;
} uep_priv_t;

/* Max data bytes per block under small-block BCH at t (pinned m=13
   poly, N=8191): floor((8191 - 13*t)/8). NOTE: this depends on t --
   971 for t=32 but 1010 for t=8. An earlier version hardcoded 971
   and broke every tier but t=32. */
static size_t bch1k_max_data(int t)
{
    return (8191 - (size_t)13 * (size_t)t) / 8;
}

/* Stored length of dlen data bytes under small-block BCH at t:
   blocks of bch1k_max_data(t) bytes, ceil((8*dlen + t*13)/8) stored
   each. (Mirrors bch_block_stored_len for the pinned m=13 poly.) */
static size_t bch1k_stored_len(size_t dlen, int t)
{
    size_t maxd = bch1k_max_data(t);
    size_t total = 0;
    size_t r = (size_t)t * 13;
    while (dlen > 0) {
        size_t b = dlen < maxd ? dlen : maxd;
        total += (8 * b + r + 7) / 8;
        dlen -= b;
    }
    return total;
}

static size_t uep_encode(ecc_codec_t *c, const uint8_t *data, size_t len,
                         uint8_t **out)
{
    uep_priv_t *p = (uep_priv_t *)c->priv;
    size_t clen = len < (size_t)p->crit_bytes ? len : (size_t)p->crit_bytes;
    uint8_t *hi = NULL, *lo = NULL;
    size_t hi_len = p->hi->encode(p->hi, data, clen, &hi);
    size_t lo_len = 0;
    if (hi_len)
        lo_len = p->lo->encode(p->lo, data + clen, len - clen, &lo);
    if (!hi_len || (len > clen && !lo_len)) {
        free(hi);
        free(lo);
        return 0;
    }
    uint8_t *buf = (uint8_t *)malloc(hi_len + lo_len);
    if (!buf) {
        free(hi);
        free(lo);
        return 0;
    }
    memcpy(buf, hi, hi_len);
    memcpy(buf + hi_len, lo, lo_len);
    free(hi);
    free(lo);
    c->overhead = len ? (double)(hi_len + lo_len) / (double)len - 1.0 : 0.0;
    *out = buf;
    return hi_len + lo_len;
}

int uep_decode_parts(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                     size_t orig_len, uint8_t *out)
{
    uep_priv_t *p = (uep_priv_t *)c->priv;
    size_t clen = orig_len < (size_t)p->crit_bytes
                      ? orig_len
                      : (size_t)p->crit_bytes;
    size_t hi_len = bch1k_stored_len(clen, p->t_hi);
    size_t lo_len = bch1k_stored_len(orig_len - clen, p->t_lo);
    if (hi_len + lo_len != slen)
        return 0;
    int mask = 0;
    long corr = -1;
    if (p->hi->decode(p->hi, stored, hi_len, clen, out, &corr) == 0)
        mask |= 1;
    if (p->lo->decode(p->lo, stored + hi_len, lo_len, orig_len - clen,
                      out + clen, &corr) == 0)
        mask |= 2;
    return mask;
}

static int uep_decode(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                      size_t orig_len, uint8_t *out, long *corrected)
{
    (void)corrected;
    return uep_decode_parts(c, stored, slen, orig_len, out) == 3 ? 0 : -1;
}

static void uep_destroy(ecc_codec_t *c)
{
    uep_priv_t *p = (uep_priv_t *)c->priv;
    if (p->hi)
        p->hi->destroy(p->hi);
    if (p->lo)
        p->lo->destroy(p->lo);
    free(p);
    free((void *)c->name);
    free(c);
}

ecc_codec_t *uep_new(int crit_bytes, int t_hi, int t_lo)
{
    ecc_codec_t *hi = bch_1k_new(t_hi);
    ecc_codec_t *lo = bch_1k_new(t_lo);
    if (!hi || !lo) {
        if (hi)
            hi->destroy(hi);
        if (lo)
            lo->destroy(lo);
        return NULL;
    }
    ecc_codec_t *c = (ecc_codec_t *)calloc(1, sizeof(*c));
    uep_priv_t *p = (uep_priv_t *)calloc(1, sizeof(*p));
    if (!c || !p) {
        free(c);
        free(p);
        hi->destroy(hi);
        lo->destroy(lo);
        return NULL;
    }
    char *name = (char *)malloc(32);
    if (!name) {
        free(c);
        free(p);
        hi->destroy(hi);
        lo->destroy(lo);
        return NULL;
    }
    snprintf(name, 32, "uep-c%d-h%d-l%d", crit_bytes, t_hi, t_lo);
    p->hi = hi;
    p->lo = lo;
    p->crit_bytes = crit_bytes;
    p->t_hi = t_hi;
    p->t_lo = t_lo;
    c->name = name;
    c->desc = "unequal error protection over small-block BCH";
    c->block_data = bch1k_max_data(t_lo); /* bulk tier's block size */
    c->encode = uep_encode;
    c->decode = uep_decode;
    c->recover_verified = NULL;
    c->destroy = uep_destroy;
    c->priv = p;
    return c;
}
