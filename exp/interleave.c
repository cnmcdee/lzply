/* interleave.c - byte interleaver over small-block BCH.
 *
 * The encoded stream (bch1k-t{T}: blocks of ~1 KiB data, t parity bits
 * each) is permuted before it hits the channel: the stream is cut into
 * groups of D consecutive blocks, each group written row-wise into a
 * D-row matrix (row j = block j) and read out column-wise. A burst of
 * L consecutive bytes in the channel then hits any one block at most
 * ceil(L/D) bytes -- about 4*L/D bit errors, since a randomized byte
 * flips ~4 bits -- instead of all L bytes landing in one block and
 * killing it outright. Zero extra parity: the interleaver is a pure
 * permutation, inverted on decode, so overhead is exactly the BCH
 * overhead and random-error performance is unchanged. The win is
 * purely burst tolerance, roughly a factor D in burst length.
 *
 * Groups are self-delimiting: block boundaries are recomputed from
 * orig_len, so the decoder knows every group's shape. The final group
 * may be short and the final block short; the column traversal simply
 * skips missing cells, which keeps the permutation exact with no
 * padding and no length change.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ecc_iface.h"
#include "bch.h"
#include "bch_wrap.h"

typedef struct {
    ecc_codec_t *inner; /* bch1k-t{T} */
    int depth;          /* blocks per interleave group */
    int t;
} intlv_priv_t;

/* Permute the encoded stream (forward = interleave).
 * blocks[] holds the stored length of each block; nblocks total.
 * out must hold the same total length.
 *
 * Groups: blocks are cut into groups of `depth`, EXCEPT the final
 * partial group is merged into the previous one instead of standing
 * alone. A tiny tail group is the weak point: a burst landing in a
 * 4-block tail hits each of its blocks with L/4 bytes instead of
 * L/64, which is exactly why the first measurement showed 0.94
 * instead of 1.00 on 64-byte bursts (the 68-block blob ends in a
 * 4-block tail). Merging makes every group >= depth (the last may
 * exceed it); when nblocks <= depth there is a single group. */
static void permute(const uint8_t *in, uint8_t *out, const size_t *blocks,
                    size_t nblocks, int depth, int forward)
{
    size_t *start = (size_t *)malloc((nblocks + 1) * sizeof(size_t));
    if (!start)
        return;
    start[0] = 0;
    for (size_t i = 0; i < nblocks; i++)
        start[i + 1] = start[i] + blocks[i];

    /* group boundaries: groups of `depth`, last partial group merged
       into the previous one */
    size_t g0 = 0;
    while (g0 < nblocks) {
        size_t remain = nblocks - g0;
        size_t g = remain < (size_t)depth ? remain : (size_t)depth;
        /* If this would leave a short tail after this group, extend
           this group to absorb the tail. (Invariant: a short tail
           never survives an iteration, so no group is ever < depth
           except when the whole blob is.) */
        if (remain > (size_t)depth && remain - (size_t)depth < (size_t)depth)
            g = remain;
        size_t maxlen = 0;
        for (size_t j = 0; j < g; j++)
            if (blocks[g0 + j] > maxlen)
                maxlen = blocks[g0 + j];
        size_t goff = start[g0];
        size_t pos = 0;
        for (size_t c = 0; c < maxlen; c++) {
            for (size_t j = 0; j < g; j++) {
                if (c >= blocks[g0 + j])
                    continue;
                size_t src = start[g0 + j] + c;
                size_t dst = goff + pos;
                if (forward)
                    out[dst] = in[src];
                else
                    out[src] = in[dst];
                pos++;
            }
        }
        g0 += g;
    }
    free(start);
}

static size_t intlv_encode(ecc_codec_t *c, const uint8_t *data, size_t len,
                           uint8_t **out)
{
    intlv_priv_t *p = (intlv_priv_t *)c->priv;
    uint8_t *enc = NULL;
    size_t slen = p->inner->encode(p->inner, data, len, &enc);
    if (!slen)
        return 0;
    /* block layout of the inner encoding */
    size_t bd = p->inner->block_data;
    size_t nblocks = (len + bd - 1) / bd;
    size_t *blocks = (size_t *)malloc(nblocks * sizeof(size_t));
    if (!blocks) {
        free(enc);
        return 0;
    }
    /* stored length of block i: full blocks first, last may be short.
       The inner codec is bch_encode with a pinned poly, so stored
       length is a pure function of the block's data length. Recover
       it by splitting slen: all full blocks share one length. */
    size_t off = 0;
    for (size_t i = 0; i < nblocks; i++) {
        size_t dlen = len - i * bd < bd ? len - i * bd : bd;
        /* stored bytes for dlen data bytes under the pinned poly:
           ceil((8*dlen + r)/8); r = t*13 for m=13 */
        size_t r = (size_t)p->t * 13;
        blocks[i] = (8 * dlen + r + 7) / 8;
        off += blocks[i];
    }
    if (off != slen) { /* should not happen; bail out cleanly */
        free(blocks);
        free(enc);
        return 0;
    }
    uint8_t *buf = (uint8_t *)malloc(slen);
    if (!buf) {
        free(blocks);
        free(enc);
        return 0;
    }
    permute(enc, buf, blocks, nblocks, p->depth, 1);
    free(blocks);
    free(enc);
    c->overhead = p->inner->overhead;
    *out = buf;
    return slen;
}

