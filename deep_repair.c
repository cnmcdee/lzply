/* deep_repair.c - escalating repair past the BCH limit t.
 *
 * The ladder (see deep_repair.h and docs/deep-repair.md):
 *   L0: standard decode to t (BCH pass 1, RS first for LZRS).
 *   L1: pass-2 candidates + Chase-1 single-bit flips.
 *   L2: Chase-2 two-bit flips.
 *   L3: bounded list decoding across blocks (two failing blocks
 *       varied at once, from the pooled per-block candidates).
 * Every candidate blob is CRC16-checked before decompress + SHA-256.
 * Nothing is ever returned unless it passes both oracles.
 */
#define _FILE_OFFSET_BITS 64
#define _DEFAULT_SOURCE

#include "deep_repair.h"

#include <stdlib.h>
#include <string.h>

#include "bch.h"
#include "lzply_lib.h"
#include "lzrs_lib.h"
#include "rs.h"
#include "sha256.h"

/* CUDA Chase-1 (chase_cuda.cu), linked only when nvcc is available
 * at build time; weak so a CPU-only build links and runs unchanged
 * (same pattern as bch_cuda in bch.c on main). */
extern int chase_cuda_available(void) __attribute__((weak));
extern int chase_cuda_scan1(const uint8_t *in, size_t in_len, size_t data_len,
                            const bch_poly_t *p, uint8_t *cands, int max_cands,
                            const size_t *suspects, int nsuspects,
                            long *trials_out, long *split_pass_out,
                            long *codewords_out) __attribute__((weak));

/* Decompress a blob and verify its SHA-256. Returns a malloc'd raw
 * buffer (caller frees) or NULL on failure. Level 0 means stored
 * uncompressed (the blob is the raw bytes). */
static uint8_t *blob_to_raw(const uint8_t *blob, size_t blob_len, int level,
                            const uint8_t want_sha[32], size_t *out_len)
{
    uint8_t *out = NULL;
    size_t outl = 0;
    uint8_t sha[32];
    if (level == 0) {
        out = xmalloc(blob_len ? blob_len : 1);
        memcpy(out, blob, blob_len);
        outl = blob_len;
    } else if (lz_decompress_mem(blob, blob_len, &out, &outl) != 0) {
        return NULL;
    }
    lzply_sha256(out, outl, sha);
    if (memcmp(sha, want_sha, 32) != 0) {
        free(out);
        return NULL;
    }
    *out_len = outl;
    return out;
}

/* Count differing bits between two buffers of n bytes. */
static long count_bit_diffs(const uint8_t *a, const uint8_t *b, size_t n)
{
    static const uint8_t pop[256] = {
        0,1,1,2,1,2,2,3,1,2,2,3,2,3,3,4,1,2,2,3,2,3,3,4,2,3,3,4,3,4,4,5,
        1,2,2,3,2,3,3,4,2,3,3,4,3,4,4,5,2,3,3,4,3,4,4,5,3,4,4,5,4,5,5,6,
        1,2,2,3,2,3,3,4,2,3,3,4,3,4,4,5,2,3,3,4,3,4,4,5,3,4,4,5,4,5,5,6,
        2,3,3,4,3,4,4,5,3,4,4,5,4,5,5,6,3,4,4,5,4,5,5,6,4,5,5,6,5,6,6,7,
        1,2,2,3,2,3,3,4,2,3,3,4,3,4,4,5,2,3,3,4,3,4,4,5,3,4,4,5,4,5,5,6,
        2,3,3,4,3,4,4,5,3,4,4,5,4,5,5,6,3,4,4,5,4,5,5,6,4,5,5,6,5,6,6,7,
        2,3,3,4,3,4,4,5,3,4,4,5,4,5,5,6,3,4,4,5,4,5,5,6,4,5,5,6,5,6,6,7,
        3,4,4,5,4,5,5,6,4,5,5,6,5,6,6,7,4,5,5,6,5,6,6,7,5,6,6,7,6,7,7,8
    };
    long d = 0;
    size_t i;
    for (i = 0; i < n; i++)
        d += pop[a[i] ^ b[i]];
    return d;
}

