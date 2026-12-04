/* deep_repair.h - escalating repair past the BCH limit t.
 *
 * The ladder, per entry (see docs/deep-repair.md for the full
 * design, bounds, and measured numbers):
 *   L0: standard decode to t (BCH pass 1, plus RS first for LZRS).
 *   L1: pass-2 candidates + Chase-1 single-bit flips (suspects
 *       first, then an exhaustive scan of the failing block).
 *   L2: Chase-2 two-bit flips (pairs within the suspect set, then
 *       (suspect, any-position) pairs).
 *   L3: bounded list decoding across blocks: candidate blobs formed
 *       by varying TWO failing blocks at once, from the pooled
 *       per-block candidates of L1+L2.
 * Every candidate blob is CRC16-checked before the expensive
 * decompress + SHA-256 step; the CRC16 is the fast oracle and the
 * SHA-256 is the final oracle. Nothing is ever returned unless it
 * passes both. Expected residual false-accept is ~2^-16 per
 * candidate at the CRC stage (the SHA-256 stage then gates
 * acceptance).
 *
 * Bounds (enforced, not aspirational): per-block candidate pools
 * are capped (8 Chase-1 + 8 Chase-2 candidates per block), L3 tries
 * at most 256 candidate blobs, retained pool memory is capped at
 * 128 MiB, and the whole entry is capped by a wall-clock budget
 * (default 120 s). stats.partial says when a level stopped early
 * on its budget, and stats.trials says how far the scan got.
 * Per-level timing is reported in stats.t_level -- that is the
 * "time of arrival": how long each level took, and which level the
 * repair landed at.
 */
#ifndef LZPLY_DEEP_REPAIR_H
#define LZPLY_DEEP_REPAIR_H

#include <stddef.h>
#include <stdint.h>

/* Highest repair level. */
#define DEEP_MAX_LEVEL 3
/* Default wall-clock budget per entry, seconds. */
#define DEEP_DEFAULT_BUDGET_SEC 120.0
/* Max candidate blobs combined at L3. */
#define DEEP_MAX_BLOB_CANDS 256
/* Max per-block candidates pooled per level source (L1, L2). */
/* Maximum candidates retained per block in the L3 pool. The pool
 * holds up to 2x this many (pass-2 plus Chase candidates); the
 * Chase levels try their candidates directly, so this cap only
 * bounds what L3 can combine. 32 keeps a genuine candidate that
 * arrives late in scan order (see deep_repair.c L1) while the
 * 128 MiB pool byte cap bounds memory. */
#define DEEP_MAX_BLOCK_CANDS 32
/* Max retained pool memory across blocks, bytes. */
#define DEEP_MAX_POOL_BYTES (128u * 1024u * 1024u)

typedef struct {
    int level_landed;       /* -1 failed, else 0..3 */
    int rs_corrected;       /* RS symbols corrected (LZRS only) */
    int bch_corrected;      /* BCH bits corrected at the landing level
                               (-1 when not computed) */
    long cands_tried;       /* candidate blobs CRC-checked */
    long crc_rejects;       /* candidates failing CRC16 */
    long sha_rejects;       /* candidates passing CRC but failing
                               decompression / SHA-256 */
    long trials[4];         /* Chase BM trials per level */
    long split_pass[4];     /* trials passing the splitting filter */
    long codewords[4];      /* trials yielding a valid codeword */
    double t_level[4];      /* seconds spent per level */
    double t_total;         /* seconds for the whole entry */
    long blocks_total;      /* BCH blocks in the blob */
    long blocks_failed;     /* blocks failing standard decode */
    int partial;            /* a level stopped early on its budget */
    int chase_cuda_used;    /* L1 ran on the GPU (CUDA Chase-1 scan) */
    char fail_stage[24];    /* "ok", "rs", "len", "crc", "sha",
                               "budget", "noecc", "nocand" */
} deep_stats_t;

/* Attempt the escalating repair of one archive entry.
 * `stored` / `stored_len` are the entry's stored bytes (RS-encoded
 * when rs_level > 0), `level` the lzip level, `is_bch` / `poly_id`
 * / `rs_level` from the entry header, `want_sha` the entry's
 * SHA-256, `blob_size` the pre-ECC blob length, `want_crc16` the
 * entry header's CRC16. `max_level` caps the ladder (0..3);
 * `budget_sec` is the wall-clock budget for this entry (<= 0
 * means the default). On success returns 0 with *raw / *raw_len
 * the recovered bytes and stats.level_landed set; on failure
 * returns -1 with stats.fail_stage set. Stats are zeroed on entry
 * (NULL is allowed). */
int deep_repair_entry(const uint8_t *stored, size_t stored_len, int level,
                      int is_bch, uint16_t poly_id, int rs_level,
                      const uint8_t want_sha[32], size_t blob_size,
                      uint16_t want_crc16, int max_level, double budget_sec,
                      uint8_t **raw, size_t *raw_len, deep_stats_t *stats);

#endif /* LZPLY_DEEP_REPAIR_H */
