/* bch_wrap.c - BCH baseline codecs for the experiments harness.
 *
 * Two operating points of the same code, so the harness can show the
 * overhead/correction tradeoff honestly:
 *
 *   bch-t<N>    - exactly what lzply ships: bch_poly_for_data(blob, t)
 *                 picks the smallest parent covering the WHOLE blob, so a
 *                 64 KiB blob is a single huge block (m=20, t=32 -> 80
 *                 parity bytes, 0.12% overhead, 32 correctable bits per
 *                 64 KiB). Pass 2 (hash-gated candidates) is wired to
 *                 recover_verified, matching entry_decode().
 *   bch1k-t<N>  - same code, forced small blocks: pinned m=13 poly, so a
 *                 block holds 971 data bytes (t=32 -> 5.4% overhead).
 *                 This is the "what if we spent real redundancy" point.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ecc_iface.h"
#include "bch.h"
#include "bch_polys.h"
#include "sha256.h"

typedef struct {
    int t;
    const bch_poly_t *pinned;   /* NULL = auto-pick (as-shipped) */
} bch_priv_t;

static const bch_poly_t *poly_by_mt(int m, int t)
{
    for (int i = 0; i < BCH_NPOLYS; i++)
        if (bch_polys[i].m == m && bch_polys[i].t == t)
            return &bch_polys[i];
    return NULL;
}

static size_t bch_encode_fn(ecc_codec_t *c, const uint8_t *data, size_t len,
                            uint8_t **out)
{
    bch_priv_t *p = (bch_priv_t *)c->priv;
    const bch_poly_t *poly = p->pinned;
    if (!poly)
        poly = bch_poly_for_data(len, p->t);
    if (!poly)
        return 0;
    size_t slen = bch_encoded_len(len, poly);
    uint8_t *buf = (uint8_t *)malloc(slen ? slen : 1);
    if (!buf)
        return 0;
    if (bch_encode(data, len, poly, buf) != slen) {
        free(buf);
        return 0;
    }
    c->overhead = len ? (double)slen / (double)len - 1.0 : 0.0;
    *out = buf;
    return slen;
}

static int bch_decode_fn(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                         size_t orig_len, uint8_t *out, long *corrected)
{
    bch_priv_t *p = (bch_priv_t *)c->priv;
    const bch_poly_t *poly = p->pinned;
    if (!poly)
        poly = bch_poly_for_data(orig_len, p->t);
    if (!poly)
        return -1;
    if (slen != bch_encoded_len(orig_len, poly))
        return -1;
    int corr = 0;
    int rc = bch_decode(stored, slen, orig_len, poly, out, &corr);
    if (corrected)
        *corrected = rc == 0 ? corr : -1;
    return rc;
}

static int bch_recover_fn(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                          size_t orig_len, const uint8_t want_sha[32],
                          uint8_t *out)
{
    bch_priv_t *p = (bch_priv_t *)c->priv;
    const bch_poly_t *poly = p->pinned;
    if (!poly)
        poly = bch_poly_for_data(orig_len, p->t);
    if (!poly)
        return -1;
    if (slen != bch_encoded_len(orig_len, poly))
        return -1;
    uint8_t *cands = (uint8_t *)malloc((size_t)BCH_PASS2_MAX_CANDS * orig_len);
    if (!cands)
        return -1;
    int nc = bch_decode_candidates(stored, slen, orig_len, poly, cands,
                                   BCH_PASS2_MAX_CANDS);
    int found = -1;
    for (int i = 0; i < nc && found < 0; i++) {
        uint8_t h[32];
        lzply_sha256(cands + (size_t)i * orig_len, orig_len, h);
        if (memcmp(h, want_sha, 32) == 0)
            found = i;
    }
    if (found >= 0)
        memcpy(out, cands + (size_t)found * orig_len, orig_len);
    free(cands);
    return found >= 0 ? 0 : -1;
}

static void bch_destroy(ecc_codec_t *c)
{
    free(c->priv);
    free((void *)c->name);
    free(c);
}

static ecc_codec_t *bch_new(int t, const bch_poly_t *pinned, const char *name)
{
    ecc_codec_t *c = (ecc_codec_t *)calloc(1, sizeof(*c));
    bch_priv_t *p = (bch_priv_t *)calloc(1, sizeof(*p));
    if (!c || !p) {
        free(c);
        free(p);
        return NULL;
    }
    p->t = t;
    p->pinned = pinned;
    c->name = name;
    c->desc = pinned ? "BCH, forced 1 KiB blocks" : "BCH as shipped in lzply";
    c->block_data = pinned ? bch_max_data(pinned) : 0;
    c->encode = bch_encode_fn;
    c->decode = bch_decode_fn;
    c->recover_verified = bch_recover_fn;
    c->destroy = bch_destroy;
    c->priv = p;
    return c;
}

/* As-shipped: auto-pick poly for the whole blob. */
ecc_codec_t *bch_ship_new(int t)
{
    char *name = (char *)malloc(32);
    if (!name)
        return NULL;
    snprintf(name, 32, "bch-t%d", t);
    return bch_new(t, NULL, name);
}

/* Forced small blocks: pinned m=13 poly (971 data bytes/block at any t). */
ecc_codec_t *bch_1k_new(int t)
{
    const bch_poly_t *poly = poly_by_mt(13, t);
    if (!poly)
        return NULL;
    char *name = (char *)malloc(32);
    if (!name)
        return NULL;
    snprintf(name, 32, "bch1k-t%d", t);
    return bch_new(t, poly, name);
}
