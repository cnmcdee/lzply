/* lzcsv - high-speed CSV compression: column transpose + xz (liblzma).
 *
 * A standalone tool in the lzply repo, completely separate from the
 * lzply FEC core (it does not link liblzply.a). Idea from hot_qwen
 * Cycle 1 (Dec 2026): transpose a CSV column-wise so same-field values
 * become adjacent long runs, then compress with xz. On the 14 CSVs of
 * the fftdict corpus2 the transposed stream compresses to 0.1475 with
 * xz -6 vs 0.1713 direct (-13.9%), 13/14 files win, all round-trips
 * byte-exact.
 *
 * Container (LZCSV v1):
 *   bytes 0..7    magic "LZCSV001"
 *   bytes 8..15   uint64 LE original (CSV) size
 *   bytes 16..23  uint64 LE transposed (COLT1) size
 *   byte 24       xz preset (0-9)
 *   byte 25       flags (bit 0 = extreme)
 *   bytes 26..    xz stream (liblzma, preset, CRC64 check) holding COLT1
 *
 * COLT1 (byte-compatible with /root/hot-qwen/cycle1/transpose.py):
 *   line 1: COLT1 <nrows> <ncols> <crlf:0|1> <trailing_nl:0|1> <uniform:0|1>
 *   if uniform=0: line "COUNTS <len>" then <len> bytes of comma-separated
 *       per-row field counts (ragged rows; padding fields stripped on decode)
 *   per column j: line "COL <len>" then exactly <len> bytes:
 *       the column's raw field texts joined by "\n" (no trailing newline).
 *   Fields containing a raw newline are rejected (same as the prototype).
 *   Mixed line endings (some rows CRLF, some LF) are rejected: the single
 *   crlf flag cannot represent them, and the prototype would silently
 *   mis-round-trip such a file. Consistent endings round-trip exactly.
 *
 * Build: make lzcsv   (needs liblzma-dev; skipped cleanly without it)
 * Usage: lzcsv c [-p N] [-e] [-f] [-v] <in.csv> <out.lzcsv>
 *        lzcsv d [-f] [-v] <in.lzcsv> <out.csv>
 *        lzcsv test <file.csv> ...
 *        lzcsv info <file.lzcsv>
 *        lzcsv raw-enc <in.csv> <out.colt>
 *        lzcsv raw-dec <in.colt> <out.csv>
 *        lzcsv selftest
 *        lzcsv --help
 */
#include <errno.h>
#include <inttypes.h>
#include <lzma.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

#define LZCSV_MAGIC "LZCSV001"
#define LZCSV_MAGIC_LEN 8
#define LZCSV_HEADER_LEN 26
#define LZCSV_VERSION "1.0"

static const char *prog = "lzcsv";

/* ------------------------------------------------------------------ */
/* small helpers                                                       */
/* ------------------------------------------------------------------ */

static void die(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    fprintf(stderr, "%s: ", prog);
    vfprintf(stderr, fmt, ap);
    fputc('\n', stderr);
    va_end(ap);
    exit(1);
}

static void *xmalloc(size_t n) {
    void *p = malloc(n ? n : 1);
    if (!p) die("out of memory");
    return p;
}

static void *xrealloc(void *p, size_t n) {
    void *q = realloc(p, n ? n : 1);
    if (!q) die("out of memory");
    return q;
}

/* Growable byte buffer. */
typedef struct {
    uint8_t *v;
    size_t n, cap;
} buf_t;

static void buf_init(buf_t *b) { b->v = NULL; b->n = 0; b->cap = 0; }

static void buf_reserve(buf_t *b, size_t extra) {
    if (b->n + extra <= b->cap) return;
    size_t nc = b->cap ? b->cap : 4096;
    while (nc < b->n + extra) nc *= 2;
    b->v = xrealloc(b->v, nc);
    b->cap = nc;
}

static void buf_put(buf_t *b, const void *p, size_t n) {
    buf_reserve(b, n);
    memcpy(b->v + b->n, p, n);
    b->n += n;
}

static void buf_putc(buf_t *b, uint8_t c) { buf_put(b, &c, 1); }