static int intlv_decode(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                        size_t orig_len, uint8_t *out, long *corrected)
{
    intlv_priv_t *p = (intlv_priv_t *)c->priv;
    size_t bd = p->inner->block_data;
    size_t nblocks = (orig_len + bd - 1) / bd;
    size_t *blocks = (size_t *)malloc(nblocks * sizeof(size_t));
    if (!blocks)
        return -1;
    size_t off = 0;
    for (size_t i = 0; i < nblocks; i++) {
        size_t dlen = orig_len - i * bd < bd ? orig_len - i * bd : bd;
        size_t r = (size_t)p->t * 13;
        blocks[i] = (8 * dlen + r + 7) / 8;
        off += blocks[i];
    }
    if (off != slen) {
        free(blocks);
        return -1;
    }
    uint8_t *deint = (uint8_t *)malloc(slen);
    if (!deint) {
        free(blocks);
        return -1;
    }
    permute(stored, deint, blocks, nblocks, p->depth, 0);
    free(blocks);
    int rc = p->inner->decode(p->inner, deint, slen, orig_len, out,
                              corrected);
    free(deint);
    return rc;
}

static int intlv_recover(ecc_codec_t *c, const uint8_t *stored, size_t slen,
                         size_t orig_len, const uint8_t want_sha[32],
                         uint8_t *out)
{
    intlv_priv_t *p = (intlv_priv_t *)c->priv;
    size_t bd = p->inner->block_data;
    size_t nblocks = (orig_len + bd - 1) / bd;
    size_t *blocks = (size_t *)malloc(nblocks * sizeof(size_t));
    if (!blocks)
        return -1;
    size_t off = 0;
    for (size_t i = 0; i < nblocks; i++) {
        size_t dlen = orig_len - i * bd < bd ? orig_len - i * bd : bd;
        size_t r = (size_t)p->t * 13;
        blocks[i] = (8 * dlen + r + 7) / 8;
        off += blocks[i];
    }
    if (off != slen) {
        free(blocks);
        return -1;
    }
    uint8_t *deint = (uint8_t *)malloc(slen);
    if (!deint) {
        free(blocks);
        return -1;
    }
    permute(stored, deint, blocks, nblocks, p->depth, 0);
    free(blocks);
    int rc = p->inner->recover_verified
                 ? p->inner->recover_verified(p->inner, deint, slen, orig_len,
                                              want_sha, out)
                 : -1;
    free(deint);
    return rc;
}

static void intlv_destroy(ecc_codec_t *c)
{
    intlv_priv_t *p = (intlv_priv_t *)c->priv;
    if (p->inner)
        p->inner->destroy(p->inner);
    free(p);
    free((void *)c->name);
    free(c);
}

ecc_codec_t *interleave_new(int depth, int t)
{
    ecc_codec_t *inner = bch_1k_new(t);
    if (!inner)
        return NULL;
    ecc_codec_t *c = (ecc_codec_t *)calloc(1, sizeof(*c));
    intlv_priv_t *p = (intlv_priv_t *)calloc(1, sizeof(*p));
    if (!c || !p) {
        free(c);
        free(p);
        inner->destroy(inner);
        return NULL;
    }
    char *name = (char *)malloc(32);
    if (!name) {
        free(c);
        free(p);
        inner->destroy(inner);
        return NULL;
    }
    snprintf(name, 32, "intlv-d%d-bch1k-t%d", depth, t);
    p->inner = inner;
    p->depth = depth;
    p->t = t;
    c->name = name;
    c->desc = "byte interleaver over small-block BCH";
    c->block_data = inner->block_data;
    c->encode = intlv_encode;
    c->decode = intlv_decode;
    c->recover_verified = intlv_recover;
    c->destroy = intlv_destroy;
    c->priv = p;
    return c;
}
