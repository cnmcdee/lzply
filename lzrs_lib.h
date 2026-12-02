/* lzrs_lib.h - LZRS v1 archive format and per-entry pipeline.
 *
 * lz_rs is lzply plus a Reed-Solomon layer. The pipeline per entry
 * is: raw bytes -> lzip compress (or store) -> BCH encode -> RS
 * encode. On decode the layers run in reverse: RS decode (fixes
 * whole-byte and burst errors), then BCH decode (fixes scattered
 * bit errors, two-pass, hash-gated), then lzip decompress, then a
 * SHA-256 check. No data is ever returned unless it hashes
 * correctly, exactly like lzply.
 *
 * LZRS v1 format (all integers little-endian). It is a NEW format:
 * the magic differs from lzply v4, so an old .lzply file is never
 * misread as LZRS (and lzply rejects .lzrs files). There is no
 * legacy support: v1 is the only LZRS version.
 *   global header (16 bytes):
 *     magic "LZRS", version u8 (=1), flags u8, entry_count u32,
 *     reserved u64
 *   entries, each:
 *     u16 path_len, u8 level, u8 rs_level, u8 flags, u8 reserved,
 *     u64 orig_size, u64 stored_size, u64 blob_size, u8 sha256[32],
 *     u32 mode, u64 mtime, u16 bch_poly_id, u16 crc16, u32 header_crc32,
 *     path[path_len], data[stored_size]
 *     (header_crc32 covers the 78 bytes before it; blob_size is the
 *     length of the compressed stream before BCH and RS parity was
 *     added; mtime is the source file modification time, seconds
 *     since the epoch, UTC; the entry header is 82 bytes; crc16 is
 *     CRC-16/CCITT-FALSE of the blob -- see below)
 *   end marker: u16 path_len == 0
 * Level is the lzip level (1..9) of the blob, or 0 for a stored
 * (uncompressed) entry, exactly as in lzply v5. Flags: bit 1 =
 * directory, bit 2 = BCH mode (same bits as v5).
 * rs_level is the RS level (0..4): 0 = no RS parity, 1..4 = 8, 16,
 * 24, 32 parity symbols per 255-byte block (see rs.h). bch_poly_id
 * is the BCH polynomial id (0 when the entry has no BCH layer).
 * crc16 is CRC-16/CCITT-FALSE (poly 0x1021, init 0xFFFF, no
 * reflection, xorout 0; check value crc16_of("123456789") == 0x29B1)
 * of the blob -- the compressed stream before BCH and RS parity
 * was added (for a stored entry the blob is the raw bytes; for a
 * directory entry the blob is empty, so crc16 == 0xFFFF). Writers
 * compute and store it; readers verify it after RS/BCH decoding
 * and before decompression. A mismatch is a clean failure, never a
 * misdecode; the SHA-256 check remains the final oracle. Archives
 * written before the CRC16 migration stored 0 here and are
 * rejected with a specific message (docs/lzrs-format.md).
 */
#ifndef LZRS_LIB_H
#define LZRS_LIB_H

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#include "lzply_lib.h"
#include "rs.h"

#define LZRS_MAGIC "LZRS"
#define LZRS_VERSION 1          /* the only LZRS format version */
#define LZRS_HDR_SIZE 16
#define LZRS_EHDR_SIZE 82
#define LZRS_END_MARKER 0

/* Entry header. rs_level is the RS level (0..4), not a BCH poly
 * id: the BCH poly id lives in bch_poly_id. crc16 is
 * CRC-16/CCITT-FALSE of the blob (see above). */
typedef struct {
    char *path;
    uint8_t level, rs_level, flags, reserved;
    uint64_t orig_size, stored_size, blob_size;
    uint8_t sha[32];
    uint32_t mode;
    uint64_t mtime;
    uint16_t bch_poly_id;
    uint16_t crc16;             /* CRC-16/CCITT-FALSE of the blob */
} lzrs_ehdr_t;

int lzrs_write_entry_header(FILE *f, const lzrs_ehdr_t *h);
/* Returns 0 = entry read, 1 = end marker, -1 = error/truncated. */
int lzrs_read_entry_header(FILE *f, lzrs_ehdr_t *h);
int lzrs_read_global_header(FILE *f, uint32_t *count_out);
void lzrs_write_global_header(FILE *f, uint32_t count, int version);
/* Read the 16-byte global header, returning version and count.
 * Returns 0 on success, -1 if the file is not an LZRS archive. */
int lzrs_read_global_header_full(FILE *f, int *version_out,
                                 uint32_t *count_out);

/* Entry encode: raw file bytes -> stored bytes (lzip -> BCH -> RS).
 * Fills sha_out with SHA-256 of the raw bytes, and (when crc16_out
 * is non-NULL) *crc16_out with CRC-16/CCITT-FALSE of the blob.
 * *poly_id_out / *is_bch_out describe the BCH layer actually used,
 * for the entry header; *level_out is the level actually stored (0
 * when stored uncompressed). rs_level is the RS level (0..4).
 * Returns 0 on success. */
int lzrs_entry_encode(const uint8_t *raw, size_t raw_len, int level,
                      const ecc_opt_t *ecc, int rs_level,
                      uint8_t **stored, size_t *stored_len,
                      size_t *blob_len_out, uint16_t *poly_id_out,
                      int *is_bch_out, int *level_out,
                      uint8_t sha_out[32], uint16_t *crc16_out);

/* Entry decode: stored bytes -> raw file bytes (RS -> BCH -> lzip).
 * Return values: 0 ok, -1 corrupt (RS uncorrectable, BCH
 * uncorrectable, CRC16 mismatch, lzip error, SHA-256 mismatch).
 * *corrected_rs receives the number of RS symbols corrected,
 * *corrected_bch the number of BCH bits corrected. `is_bch` /
 * `poly_id` / `rs_level` come from the entry header. `want_crc16`
 * is the CRC16 from the entry header: the decoded blob is
 * CRC-checked against it before decompression (see entry_decode). */
int lzrs_entry_decode(const uint8_t *stored, size_t stored_len, int level,
                      int is_bch, uint16_t poly_id, int rs_level,
                      const uint8_t want_sha[32], size_t blob_size,
                      uint8_t **raw, size_t *raw_len,
                      int *corrected_rs, int *corrected_bch,
                      uint16_t want_crc16);

/* Scan an LZRS archive and record every entry. Same contract as
 * scan_archive (see lzply_lib.h): returns 0 on success, -1 (with
 * a message) if the file is not a valid LZRS archive, an entry
 * header is corrupt, or there are trailing bytes after the end
 * marker. */
int lzrs_scan_archive(const char *path, int *version_out,
                      uint32_t *count_out, off_t *size_out,
                      scan_list_t *entries, off_t *end_off_out);

#endif /* LZRS_LIB_H */