static void buf_printf(buf_t *b, const char *fmt, ...) {
    char tmp[256];
    va_list ap;
    va_start(ap, fmt);
    int n = vsnprintf(tmp, sizeof(tmp), fmt, ap);
    va_end(ap);
    if (n < 0) die("format error");
    if ((size_t)n >= sizeof(tmp)) die("internal: formatted header too long");
    buf_put(b, tmp, (size_t)n);
}

static void buf_free(buf_t *b) { free(b->v); b->v = NULL; b->n = b->cap = 0; }

static uint8_t *read_file(const char *path, size_t *len_out) {
    FILE *f = fopen(path, "rb");
    if (!f) die("cannot open %s: %s", path, strerror(errno));
    struct stat st;
    if (fstat(fileno(f), &st) != 0) die("cannot stat %s: %s", path, strerror(errno));
    if (st.st_size < 0) die("%s: bad size", path);
    size_t len = (size_t)st.st_size;
    uint8_t *data = xmalloc(len);
    if (len && fread(data, 1, len, f) != len) die("cannot read %s", path);
    fclose(f);
    *len_out = len;
    return data;
}

static void write_file(const char *path, const uint8_t *data, size_t len, int force) {
    if (!force) {
        struct stat st;
        if (stat(path, &st) == 0) die("%s already exists (use -f to overwrite)", path);
    }
    FILE *f = fopen(path, "wb");
    if (!f) die("cannot open %s for writing: %s", path, strerror(errno));
    if (len && fwrite(data, 1, len, f) != len) die("cannot write %s", path);
    if (fclose(f) != 0) die("cannot close %s", path);
}

static uint64_t rd64le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 7; i >= 0; i--) v = (v << 8) | p[i];
    return v;
}

static void wr64le(uint8_t *p, uint64_t v) {
    for (int i = 0; i < 8; i++) { p[i] = (uint8_t)(v & 0xff); v >>= 8; }
}

/* ------------------------------------------------------------------ */
/* CSV parsing (RFC 4180 quote rules, byte-identical to the COLT1     */
/* Python prototype's split_rows). Fields are slices into the input.  */
/* ------------------------------------------------------------------ */

typedef struct { const uint8_t *p; size_t n; } slice_t;

typedef struct {
    slice_t *fields;   /* flat, row-major, unpadded */
    size_t *row_start; /* index of each row's first field in fields[] */
    size_t *row_count; /* field count per row (before padding) */
    size_t nrows, ncols;
    int crlf, trailing_nl, uniform;
} csv_t;

static void csv_free(csv_t *c) {
    free(c->fields); free(c->row_start); free(c->row_count);
    memset(c, 0, sizeof(*c));
}

/* Parse data into rows/fields. Returns 0 on success, -1 with *err set
 * on a rejected file (embedded newline / mixed line endings). */