/* One candidate blob: CRC-check it (cheap oracle), then decompress
 * + SHA-256 (final oracle). Returns 1 on success with *raw_out /
 * *raw_len_out filled, 0 on failure (stats updated). */
static int try_blob(const uint8_t *blob, size_t blob_len, int level,
                    const uint8_t want_sha[32], uint16_t want_crc16,
                    deep_stats_t *st, uint8_t **raw_out, size_t *raw_len_out)
{
    uint16_t got = crc16_of(blob, blob_len);
    uint8_t *raw;
    size_t raw_len = 0;
    st->cands_tried++;
    if (got != want_crc16) {
        st->crc_rejects++;
        return 0;
    }
    raw = blob_to_raw(blob, blob_len, level, want_sha, &raw_len);
    if (!raw) {
        st->sha_rejects++;
        return 0;
    }
    *raw_out = raw;
    *raw_len_out = raw_len;
    return 1;
}

/* Per-block candidate pool (decoded block bytes). */
typedef struct {
    uint8_t *cands;             /* n * dlen bytes */
    int n;
    size_t dlen;
} block_pool_t;

/* Add a candidate block to the pool (deduped, capped). Returns 1 if
 * added, 0 if already present / pool full / pool-byte cap hit.
 * *pool_bytes tracks retained memory against DEEP_MAX_POOL_BYTES. */
static int pool_add(block_pool_t *pool, size_t dlen, const uint8_t *cand,
                    size_t *pool_bytes)
{
    int i;
    if (pool->n >= 2 * DEEP_MAX_BLOCK_CANDS)
        return 0;
    if (*pool_bytes + dlen > DEEP_MAX_POOL_BYTES)
        return 0;
    for (i = 0; i < pool->n; i++)
        if (memcmp(pool->cands + (size_t)i * dlen, cand, dlen) == 0)
            return 0;
    {
        uint8_t *nc = realloc(pool->cands,
                              (size_t)(pool->n + 1) * (dlen ? dlen : 1));
        if (!nc)
            return 0;
        pool->cands = nc;
        memcpy(pool->cands + (size_t)pool->n * dlen, cand, dlen);
        pool->n++;
        pool->dlen = dlen;
        *pool_bytes += dlen;
        return 1;
    }
}

static void pool_free(block_pool_t *pool, size_t *pool_bytes)
{
    if (pool->cands) {
        *pool_bytes -= (size_t)pool->n * pool->dlen;
        free(pool->cands);
        pool->cands = NULL;
    }
    pool->n = 0;
    pool->dlen = 0;
}

/* Chase-1 for one block: the CUDA scan when a device is present,
 * the CPU scan otherwise. Same candidate contract as
 * bch_chase1_block (suspects first, then ascending positions;
 * candidates in scan order, so the L1 direct-try order is
 * unchanged). *used_cuda is set to 1 when the GPU scan ran.
 * The GPU scan has no deadline (it runs the full scan in ~0.35 s
 * on a 524 KiB block); when the deadline is already past, the CPU
 * scan runs instead and reports partial as usual. A -2 from the
 * GPU scan (not t=8, or CUDA failed) also falls back to CPU. */
static int chase1_block(const uint8_t *in, size_t in_len, size_t data_len,
                        const bch_poly_t *p, uint8_t *cands, int max_cands,
                        const size_t *suspects, int nsuspects,
                        bch_chase_stats_t *stats, double deadline,
                        int *used_cuda)
{
    *used_cuda = 0;
    if (chase_cuda_available && chase_cuda_available() &&
        (deadline < 0 || bch_now() < deadline)) {
        long trials = 0, split_pass = 0, codewords = 0;
        int ncc = chase_cuda_scan1(in, in_len, data_len, p, cands,
                                   max_cands, suspects, nsuspects,
                                   &trials, &split_pass, &codewords);
        if (ncc >= 0) {
            stats->trials = trials;
            stats->split_pass = split_pass;
            stats->codewords = codewords;
            stats->candidates = ncc;
            stats->partial = 0;
            *used_cuda = 1;
            return ncc;
        }
    }
    return bch_chase1_block(in, in_len, data_len, p, cands, max_cands,
                            suspects, nsuspects, stats, deadline);
}

