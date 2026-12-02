/* lzrs_lib.c - LZRS v1 archive format and per-entry pipeline.
 *
 * The entry pipeline is lzply v4 with one more layer on the
 * outside: raw -> lzip compress (or store) -> BCH encode -> RS
 * encode. RS is the outer layer because it corrects whole-byte
 * and burst errors, which is what a damaged block looks like
 * after the inner layers have done their work; BCH stays
 * responsible for scattered bit errors. Decode runs the layers
 * in reverse (RS, then BCH with its two-pass hash-gated repair,
 * then lzip), and the SHA-256 check at the end is the oracle for
 * the whole stack: no data is returned unless it hashes.
 *
 * Format: see lzrs_lib.h. The entry header is the v5 80-byte
 * layout plus bch_poly_id before the header CRC, which covers the
 * 78 bytes before it. The BCH poly id needed its own field because
 * rs_level now means the RS level (0..4), not the low byte of the
 * poly id.
 */
#define _FILE_OFFSET_BITS 64
#define _DEFAULT_SOURCE

#include "lzrs_lib.h"

#include <errno.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "bch.h"
#include "sha256.h"

/* Entry encode: raw file bytes -> stored bytes.
 * Runs the lzply v4 entry_encode (lzip -> BCH), then RS-encodes
 * the result when rs_level > 0. blob_len_out is the compressed
 * stream length before BCH and RS, exactly as in v4, so a decoder
 * can reconstruct every layer length from the header alone:
 * BCH length from blob_size + poly id, RS length from the BCH
 * length + parity. Returns 0 on success. */
int lzrs_entry_encode(const uint8_t *raw, size_t raw_len, int level,
                      const ecc_opt_t *ecc, int rs_level,
                      uint8_t **stored, size_t *stored_len,
                      size_t *blob_len_out, uint16_t *poly_id_out,
                      int *is_bch_out, int *level_out,
                      uint8_t sha_out[32], uint16_t *crc16_out)
{
    uint8_t *bch_stored = NULL, *rs_out = NULL;
    size_t bch_len = 0, blob_len = 0, rs_len = 0;
    int parity;
    if (rs_level < 0 || rs_level > 4)
        return -1;
    parity = rs_parity_for_level(rs_level);
    if (entry_encode(raw, raw_len, level, ecc,
                     &bch_stored, &bch_len, &blob_len, poly_id_out,
                     is_bch_out, level_out, sha_out, crc16_out) != 0)
        return -1;
    if (parity == 0) {
        *stored = bch_stored;
        *stored_len = bch_len;
        *blob_len_out = blob_len;
        return 0;
    }
    rs_len = rs_encoded_len(bch_len, parity);
    rs_out = xmalloc(rs_len ? rs_len : 1);
    if (rs_encode(bch_stored, bch_len, parity, rs_out) != rs_len) {
        free(bch_stored);
        free(rs_out);
        return -1;
    }
    free(bch_stored);
    *stored = rs_out;
    *stored_len = rs_len;
    *blob_len_out = blob_len;
    return 0;
}

/* Entry decode: stored bytes -> raw file bytes.
 * RS-decodes first (when rs_level > 0), then hands the result to
 * the v4 entry_decode (BCH two-pass + lzip + SHA-256). The BCH
 * length is reconstructed from blob_size + poly id, and the RS
 * length is checked against it, so a truncated or mis-sized
 * entry fails here instead of decoding garbage. Returns 0 on
 * success, -1 on any failure. */
int lzrs_entry_decode(const uint8_t *stored, size_t stored_len, int level,
                      int is_bch, uint16_t poly_id, int rs_level,
                      const uint8_t want_sha[32], size_t blob_size,
                      uint8_t **raw, size_t *raw_len,
                      int *corrected_rs, int *corrected_bch,
                      uint16_t want_crc16)
{
    const bch_poly_t *poly = NULL;
    size_t bch_len;
    int parity, corr_rs = 0, corr_bch = 0, rc;
    *corrected_rs = 0;
    *corrected_bch = 0;
    *raw = NULL;
    *raw_len = 0;
    if (rs_level < 0 || rs_level > 4)
        return -1;
    parity = rs_parity_for_level(rs_level);
    if (is_bch) {
        poly = bch_poly_by_id(poly_id);
        if (!poly)
            return -1;
        bch_len = bch_encoded_len(blob_size, poly);
    } else {
        bch_len = blob_size;
    }
    if (parity == 0) {
        if (stored_len != bch_len)
            return -1;
        rc = entry_decode(stored, stored_len, level,
                          is_bch, poly_id, want_sha, blob_size,
                          raw, raw_len, &corr_bch, want_crc16);
        if (rc != 0)
            return -1;
        *corrected_bch = corr_bch;
        return 0;
    }
    if (stored_len != rs_encoded_len(bch_len, parity))
        return -1;
    {
        uint8_t *bch_stored = xmalloc(bch_len ? bch_len : 1);
        if (rs_decode(stored, stored_len, bch_len, parity,
                      bch_stored, &corr_rs) != 0) {
            free(bch_stored);
            return -1;
        }
        rc = entry_decode(bch_stored, bch_len, level,
                          is_bch, poly_id, want_sha, blob_size,
                          raw, raw_len, &corr_bch, want_crc16);
        free(bch_stored);
        if (rc != 0)
            return -1;
        *corrected_rs = corr_rs;
        *corrected_bch = corr_bch;
        return 0;
    }
}