static int csv_parse(const uint8_t *data, size_t len, csv_t *csv, const char **err) {
    memset(csv, 0, sizeof(*csv));
    size_t fcap = 0, fn = 0;
    size_t rcap = 0, rn = 0;
    int in_q = 0;
    int crlf = 0, trailing_nl = 0;
    int crlf_rows = 0, lf_rows = 0;
    size_t cur_start = 0;   /* start of the current field */
    size_t row_field_start = 0; /* fields[] index where the current row began */
    size_t i = 0;

    while (i < len) {
        uint8_t b = data[i];
        if (in_q) {
            if (b == 0x22) {  /* " */
                if (i + 1 < len && data[i + 1] == 0x22) { i += 2; continue; }
                in_q = 0;
            }
            i++;
            continue;
        }
        if (b == 0x22 && i == cur_start) {
            /* quote opens a quoted field only at field start (RFC 4180);
             * a quote mid-field is a literal character */
            in_q = 1;
            i++;
        } else if (b == 0x2c) {  /* , */
            if (fn == fcap) { fcap = fcap ? fcap * 2 : 256; csv->fields = xrealloc(csv->fields, fcap * sizeof(slice_t)); }
            csv->fields[fn].p = data + cur_start;
            csv->fields[fn].n = i - cur_start;
            fn++;
            cur_start = i + 1;
            i++;
        } else if (b == 0x0a) {  /* \n: end of row */
            size_t fend = i;
            int this_crlf = 0;
            if (i > cur_start && data[i - 1] == 0x0d) { fend = i - 1; this_crlf = 1; crlf = 1; }
            if (this_crlf) crlf_rows++; else lf_rows++;
            if (fn == fcap) { fcap = fcap ? fcap * 2 : 256; csv->fields = xrealloc(csv->fields, fcap * sizeof(slice_t)); }
            csv->fields[fn].p = data + cur_start;
            csv->fields[fn].n = fend - cur_start;
            fn++;
            if (rn == rcap) { rcap = rcap ? rcap * 2 : 64; csv->row_start = xrealloc(csv->row_start, rcap * sizeof(size_t)); csv->row_count = xrealloc(csv->row_count, rcap * sizeof(size_t)); }
            csv->row_start[rn] = row_field_start;
            csv->row_count[rn] = fn - row_field_start;
            rn++;
            row_field_start = fn;
            cur_start = i + 1;
            i++;
        } else {
            i++;
        }
    }
    /* EOF: leftover field/row (mirrors the prototype exactly). */
    if (cur_start < len || fn > row_field_start) {
        if (fn == fcap) { fcap = fcap ? fcap * 2 : 256; csv->fields = xrealloc(csv->fields, fcap * sizeof(slice_t)); }
        csv->fields[fn].p = data + cur_start;
        csv->fields[fn].n = len - cur_start;
        fn++;
        if (rn == rcap) { rcap = rcap ? rcap * 2 : 64; csv->row_start = xrealloc(csv->row_start, rcap * sizeof(size_t)); csv->row_count = xrealloc(csv->row_count, rcap * sizeof(size_t)); }
        csv->row_start[rn] = row_field_start;
        csv->row_count[rn] = fn - row_field_start;
        rn++;
        trailing_nl = 0;
    } else {
        trailing_nl = 1;  /* data ended exactly on a newline (or is empty) */
    }
    if (len == 0) trailing_nl = 0;

    csv->nrows = rn;
    csv->crlf = crlf;
    csv->trailing_nl = trailing_nl;

    size_t ncols = 0;
    int uniform = 1;
    for (size_t r = 0; r < rn; r++) {
        if (csv->row_count[r] > ncols) ncols = csv->row_count[r];
        if (r && csv->row_count[r] != csv->row_count[0]) uniform = 0;
    }
    csv->ncols = ncols;
    csv->uniform = rn ? uniform : 1;

    if (crlf_rows && lf_rows) {
        *err = "mixed line endings (some rows CRLF, some LF); the single crlf flag cannot represent them";
        return -1;
    }
    /* COLT1 joins column fields with "\n": a field holding a raw newline
     * cannot be represented. Same rejection as the prototype. */
    for (size_t k = 0; k < fn; k++) {
        if (memchr(csv->fields[k].p, '\n', csv->fields[k].n)) {
            *err = "field contains a raw newline (embedded newlines in quoted fields are not supported by the COLT1 transpose)";
            return -1;
        }
    }
    return 0;
}

/* field (row i, col j), honouring ragged-row padding with empty fields */
static slice_t csv_field(const csv_t *csv, size_t i, size_t j) {
    static const uint8_t empty = 0;
    if (j < csv->row_count[i]) return csv->fields[csv->row_start[i] + j];
    slice_t s = { &empty, 0 };
    return s;
}

/* ------------------------------------------------------------------ */
/* COLT1 transpose (byte-compatible with transpose.py)                 */
/* ------------------------------------------------------------------ */

static int colt_encode(const uint8_t *data, size_t len, buf_t *out, const char **err) {
    csv_t csv;
    if (csv_parse(data, len, &csv, err) != 0) return -1;
    buf_printf(out, "COLT1 %zu %zu %d %d %d\n", csv.nrows, csv.ncols,
               csv.crlf, csv.trailing_nl, csv.uniform);
    if (!csv.uniform) {
        buf_t cb;
        buf_init(&cb);
        for (size_t r = 0; r < csv.nrows; r++) {
            if (r) buf_putc(&cb, ',');
            buf_printf(&cb, "%zu", csv.row_count[r]);
        }
        buf_printf(out, "COUNTS %zu\n", cb.n);
        buf_put(out, cb.v, cb.n);
        buf_free(&cb);
    }
    for (size_t j = 0; j < csv.ncols; j++) {
        size_t blen = 0;
        for (size_t r = 0; r < csv.nrows; r++) blen += csv_field(&csv, r, j).n;
        if (csv.nrows) blen += csv.nrows - 1;  /* "\n" separators */
        buf_printf(out, "COL %zu\n", blen);
        for (size_t r = 0; r < csv.nrows; r++) {
            if (r) buf_putc(out, '\n');
            slice_t f = csv_field(&csv, r, j);
            buf_put(out, f.p, f.n);
        }
    }
    csv_free(&csv);
    return 0;
}