int deep_repair_entry(const uint8_t *stored, size_t stored_len, int level,
                      int is_bch, uint16_t poly_id, int rs_level,
                      const uint8_t want_sha[32], size_t blob_size,
                      uint16_t want_crc16, int max_level, double budget_sec,
                      uint8_t **raw, size_t *raw_len, deep_stats_t *stats)
{
    deep_stats_t dummy;
    double start, deadline;
    const uint8_t *bch_stored = NULL;   /* RS-decoded BCH bytes (owned below) */
    uint8_t *bch_owned = NULL;
    size_t bch_len = 0;
    int corr_rs = 0;
    int rc = -1;
    if (!stats)
        stats = &dummy;
    memset(stats, 0, sizeof *stats);
    stats->level_landed = -1;
    stats->bch_corrected = -1;
    strcpy(stats->fail_stage, "sha");
    if (!stored || !want_sha || !raw || !raw_len)
        return -1;
    *raw = NULL;
    *raw_len = 0;
    if (max_level < 0)
        max_level = 0;
    if (max_level > DEEP_MAX_LEVEL)
        max_level = DEEP_MAX_LEVEL;
    if (budget_sec <= 0)
        budget_sec = DEEP_DEFAULT_BUDGET_SEC;
    if (rs_level < 0 || rs_level > 4)
        return -1;
    start = bch_now();
    deadline = start + budget_sec;

    /* --- RS layer (LZRS only): strip it first. --- */
    if (rs_level > 0) {
        int parity = rs_parity_for_level(rs_level);
        const bch_poly_t *poly = NULL;
        if (parity < 0)
            return -1;
        if (is_bch) {
            poly = bch_poly_by_id(poly_id);
            if (!poly)
                return -1;
            bch_len = bch_encoded_len(blob_size, poly);
        } else {
            bch_len = blob_size;
        }
        if (stored_len != rs_encoded_len(bch_len, parity)) {
            strcpy(stats->fail_stage, "len");
            return -1;
        }
        bch_owned = xmalloc(bch_len ? bch_len : 1);
        if (rs_decode(stored, stored_len, bch_len, parity,
                      bch_owned, &corr_rs) != 0) {
            free(bch_owned);
            strcpy(stats->fail_stage, "rs");
            stats->t_total = bch_now() - start;
            return -1;
        }
        stats->rs_corrected = corr_rs;
        bch_stored = bch_owned;
    } else {
        if (is_bch) {
            const bch_poly_t *poly = bch_poly_by_id(poly_id);
            if (!poly)
                return -1;
            bch_len = bch_encoded_len(blob_size, poly);
            if (stored_len != bch_len) {
                strcpy(stats->fail_stage, "len");
                return -1;
            }
        } else {
            bch_len = blob_size;
            if (stored_len != blob_size) {
                strcpy(stats->fail_stage, "len");
                return -1;
            }
        }
        bch_stored = stored;
    }

    /* --- No BCH layer: CRC + SHA only, nothing to repair. --- */
    if (!is_bch) {
        double t0 = bch_now();
        uint16_t got = crc16_of(bch_stored, blob_size);
        if (got != want_crc16) {
            stats->cands_tried++;
            stats->crc_rejects++;
            strcpy(stats->fail_stage, "crc");
            stats->t_level[0] = bch_now() - t0;
            stats->t_total = bch_now() - start;
            free(bch_owned);
            return -1;
        }
        {
            uint8_t *out = NULL;
            size_t out_len = 0;
            stats->cands_tried++;
            out = blob_to_raw(bch_stored, blob_size, level, want_sha,
                              &out_len);
            stats->t_level[0] = bch_now() - t0;
            if (!out) {
                stats->sha_rejects++;
                strcpy(stats->fail_stage, "sha");
                stats->t_total = bch_now() - start;
                free(bch_owned);
                return -1;
            }
            *raw = out;
            *raw_len = out_len;
            stats->level_landed = 0;
            stats->bch_corrected = 0;
            strcpy(stats->fail_stage, "ok");
            stats->t_total = bch_now() - start;
            free(bch_owned);
            return 0;
        }
    }

    /* --- BCH layer: split into blocks, pass 1 each. --- */
    {
        const bch_poly_t *poly = bch_poly_by_id(poly_id);
        size_t maxd = bch_max_data(poly);
        size_t nblocks = blob_size == 0 ? 1
                                        : (blob_size + maxd - 1) / maxd;
        size_t *boff = malloc(nblocks * sizeof(size_t));
        size_t *bdlen = malloc(nblocks * sizeof(size_t));
        size_t *bslen = malloc(nblocks * sizeof(size_t));
        uint8_t *ok = malloc(nblocks);
        uint8_t *base = xmalloc(blob_size ? blob_size : 1);
        uint8_t *won = xmalloc(blob_size ? blob_size : 1);
        block_pool_t *pools = calloc(nblocks, sizeof(block_pool_t));
        size_t pool_bytes = 0;
        size_t *vary = malloc(nblocks * sizeof(size_t));
        long nfail = 0, nfail_idx = 0;
        int retain_pools = 0;
        double t0;
        int corr_total = 0;
        size_t i, off = 0, roff = 0;
        if (!boff || !bdlen || !bslen || !ok || !pools || !vary) {
            free(boff); free(bdlen); free(bslen); free(ok);
            free(base); free(won); free(pools); free(vary);
            free(bch_owned);
            return -1;
        }
        stats->blocks_total = (long)nblocks;
        for (i = 0; i < nblocks; i++) {
            size_t chunk = blob_size - off;
            size_t slen;
            int c1 = 0;
            if (chunk > maxd)
                chunk = maxd;
            slen = bch_block_stored_len(chunk, poly);
            boff[i] = off;
            bdlen[i] = chunk;
            bslen[i] = slen;
            ok[i] = (roff + slen <= bch_len &&
                     bch_decode_block(bch_stored + roff, slen, chunk, poly,
                                      base + off, &c1) == 0);
            if (!ok[i])
                nfail++;
            corr_total += c1;
            roff += slen;
            off += chunk;
        }
        stats->blocks_failed = nfail;
        /* Vary set: failing blocks; when none failed (miscorrection),
         * every block in turn. Pools are retained only when some
         * block failed (the multi-block L3 case). */
        if (nfail > 0) {
            retain_pools = 1;
            for (i = 0; i < nblocks; i++)
                if (!ok[i])
                    vary[nfail_idx++] = i;
        } else {
            for (i = 0; i < nblocks; i++)
                vary[nfail_idx++] = i;
        }

        /* --- L0: the pass-1 blob. --- */
        t0 = bch_now();
        if (nfail == 0) {
            uint8_t *out = NULL;
            size_t out_len = 0;
            if (try_blob(base, blob_size, level, want_sha, want_crc16,
                         stats, &out, &out_len)) {
                memcpy(won, base, blob_size);
                *raw = out;
                *raw_len = out_len;
                stats->level_landed = 0;
                stats->bch_corrected = corr_total;
                strcpy(stats->fail_stage, "ok");
                stats->t_level[0] = bch_now() - t0;
                stats->t_total = bch_now() - start;
                rc = 0;
                goto bch_done;
            }
        }
        stats->t_level[0] = bch_now() - t0;
        if (max_level < 1)
            goto bch_fail;

        /* --- L1: pass-2 candidates + Chase-1, one block at a time. --- */
        t0 = bch_now();
        {
            uint8_t *cand_blob = xmalloc(blob_size ? blob_size : 1);
            size_t vi;
            for (vi = 0; vi < (size_t)nfail_idx; vi++) {
                size_t bi = vary[vi];
                int added0 = pools[bi].n;
                int added1;
                int k;
                /* Pass-2 candidates first (cheap). */
                {
                    uint8_t *bc = malloc((size_t)BCH_PASS2_MAX_CANDS *
                                         (bdlen[bi] ? bdlen[bi] : 1));
                    int nbc = 0, q;
                    size_t s_off = 0;
                    size_t j;
                    for (j = 0; j < bi; j++)
                        s_off += bslen[j];
                    if (bc) {
                        nbc = bch_decode_block_candidates(
                            bch_stored + s_off, bslen[bi], bdlen[bi], poly,
                            bc, BCH_PASS2_MAX_CANDS);
                        for (q = 0; q < nbc && pools[bi].n < DEEP_MAX_BLOCK_CANDS; q++)
                            pool_add(&pools[bi], bdlen[bi],
                                     bc + (size_t)q * bdlen[bi], &pool_bytes);
                    }
                    free(bc);
                }
                added1 = pools[bi].n;   /* pool size after pass-2 */
                /* Chase-1 candidates (suspects first, then scan) --
                 * GPU when a device is present, else CPU. */
                {
                    size_t *susp = malloc(sizeof(size_t) *
                                          BCH_CHASE_MAX_SUSPECTS);
                    uint8_t *cc = malloc((size_t)BCH_CHASE_MAX_CANDS *
                                         (bdlen[bi] ? bdlen[bi] : 1));
                    bch_chase_stats_t cs;
                    int ns = 0, ncc = 0, q;
                    size_t s_off = 0;
                    size_t j;
                    for (j = 0; j < bi; j++)
                        s_off += bslen[j];
                    if (susp && cc) {
                        ns = bch_suspect_positions(bch_stored + s_off,
                                                   bslen[bi], bdlen[bi],
                                                   poly, susp,
                                                   BCH_CHASE_MAX_SUSPECTS);
                        {
                            int used_cuda = 0;
                            ncc = chase1_block(bch_stored + s_off,
                                               bslen[bi], bdlen[bi], poly,
                                               cc, BCH_CHASE_MAX_CANDS,
                                               susp, ns, &cs, deadline,
                                               &used_cuda);
                            if (used_cuda)
                                stats->chase_cuda_used = 1;
                        }
                        stats->trials[1] += cs.trials;
                        stats->split_pass[1] += cs.split_pass;
                        stats->codewords[1] += cs.codewords;
                        if (cs.partial)
                            stats->partial = 1;
                        /* Try the Chase-1 candidates DIRECTLY, in
                         * scan order, before pooling: the pool cap
                         * would truncate the list, and the true
                         * candidate can arrive late in scan order
                         * (wrong-but-valid codewords accumulate at
                         * ~1 per 32K trials, so on a 4M-bit block
                         * the genuine candidate can be the 20th+
                         * one returned). Pooling first and trying
                         * only the pooled prefix lost it. Pool
                         * afterwards for the L3 list. */
                        for (q = 0; q < ncc; q++) {
                            uint8_t *out = NULL;
                            size_t out_len = 0;
                            memcpy(cand_blob, base, blob_size);
                            memcpy(cand_blob + boff[bi],
                                   cc + (size_t)q * bdlen[bi],
                                   bdlen[bi]);
                            if (try_blob(cand_blob, blob_size, level,
                                         want_sha, want_crc16, stats,
                                         &out, &out_len)) {
                                memcpy(won, cand_blob, blob_size);
                                *raw = out;
                                *raw_len = out_len;
                                stats->level_landed = 1;
                                strcpy(stats->fail_stage, "ok");
                                stats->t_level[1] = bch_now() - t0;
                                stats->t_total = bch_now() - start;
                                rc = 0;
                                free(susp);
                                free(cc);
                                free(cand_blob);
                                goto bch_done;
                            }
                            pool_add(&pools[bi], bdlen[bi],
                                     cc + (size_t)q * bdlen[bi], &pool_bytes);
                        }
                    }
                    free(susp);
                    free(cc);
                }
                /* Try the pass-2 candidates pooled above (added0 to
                 * the pool size after pass-2; the Chase-1 candidates
                 * were already tried directly). */
                for (k = added0; k < added1; k++) {
                    uint8_t *out = NULL;
                    size_t out_len = 0;
                    memcpy(cand_blob, base, blob_size);
                    memcpy(cand_blob + boff[bi],
                           pools[bi].cands + (size_t)k * bdlen[bi],
                           bdlen[bi]);
                    if (try_blob(cand_blob, blob_size, level, want_sha,
                                 want_crc16, stats, &out, &out_len)) {
                        memcpy(won, cand_blob, blob_size);
                        *raw = out;
                        *raw_len = out_len;
                        stats->level_landed = 1;
                        strcpy(stats->fail_stage, "ok");
                        stats->t_level[1] = bch_now() - t0;
                        stats->t_total = bch_now() - start;
                        rc = 0;
                        free(cand_blob);
                        goto bch_done;
                    }
                }
                if (!retain_pools)
                    pool_free(&pools[bi], &pool_bytes);
                if (bch_now() > deadline) {
                    stats->partial = 1;
                    free(cand_blob);
                    stats->t_level[1] = bch_now() - t0;
                    goto bch_fail;
                }
            }
            free(cand_blob);
        }
        stats->t_level[1] = bch_now() - t0;
        if (max_level < 2)
            goto bch_fail;

        /* --- L2: Chase-2 pairs, one block at a time. --- */
        t0 = bch_now();
        {
            uint8_t *cand_blob = xmalloc(blob_size ? blob_size : 1);
            size_t vi;
            for (vi = 0; vi < (size_t)nfail_idx; vi++) {
                size_t bi = vary[vi];
                {
                    size_t *susp = malloc(sizeof(size_t) *
                                          BCH_CHASE_MAX_SUSPECTS);
                    uint8_t *cc = malloc((size_t)BCH_CHASE_MAX_CANDS *
                                         (bdlen[bi] ? bdlen[bi] : 1));
                    bch_chase_stats_t cs;
                    int ns = 0, ncc = 0, q;
                    size_t s_off = 0;
                    size_t j;
                    for (j = 0; j < bi; j++)
                        s_off += bslen[j];
                    if (susp && cc) {
                        ns = bch_suspect_positions(bch_stored + s_off,
                                                   bslen[bi], bdlen[bi],
                                                   poly, susp,
                                                   BCH_CHASE_MAX_SUSPECTS);
                        ncc = bch_chase2_block(bch_stored + s_off,
                                               bslen[bi], bdlen[bi], poly,
                                               cc, BCH_CHASE_MAX_CANDS,
                                               susp, ns, &cs, deadline);
                        stats->trials[2] += cs.trials;
                        stats->split_pass[2] += cs.split_pass;
                        stats->codewords[2] += cs.codewords;
                        if (cs.partial)
                            stats->partial = 1;
                        /* Try the Chase-2 candidates directly (the
                         * pool may already be full from L1, so
                         * pooling first would starve them); pool
                         * each afterwards for the L3 list. */
                        for (q = 0; q < ncc; q++) {
                            uint8_t *out = NULL;
                            size_t out_len = 0;
                            memcpy(cand_blob, base, blob_size);
                            memcpy(cand_blob + boff[bi],
                                   cc + (size_t)q * bdlen[bi],
                                   bdlen[bi]);
                            if (try_blob(cand_blob, blob_size, level,
                                         want_sha, want_crc16, stats,
                                         &out, &out_len)) {
                                memcpy(won, cand_blob, blob_size);
                                *raw = out;
                                *raw_len = out_len;
                                stats->level_landed = 2;
                                strcpy(stats->fail_stage, "ok");
                                stats->t_level[2] = bch_now() - t0;
                                stats->t_total = bch_now() - start;
                                rc = 0;
                                free(susp);
                                free(cc);
                                free(cand_blob);
                                goto bch_done;
                            }
                            pool_add(&pools[bi], bdlen[bi],
                                     cc + (size_t)q * bdlen[bi], &pool_bytes);
                        }
                    }
                    free(susp);
                    free(cc);
                }
                if (!retain_pools)
                    pool_free(&pools[bi], &pool_bytes);
                if (bch_now() > deadline) {
                    stats->partial = 1;
                    free(cand_blob);
                    stats->t_level[2] = bch_now() - t0;
                    goto bch_fail;
                }
            }
            free(cand_blob);
        }
        stats->t_level[2] = bch_now() - t0;
        if (max_level < 3)
            goto bch_fail;

        /* --- L3: two failing blocks varied at once (list). --- */
        t0 = bch_now();
        if (nfail >= 2 && retain_pools) {
            uint8_t *cand_blob = xmalloc(blob_size ? blob_size : 1);
            long tried3 = 0;
            size_t ai, bj;
            for (ai = 0; ai < (size_t)nfail_idx && tried3 < DEEP_MAX_BLOB_CANDS; ai++) {
                size_t bi = vary[ai];
                for (bj = ai + 1; bj < (size_t)nfail_idx && tried3 < DEEP_MAX_BLOB_CANDS; bj++) {
                    size_t bk = vary[bj];
                    int ci, cj;
                    if (pools[bi].n == 0 || pools[bk].n == 0)
                        continue;
                    for (ci = 0; ci < pools[bi].n && tried3 < DEEP_MAX_BLOB_CANDS; ci++) {
                        for (cj = 0; cj < pools[bk].n && tried3 < DEEP_MAX_BLOB_CANDS; cj++) {
                            uint8_t *out = NULL;
                            size_t out_len = 0;
                            memcpy(cand_blob, base, blob_size);
                            memcpy(cand_blob + boff[bi],
                                   pools[bi].cands + (size_t)ci * bdlen[bi],
                                   bdlen[bi]);
                            memcpy(cand_blob + boff[bk],
                                   pools[bk].cands + (size_t)cj * bdlen[bk],
                                   bdlen[bk]);
                            tried3++;
                            if (try_blob(cand_blob, blob_size, level,
                                         want_sha, want_crc16, stats,
                                         &out, &out_len)) {
                                memcpy(won, cand_blob, blob_size);
                                *raw = out;
                                *raw_len = out_len;
                                stats->level_landed = 3;
                                strcpy(stats->fail_stage, "ok");
                                stats->t_level[3] = bch_now() - t0;
                                stats->t_total = bch_now() - start;
                                rc = 0;
                                free(cand_blob);
                                goto bch_done;
                            }
                            if ((tried3 & 15) == 0 && bch_now() > deadline) {
                                stats->partial = 1;
                                free(cand_blob);
                                stats->t_level[3] = bch_now() - t0;
                                goto bch_fail;
                            }
                        }
                    }
                }
            }
            free(cand_blob);
        }
        stats->t_level[3] = bch_now() - t0;

bch_fail:
        if (stats->partial && bch_now() > deadline)
            strcpy(stats->fail_stage, "budget");
        else if (stats->cands_tried == 0)
            strcpy(stats->fail_stage, "nocand");
        else if (stats->crc_rejects == stats->cands_tried)
            strcpy(stats->fail_stage, "crc");
        else
            strcpy(stats->fail_stage, "sha");
        stats->t_total = bch_now() - start;
        rc = -1;
        goto bch_cleanup;

bch_done:
        /* Bits corrected at the landing level: re-encode the WINNING
         * blob (`won`, the candidate that verified) and count bit
         * differences against the received BCH bytes -- exact for
         * L1+ (the re-encoded true codeword differs from the
         * received word exactly at the error positions). L0 uses
         * the pass-1 corrected count. */
        if (stats->level_landed > 0) {
            size_t elen = bch_encoded_len(blob_size, poly);
            uint8_t *enc = malloc(elen ? elen : 1);
            if (enc && bch_encode(won, blob_size, poly, enc) == elen)
                stats->bch_corrected = (int)count_bit_diffs(
                    enc, bch_stored, elen < bch_len ? elen : bch_len);
            free(enc);
        }
        /* level 0 already set bch_corrected = corr_total. */

bch_cleanup:
        for (i = 0; i < nblocks; i++)
            pool_free(&pools[i], &pool_bytes);
        free(boff);
        free(bdlen);
        free(bslen);
        free(ok);
        free(base);
        free(won);
        free(pools);
        free(vary);
        free(bch_owned);
        return rc;
    }
}