/* Entry header I/O. Layout (82 bytes, little-endian):
 *   u16 path_len, u8 level, u8 rs_level, u8 flags, u8 reserved,
 *   u64 orig_size, u64 stored_size, u64 blob_size, u8 sha256[32],
 *   u32 mode, u64 mtime, u16 bch_poly_id, u16 crc16,
 *   u32 header_crc32 (covers the 78 bytes before it).
 * crc16 is CRC-16/CCITT-FALSE of the blob (0xFFFF for a directory
 * entry, whose blob is empty). */

int lzrs_write_entry_header(FILE *f, const lzrs_ehdr_t *h)
{
    uint8_t buf[LZRS_EHDR_SIZE];
    size_t plen = strlen(h->path);
    if (plen > 65535)
        return -1;
    memset(buf, 0, sizeof buf);
    put16le(buf + 0, (uint16_t)plen);
    buf[2] = h->level;
    buf[3] = h->rs_level;
    buf[4] = h->flags;
    buf[5] = h->reserved;
    put64le(buf + 6, h->orig_size);
    put64le(buf + 14, h->stored_size);
    put64le(buf + 22, h->blob_size);
    memcpy(buf + 30, h->sha, 32);
    put32le(buf + 62, h->mode);
    put64le(buf + 66, h->mtime);
    put16le(buf + 74, h->bch_poly_id);
    put16le(buf + 76, h->crc16);
    put32le(buf + 78, crc32_of(buf, 78));
    if (fwrite(buf, 1, sizeof buf, f) != sizeof buf)
        return -1;
    if (plen > 0 && fwrite(h->path, 1, plen, f) != plen)
        return -1;
    return 0;
}

/* Returns 0 = entry read, 1 = end marker, -1 = error/truncated. */
int lzrs_read_entry_header(FILE *f, lzrs_ehdr_t *h)
{
    uint8_t buf[LZRS_EHDR_SIZE];
    uint16_t plen;
    uint32_t want_crc, got_crc;
    memset(h, 0, sizeof *h);
    if (fread(buf, 1, 2, f) != 2)
        return -1;
    plen = get16le(buf);
    if (plen == 0)
        return 1;
    if (fread(buf + 2, 1, LZRS_EHDR_SIZE - 2, f) != LZRS_EHDR_SIZE - 2)
        return -1;
    want_crc = get32le(buf + 78);
    put32le(buf + 78, 0);
    got_crc = crc32_of(buf, 78);
    put32le(buf + 78, want_crc);
    if (got_crc != want_crc)
        return -1;
    h->level = buf[2];
    h->rs_level = buf[3];
    h->flags = buf[4];
    h->reserved = buf[5];
    h->orig_size = get64le(buf + 6);
    h->stored_size = get64le(buf + 14);
    h->blob_size = get64le(buf + 22);
    memcpy(h->sha, buf + 30, 32);
    h->mode = get32le(buf + 62);
    h->mtime = get64le(buf + 66);
    h->bch_poly_id = get16le(buf + 74);
    h->crc16 = get16le(buf + 76);
    if (h->level > 9)
        return -1;
    if (h->rs_level > 4)
        return -1;
    if (h->flags & FLAG_BCH) {
        if (!bch_poly_by_id(h->bch_poly_id))
            return -1;
    } else if (h->bch_poly_id != 0) {
        return -1;
    }
    /* crc16 is the blob CRC16 (see lzrs_lib.h). It is verified at
     * decode time by entry_decode / lzrs_entry_decode, not here:
     * header-only readers (-l / -i) must work without the data. */
    h->path = xmalloc((size_t)plen + 1);
    if (fread(h->path, 1, plen, f) != plen) {
        free(h->path);
        h->path = NULL;
        return -1;
    }
    h->path[plen] = 0;
    /* Reject paths that would escape the destination directory. */
    if (h->path[0] == 0x2f /* slash, written hex: a quoted char literal cannot pass through the ssh heredoc */ || strstr(h->path, "/../") != NULL ||
        strcmp(h->path, "..") == 0 ||
        (plen >= 3 && strcmp(h->path + plen - 3, "/..") == 0)) {
        free(h->path);
        h->path = NULL;
        return -1;
    }
    return 0;
}