/* Parse one "WORD <num>\n" header line at *pos. Advances *pos past it. */
static int colt_header(const uint8_t *data, size_t len, size_t *pos,
                       const char *word, size_t *num) {
    size_t p = *pos;
    size_t eol = p;
    while (eol < len && data[eol] != '\n') eol++;
    if (eol >= len) return -1;
    size_t wlen = strlen(word);
    if (eol - p < wlen + 2 || memcmp(data + p, word, wlen) != 0 || data[p + wlen] != ' ')
        return -1;
    char tmp[32];
    size_t nlen = eol - (p + wlen + 1);
    if (nlen == 0 || nlen >= sizeof(tmp)) return -1;
    memcpy(tmp, data + p + wlen + 1, nlen);
    tmp[nlen] = 0;
    char *end = NULL;
    unsigned long v = strtoul(tmp, &end, 10);
    if (!end || *end) return -1;
    *num = (size_t)v;
    *pos = eol + 1;
    return 0;
}

static int colt_decode(const uint8_t *data, size_t len, buf_t *out, const char **err) {
    size_t pos = 0;
    size_t eol = 0;
    while (eol < len && data[eol] != '\n') eol++;
    if (eol >= len) { *err = "COLT1: truncated header"; return -1; }
    char hdr[128];
    if (eol >= sizeof(hdr)) { *err = "COLT1: header line too long"; return -1; }
    memcpy(hdr, data, eol);
    hdr[eol] = 0;
    long nrows, ncols, crlf, tnl, uniform;
    if (sscanf(hdr, "COLT1 %ld %ld %ld %ld %ld", &nrows, &ncols, &crlf, &tnl, &uniform) != 5 ||
        nrows < 0 || ncols < 0 || (crlf != 0 && crlf != 1) || (tnl != 0 && tnl != 1) ||
        (uniform != 0 && uniform != 1)) {
        *err = "COLT1: bad magic/header";
        return -1;
    }
    if ((nrows == 0) != (ncols == 0)) {
        *err = "COLT1: row/column counts inconsistent";
        return -1;
    }
    pos = eol + 1;

    size_t *counts = NULL;
    if (nrows > 0) {
        counts = xmalloc((size_t)nrows * sizeof(size_t));
        for (long r = 0; r < nrows; r++) counts[r] = (size_t)ncols;
    }
    if (!uniform) {
        size_t clen = 0;
        if (colt_header(data, len, &pos, "COUNTS", &clen) != 0) { *err = "COLT1: bad COUNTS header"; free(counts); return -1; }
        if (pos + clen > len) { *err = "COLT1: truncated COUNTS blob"; free(counts); return -1; }
        /* parse comma-separated decimal counts */
        size_t r = 0;
        size_t p = pos;
        size_t end = pos + clen;
        while (p < end) {
            if (r >= (size_t)nrows) { *err = "COLT1: too many counts"; free(counts); return -1; }
            unsigned long v = 0;
            int ndig = 0;
            while (p < end && data[p] >= '0' && data[p] <= '9') { v = v * 10 + (data[p] - '0'); p++; ndig++; }
            if (!ndig) { *err = "COLT1: bad COUNTS blob"; free(counts); return -1; }
            counts[r++] = (size_t)v;
            if (p < end && data[p] == ',') p++;
            else if (p < end) { *err = "COLT1: bad COUNTS blob"; free(counts); return -1; }
        }
        if (r != (size_t)nrows) { *err = "COLT1: counts length mismatch"; free(counts); return -1; }
        pos = end;
    }

    /* columns: split each COL blob on "\n" into nrows slices */
    slice_t *cols = NULL;  /* ncols x nrows, column-major */
    if (ncols > 0 && nrows > 0) cols = xmalloc((size_t)ncols * (size_t)nrows * sizeof(slice_t));
    for (long j = 0; j < ncols; j++) {
        size_t blen = 0;
        if (colt_header(data, len, &pos, "COL", &blen) != 0) { *err = "COLT1: bad COL header"; free(counts); free(cols); return -1; }
        if (pos + blen > len) { *err = "COLT1: truncated COL blob"; free(counts); free(cols); return -1; }
        const uint8_t *blob = data + pos;
        pos += blen;
        if (blen == 0) {
            for (long r = 0; r < nrows; r++) { cols[(size_t)j * (size_t)nrows + r].p = blob; cols[(size_t)j * (size_t)nrows + r].n = 0; }
        } else {
            size_t start = 0;
            long r = 0;
            for (size_t k = 0; k <= blen; k++) {
                if (k == blen || blob[k] == '\n') {
                    if (r >= nrows) { *err = "COLT1: column field count mismatch"; free(counts); free(cols); return -1; }
                    cols[(size_t)j * (size_t)nrows + r].p = blob + start;
                    cols[(size_t)j * (size_t)nrows + r].n = k - start;
                    r++;
                    start = k + 1;
                }
            }
            if (r != nrows) { *err = "COLT1: column field count mismatch"; free(counts); free(cols); return -1; }
        }
    }
    if (pos != len) { *err = "COLT1: trailing data after last column"; free(counts); free(cols); return -1; }

    if (ncols == 0) { free(counts); free(cols); return 0; }  /* empty input */
    const uint8_t *eolb = crlf ? (const uint8_t *)"\r\n" : (const uint8_t *)"\n";
    size_t eollen = crlf ? 2 : 1;
    for (long i = 0; i < nrows; i++) {
        for (size_t j = 0; j < counts[i]; j++) {
            if (j) buf_putc(out, ',');
            slice_t f = cols[j * (size_t)nrows + (size_t)i];
            buf_put(out, f.p, f.n);
        }
        buf_put(out, eolb, eollen);
    }
    if (!tnl && out->n >= eollen) out->n -= eollen;
    free(counts);
    free(cols);
    return 0;
}

/* ------------------------------------------------------------------ */
/* xz via liblzma (easy encoder, CRC64 check: same stream as xz -6)   */
/* ------------------------------------------------------------------ */

static int xz_compress(const uint8_t *in, size_t in_len, uint32_t preset,
                       uint8_t *out, size_t out_cap, size_t *out_len) {
    /* NOTE: out_pos is in/out and MUST start at 0 (it is the write offset,
     * not the buffer size); passing the capacity here made the encoder
     * think the buffer was already full -> LZMA_BUF_ERROR on every call. */
    size_t out_pos = 0;
    lzma_ret r = lzma_easy_buffer_encode(preset, LZMA_CHECK_CRC64, NULL,
                                         in, in_len, out, &out_pos, out_cap);
    if (r != LZMA_OK) return -1;
    *out_len = out_pos;
    return 0;
}

static int xz_decompress(const uint8_t *in, size_t in_len, uint8_t *out,
                         size_t *out_len) {
    uint64_t memlimit = UINT64_MAX;
    size_t in_pos = 0, out_pos = 0;
    lzma_ret r = lzma_stream_buffer_decode(&memlimit, 0, NULL,
                                           in, &in_pos, in_len,
                                           out, &out_pos, *out_len);
    if (r != LZMA_OK) return -1;
    if (in_pos != in_len) return -1;  /* trailing data */
    *out_len = out_pos;
    return 0;
}

/* ------------------------------------------------------------------ */
/* LZCSV container                                                     */
/* ------------------------------------------------------------------ */

static void put_header(uint8_t *h, uint64_t orig, uint64_t trans,
                       uint8_t preset, uint8_t flags) {
    memcpy(h, LZCSV_MAGIC, LZCSV_MAGIC_LEN);
    wr64le(h + 8, orig);
    wr64le(h + 16, trans);
    h[24] = preset;
    h[25] = flags;
}