int lzrs_read_global_header(FILE *f, uint32_t *count_out)
{
    uint8_t buf[LZRS_HDR_SIZE];
    if (fread(buf, 1, sizeof buf, f) != sizeof buf)
        return -1;
    if (memcmp(buf, LZRS_MAGIC, 4) != 0 || buf[4] != LZRS_VERSION)
        return -1;
    *count_out = get32le(buf + 6);
    return 0;
}

void lzrs_write_global_header(FILE *f, uint32_t count, int version)
{
    uint8_t buf[LZRS_HDR_SIZE];
    memset(buf, 0, sizeof buf);
    memcpy(buf, LZRS_MAGIC, 4);
    buf[4] = (uint8_t)version;
    buf[5] = 0;
    put32le(buf + 6, count);
    fwrite(buf, 1, sizeof buf, f);
}

int lzrs_read_global_header_full(FILE *f, int *version_out,
                                 uint32_t *count_out)
{
    uint8_t buf[LZRS_HDR_SIZE];
    if (fread(buf, 1, sizeof buf, f) != sizeof buf)
        return -1;
    if (memcmp(buf, LZRS_MAGIC, 4) != 0 || buf[4] != LZRS_VERSION)
        return -1;
    *version_out = buf[4];
    *count_out = get32le(buf + 6);
    return 0;
}

/* Scan an LZRS archive and record every entry. Same contract as
 * scan_archive: on success *end_off_out is the file offset of the
 * 2-byte end marker (which must be the last 2 bytes of the file).
 * Returns -1 (with a message) if the file is not a valid LZRS
 * archive, an entry header is corrupt, or there are trailing
 * bytes after the end marker. */
int lzrs_scan_archive(const char *path, int *version_out,
                      uint32_t *count_out, off_t *size_out,
                      scan_list_t *entries, off_t *end_off_out)
{
    struct stat st;
    FILE *f = fopen(path, "rb");
    off_t end_off;
    if (!f) {
        fprintf(stderr, "%s: cannot open %s: %s\n", lzply_progname, path,
                strerror(errno));
        return -1;
    }
    if (fstat(fileno(f), &st) != 0) {
        fclose(f);
        return -1;
    }
    if (lzrs_read_global_header_full(f, version_out, count_out) != 0) {
        fprintf(stderr, "%s: %s is not an lz_rs archive (bad magic/version)\n",
                lzply_progname, path);
        fclose(f);
        return -1;
    }
    memset(entries, 0, sizeof *entries);
    for (;;) {
        off_t off = ftello(f);
        lzrs_ehdr_t h;
        int r = lzrs_read_entry_header(f, &h);
        if (r == 1) {           /* end marker */
            end_off = off;
            break;
        }
        if (r < 0) {
            fprintf(stderr, "%s: %s is truncated or has a corrupt entry header\n",
                    lzply_progname, path);
            scan_list_free(entries);
            fclose(f);
            return -1;
        }
        if (entries->len == entries->cap) {
            entries->cap = entries->cap ? entries->cap * 2 : 64;
            entries->v = xrealloc(entries->v,
                                  entries->cap * sizeof(scan_entry_t));
        }
        entries->v[entries->len].path = h.path;   /* take ownership */
        entries->v[entries->len].offset = off;
        entries->v[entries->len].total_len =
            LZRS_EHDR_SIZE + (uint64_t)strlen(h.path) + h.stored_size;
        entries->v[entries->len].is_dir = (h.flags & FLAG_ISDIR) != 0;
        entries->len++;
        if (fseeko(f, (off_t)h.stored_size, SEEK_CUR) != 0) {
            fprintf(stderr, "%s: %s is truncated\n", lzply_progname, path);
            scan_list_free(entries);
            fclose(f);
            return -1;
        }
    }
    if (end_off != (off_t)st.st_size - 2 || ftello(f) != st.st_size) {
        fprintf(stderr, "%s: %s has trailing bytes after the end marker\n",
                lzply_progname, path);
        scan_list_free(entries);
        fclose(f);
        return -1;
    }
    *size_out = st.st_size;
    *end_off_out = end_off;
    fclose(f);
    return 0;
}