static int get_header(const uint8_t *h, size_t len, uint64_t *orig,
                      uint64_t *trans, uint8_t *preset, uint8_t *flags) {
    if (len < LZCSV_HEADER_LEN) return -1;
    if (memcmp(h, LZCSV_MAGIC, LZCSV_MAGIC_LEN) != 0) return -1;
    *orig = rd64le(h + 8);
    *trans = rd64le(h + 16);
    *preset = h[24];
    *flags = h[25];
    if (*preset > 9 || (*flags & ~1u)) return -1;
    return 0;
}

/* ------------------------------------------------------------------ */
/* commands                                                            */
/* ------------------------------------------------------------------ */

static void usage(FILE *f) {
    fprintf(f,
        "lzcsv %s - high-speed CSV compression (column transpose + xz)\n"
        "usage: lzcsv <cmd> [options] <in> [out]\n"
        "  c [-p N] [-e] [-f] [-v] <in.csv> <out.lzcsv>  compress (preset 6 default)\n"
        "  d [-f] [-v] <in.lzcsv> <out.csv>              decompress\n"
        "  test <file.csv> ...                          in-memory round-trip check\n"
        "  info <file.lzcsv>                            show container header\n"
        "  raw-enc <in.csv> <out.colt>                  write COLT1 intermediate\n"
        "  raw-dec <in.colt> <out.csv>                  decode COLT1 intermediate\n"
        "  selftest                                     built-in synthetic tests\n"
        "  --help                                       this text\n"
        "options: -p N  xz preset 0-9 (default 6); -e  extreme (-9e style);\n"
        "         -f  overwrite output; -v  print sizes\n"
        "The COLT1 transpose is byte-compatible with the hot_qwen Cycle 1\n"
        "Python prototype. Fields holding a raw newline and files with mixed\n"
        "line endings are rejected (documented limitation).\n", LZCSV_VERSION);
}

static int do_compress(const char *in_path, const char *out_path,
                       int preset, int extreme, int force, int verbose) {
    size_t in_len = 0;
    uint8_t *in = read_file(in_path, &in_len);
    buf_t trans;
    buf_init(&trans);
    const char *err = NULL;
    if (colt_encode(in, in_len, &trans, &err) != 0) {
        free(in);
        die("%s: %s", in_path, err);
    }
    size_t bound = lzma_stream_buffer_bound(trans.n);
    uint8_t *xz = xmalloc(bound);
    size_t xz_len = 0;
    uint32_t pr = (uint32_t)preset | (extreme ? LZMA_PRESET_EXTREME : 0);
    if (xz_compress(trans.v, trans.n, pr, xz, bound, &xz_len) != 0) {
        free(in); buf_free(&trans); free(xz);
        die("%s: xz compression failed", in_path);
    }
    buf_t file;
    buf_init(&file);
    uint8_t hdr[LZCSV_HEADER_LEN];
    put_header(hdr, (uint64_t)in_len, (uint64_t)trans.n, (uint8_t)preset, extreme ? 1 : 0);
    buf_put(&file, hdr, LZCSV_HEADER_LEN);
    buf_put(&file, xz, xz_len);
    write_file(out_path, file.v, file.n, force);
    if (verbose)
        printf("%s -> %s: %zu -> %zu bytes (ratio %.4f, preset %d%s)\n",
               in_path, out_path, in_len, file.n,
               in_len ? (double)file.n / (double)in_len : 0.0,
               preset, extreme ? "e" : "");
    free(in); buf_free(&trans); free(xz); buf_free(&file);
    return 0;
}

static int do_decompress(const char *in_path, const char *out_path,
                         int force, int verbose) {
    size_t in_len = 0;
    uint8_t *in = read_file(in_path, &in_len);
    uint64_t orig = 0, trans = 0;
    uint8_t preset = 0, flags = 0;
    if (get_header(in, in_len, &orig, &trans, &preset, &flags) != 0) {
        free(in);
        die("%s: not an LZCSV file (bad magic/header)", in_path);
    }
    if (trans > (uint64_t)SIZE_MAX || orig > (uint64_t)SIZE_MAX) {
        free(in);
        die("%s: implausible sizes in header", in_path);
    }
    uint8_t *colt = xmalloc((size_t)trans ? (size_t)trans : 1);
    size_t colt_len = (size_t)trans;
    if (xz_decompress(in + LZCSV_HEADER_LEN, in_len - LZCSV_HEADER_LEN,
                      colt, &colt_len) != 0) {
        free(in); free(colt);
        die("%s: xz stream corrupt or truncated", in_path);
    }
    if (colt_len != (size_t)trans) {
        free(in); free(colt);
        die("%s: transposed size mismatch (header says %llu, got %zu)",
            in_path, (unsigned long long)trans, colt_len);
    }
    buf_t out;
    buf_init(&out);
    const char *err = NULL;
    if (colt_decode(colt, colt_len, &out, &err) != 0) {
        free(in); free(colt); buf_free(&out);
        die("%s: COLT1 decode failed: %s", in_path, err);
    }
    if (out.n != (size_t)orig) {
        free(in); free(colt); buf_free(&out);
        die("%s: output size mismatch (header says %llu, got %zu)",
            in_path, (unsigned long long)orig, out.n);
    }
    write_file(out_path, out.v, out.n, force);
    if (verbose)
        printf("%s -> %s: %zu -> %zu bytes\n", in_path, out_path, in_len, out.n);
    free(in); free(colt); buf_free(&out);
    return 0;
}

static int do_raw_enc(const char *in_path, const char *out_path, int force) {
    size_t in_len = 0;
    uint8_t *in = read_file(in_path, &in_len);
    buf_t trans;
    buf_init(&trans);
    const char *err = NULL;
    if (colt_encode(in, in_len, &trans, &err) != 0) {
        free(in);
        die("%s: %s", in_path, err);
    }
    write_file(out_path, trans.v, trans.n, force);
    free(in); buf_free(&trans);
    return 0;
}

static int do_raw_dec(const char *in_path, const char *out_path, int force) {
    size_t in_len = 0;
    uint8_t *in = read_file(in_path, &in_len);
    buf_t out;
    buf_init(&out);
    const char *err = NULL;
    if (colt_decode(in, in_len, &out, &err) != 0) {
        free(in); buf_free(&out);
        die("%s: %s", in_path, err);
    }
    write_file(out_path, out.v, out.n, force);
    free(in); buf_free(&out);
    return 0;
}

static int do_info(const char *path) {
    size_t len = 0;
    uint8_t *in = read_file(path, &len);
    uint64_t orig = 0, trans = 0;
    uint8_t preset = 0, flags = 0;
    if (get_header(in, len, &orig, &trans, &preset, &flags) != 0) {
        free(in);
        die("%s: not an LZCSV file (bad magic/header)", path);
    }
    printf("%s: LZCSV v1, original %llu bytes, transposed %llu bytes, "
           "xz preset %d%s, container %zu bytes\n",
           path, (unsigned long long)orig, (unsigned long long)trans,
           preset, flags ? "e" : "", len);
    free(in);
    return 0;
}

/* In-memory round-trip of one file; returns 0 on success. */
static int roundtrip_mem(const uint8_t *data, size_t len, const char **err) {
    buf_t trans;
    buf_init(&trans);
    if (colt_encode(data, len, &trans, err) != 0) { buf_free(&trans); return -1; }
    buf_t out;
    buf_init(&out);
    if (colt_decode(trans.v, trans.n, &out, err) != 0) { buf_free(&trans); buf_free(&out); return -1; }
    int ok = (out.n == len && (len == 0 || memcmp(out.v, data, len) == 0));
    if (!ok) *err = "round-trip output differs from input";
    buf_free(&trans); buf_free(&out);
    return ok ? 0 : -1;
}

static int do_test(int nfiles, char **files) {
    int fail = 0;
    for (int i = 0; i < nfiles; i++) {
        size_t len = 0;
        uint8_t *data = read_file(files[i], &len);
        const char *err = NULL;
        if (roundtrip_mem(data, len, &err) == 0) {
            printf("OK   %s (%zu bytes)\n", files[i], len);
        } else {
            printf("FAIL %s: %s\n", files[i], err);
            fail++;
        }
        free(data);
    }
    return fail ? 1 : 0;
}

static int selftest_one(const char *name, const uint8_t *data, size_t len) {
    const char *err = NULL;
    if (roundtrip_mem(data, len, &err) == 0) {
        printf("PASS %s\n", name);
        return 0;
    }
    printf("FAIL %s: %s\n", name, err);
    return 1;
}

static int do_selftest(void) {
    int fail = 0;
    fail += selftest_one("empty", (const uint8_t *)"", 0);
    fail += selftest_one("one-row-no-nl", (const uint8_t *)"a,b,c", 5);
    fail += selftest_one("header-only", (const uint8_t *)"col1,col2,col3\n", 15);
    fail += selftest_one("crlf", (const uint8_t *)"name,age\r\nann,34\r\nbob,29\r\n", 26);
    fail += selftest_one("ragged", (const uint8_t *)"a,b,c\n1,2\n3,4,5,6,7\n8\n", 22);
    fail += selftest_one("quotes", (const uint8_t *)"id,note\n1,\"hello, world\"\n2,\"say \"\"hi\"\"\"\n3,plain \"quoted\" text\n", 62);
    fail += selftest_one("no-trailing-nl", (const uint8_t *)"x,y\n1,2\n3,4", 11);
    fail += selftest_one("single-col", (const uint8_t *)"v\n1\n22\n333\n", 11);
    fail += selftest_one("empty-fields", (const uint8_t *)"a,,c\n,,\n1,2,\n", 13);
    fail += selftest_one("quoted-empty", (const uint8_t *)"a,b\n\"\",x\n", 9);
    printf("selftest: %s\n", fail ? "FAIL" : "all pass");
    return fail ? 1 : 0;
}

int main(int argc, char **argv) {
    if (argc < 2) { usage(stderr); return 2; }
    const char *cmd = argv[1];
    if (!strcmp(cmd, "--help") || !strcmp(cmd, "-h") || !strcmp(cmd, "help")) {
        usage(stdout);
        return 0;
    }
    if (!strcmp(cmd, "selftest")) return do_selftest();

    int preset = 6, extreme = 0, force = 0, verbose = 0;
    int i = 2;
    /* options come after the subcommand */
    while (i < argc && argv[i][0] == '-' && argv[i][1] != 0) {
        if (!strcmp(argv[i], "-p")) {
            if (++i >= argc) { fprintf(stderr, "%s: -p needs a preset\n", prog); return 2; }
            preset = atoi(argv[i]);
            if (preset < 0 || preset > 9) { fprintf(stderr, "%s: preset must be 0-9\n", prog); return 2; }
        } else if (!strcmp(argv[i], "-e")) {
            extreme = 1;
        } else if (!strcmp(argv[i], "-f")) {
            force = 1;
        } else if (!strcmp(argv[i], "-v")) {
            verbose = 1;
        } else {
            fprintf(stderr, "%s: unknown option %s\n", prog, argv[i]);
            return 2;
        }
        i++;
    }
    int npos = argc - i;
    char **pos = argv + i;

    if (!strcmp(cmd, "c")) {
        if (npos != 2) { fprintf(stderr, "usage: lzcsv c [-p N] [-e] [-f] [-v] <in.csv> <out.lzcsv>\n"); return 2; }
        return do_compress(pos[0], pos[1], preset, extreme, force, verbose);
    }
    if (!strcmp(cmd, "d")) {
        if (npos != 2) { fprintf(stderr, "usage: lzcsv d [-f] [-v] <in.lzcsv> <out.csv>\n"); return 2; }
        return do_decompress(pos[0], pos[1], force, verbose);
    }
    if (!strcmp(cmd, "test")) {
        if (npos < 1) { fprintf(stderr, "usage: lzcsv test <file.csv> ...\n"); return 2; }
        return do_test(npos, pos);
    }
    if (!strcmp(cmd, "info")) {
        if (npos != 1) { fprintf(stderr, "usage: lzcsv info <file.lzcsv>\n"); return 2; }
        return do_info(pos[0]);
    }
    if (!strcmp(cmd, "raw-enc")) {
        if (npos != 2) { fprintf(stderr, "usage: lzcsv raw-enc <in.csv> <out.colt>\n"); return 2; }
        return do_raw_enc(pos[0], pos[1], force);
    }
    if (!strcmp(cmd, "raw-dec")) {
        if (npos != 2) { fprintf(stderr, "usage: lzcsv raw-dec <in.colt> <out.csv>\n"); return 2; }
        return do_raw_dec(pos[0], pos[1], force);
    }
    fprintf(stderr, "%s: unknown command '%s'\n", prog, cmd);
    usage(stderr);
    return 2;
}
