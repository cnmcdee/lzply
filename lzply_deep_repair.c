/* lzply_deep_repair.c - repair entries past the BCH limit t.
 *
 * Usage:
 *   lzply_deep_repair [-l max-level] [--time-budget seconds] [-v]
 *                     [-o outdir] [--entry name] archive
 *
 * Reads an LZPL v5 or LZRS v1 archive and attempts, per entry, the
 * escalating repair ladder from deep_repair.h (L0 standard decode
 * to t, L1 Chase-1 flips, L2 Chase-2 flips, L3 cross-block list
 * decoding), with the entry's CRC16 as the fast oracle and SHA-256
 * as the final oracle. Recovered entries are written under outdir
 * (default ./repaired), preserving their stored paths. Nothing is
 * ever written unless it passes both oracles.
 *
 * Per entry it reports the level the repair landed at and the
 * per-level timing -- the "time of arrival": how long each level
 * took, how many candidates were tried, how many the CRC rejected,
 * and how many bits were corrected. -v adds the per-level trial
 * counts (BM trials, splitting-filter passes, valid codewords).
 *
 * Exit codes: 0 all entries recovered, 1 usage, 2 I/O error,
 * 3 any entry unrecoverable (matching lzply's EXIT_CORRUPT).
 */
#define _FILE_OFFSET_BITS 64
#define _DEFAULT_SOURCE

#include <errno.h>
#include <fcntl.h>
#include <getopt.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

#include "bch.h"
#include "deep_repair.h"
#include "lzply_lib.h"
#include "lzrs_lib.h"

static const char *prog = "lzply_deep_repair";

static void usage(void)
{
    fprintf(stderr,
            "Usage: %s [-l max-level 0..3] [--time-budget seconds] [-v]\n"
            "           [-o outdir] [--entry name] archive\n"
            "  -l N            highest repair level to attempt (default 3)\n"
            "  --time-budget S wall-clock budget per entry, seconds (default %.0f)\n"
            "  -v              verbose: per-level trial counts\n"
            "  -o DIR          output directory for recovered files (default ./repaired)\n"
            "  --entry NAME    repair only the entry with this stored path\n"
            "Levels: L0 standard decode to t, L1 Chase-1 flips,\n"
            "L2 Chase-2 flips, L3 cross-block list decoding.\n",
            prog, DEEP_DEFAULT_BUDGET_SEC);
}

/* mkdir -p (mode 0755 for created parents). Returns 0 on success. */
static int mkdir_p(const char *path, mode_t mode)
{
    char *tmp = xstrdup(path);
    size_t n = strlen(tmp);
    size_t i;
    if (n == 0) {
        free(tmp);
        return 0;
    }
    while (n > 1 && tmp[n - 1] == '/')
        tmp[--n] = '\0';
    for (i = 1; i <= n; i++) {
        if (tmp[i] == '/' || tmp[i] == '\0') {
            char save = tmp[i];
            struct stat st;
            tmp[i] = '\0';
            if (stat(tmp, &st) != 0) {
                if (mkdir(tmp, mode) != 0 && errno != EEXIST) {
                    free(tmp);
                    return -1;
                }
            } else if (!S_ISDIR(st.st_mode)) {
                free(tmp);
                return -1;
            }
            tmp[i] = save;
        }
    }
    free(tmp);
    return 0;
}

static int write_out_file(const char *path, const uint8_t *data, size_t len,
                          uint32_t mode)
{
    FILE *f = fopen(path, "wb");
    if (!f)
        return -1;
    if (len > 0 && fwrite(data, 1, len, f) != len) {
        fclose(f);
        return -1;
    }
    if (fclose(f) != 0)
        return -1;
    if (mode)
        chmod(path, (mode_t)(mode & 07777));
    return 0;
}

int main(int argc, char **argv)
{
    int max_level = DEEP_MAX_LEVEL;
    double budget = DEEP_DEFAULT_BUDGET_SEC;
    int verbose = 0;
    const char *outdir = "./repaired";
    const char *only_entry = NULL;
    const char *archive = NULL;
    int is_lzrs = 0;
    FILE *f = NULL;
    uint8_t magic[4];
    int opt;
    static struct option long_opts[] = {
        { "time-budget", required_argument, NULL, 1000 },
        { "entry", required_argument, NULL, 1001 },
        { "help", no_argument, NULL, 'h' },
        { NULL, 0, NULL, 0 }
    };

    lzply_set_progname(prog);
    while ((opt = getopt_long(argc, argv, "l:vo:h", long_opts, NULL)) != -1) {
        switch (opt) {
        case 'l':
            max_level = atoi(optarg);
            if (max_level < 0 || max_level > DEEP_MAX_LEVEL) {
                fprintf(stderr, "%s: level must be 0..%d\n",
                        prog, DEEP_MAX_LEVEL);
                return EXIT_USAGE;
            }
            break;
        case 'v':
            verbose = 1;
            break;
        case 'o':
            outdir = optarg;
            break;
        case 1000:
            budget = atof(optarg);
            if (budget <= 0) {
                fprintf(stderr, "%s: --time-budget must be > 0\n", prog);
                return EXIT_USAGE;
            }
            break;
        case 1001:
            only_entry = optarg;
            break;
        case 'h':
            usage();
            return 0;
        default:
            usage();
            return EXIT_USAGE;
        }
    }
    if (optind + 1 != argc) {
        usage();
        return EXIT_USAGE;
    }
    archive = argv[optind];

    f = fopen(archive, "rb");
    if (!f) {
        fprintf(stderr, "%s: cannot open %s: %s\n", prog, archive,
                strerror(errno));
        return EXIT_IO;
    }
    if (fread(magic, 1, 4, f) != 4) {
        fprintf(stderr, "%s: %s is too short to be an archive\n",
                prog, archive);
        fclose(f);
        return EXIT_CORRUPT;
    }
    if (memcmp(magic, "LZRS", 4) == 0)
        is_lzrs = 1;
    else if (memcmp(magic, "LZPL", 4) != 0) {
        fprintf(stderr, "%s: %s is not an LZPL or LZRS archive\n",
                prog, archive);
        fclose(f);
        return EXIT_CORRUPT;
    }
    /* Validate the archive up front (version, headers, end marker),
     * so a structurally broken archive fails before any repair is
     * attempted. The scan also gives the clear v4 message for old
     * LZPL archives. */
    {
        int version = 0;
        uint32_t count = 0;
        off_t size = 0, end_off = 0;
        scan_list_t entries;
        int s;
        rewind(f);
        if (is_lzrs)
            s = lzrs_scan_archive(archive, &version, &count, &size,
                                  &entries, &end_off);
        else
            s = scan_archive(archive, &version, &count, &size,
                             &entries, &end_off);
        if (s != 0) {
            fclose(f);
            return EXIT_CORRUPT;
        }
        scan_list_free(&entries);
        rewind(f);
    }
    if (mkdir_p(outdir, 0755) != 0) {
        fprintf(stderr, "%s: cannot create output directory %s: %s\n",
                prog, outdir, strerror(errno));
        fclose(f);
        return EXIT_IO;
    }

    /* Skip the 16-byte global header; then walk the entries. */
    if (fseeko(f, 16, SEEK_SET) != 0) {
        fprintf(stderr, "%s: cannot seek in %s\n", prog, archive);
        fclose(f);
        return EXIT_IO;
    }
    {
        int worst = 0;
        long n_ok = 0, n_fail = 0, n_dir = 0;
        long landed[4] = { 0, 0, 0, 0 };
        double t_start = bch_now();
        for (;;) {
            char *path = NULL;
            int level = 0, is_bch = 0, rs_level = 0, is_dir = 0;
            uint16_t poly_id = 0, want_crc16 = 0;
            uint64_t stored_size = 0, blob_size = 0, orig_size = 0;
            uint32_t mode = 0;
            uint8_t sha[32];
            uint8_t *stored = NULL;
            int r;
            if (is_lzrs) {
                lzrs_ehdr_t h;
                r = lzrs_read_entry_header(f, &h);
                if (r == 1)
                    break;
                if (r < 0) {
                    fprintf(stderr, "%s: truncated or corrupt entry header\n",
                            prog);
                    worst = EXIT_CORRUPT;
                    break;
                }
                path = h.path;
                level = h.level;
                is_bch = (h.flags & FLAG_BCH) != 0;
                rs_level = h.rs_level;
                is_dir = (h.flags & FLAG_ISDIR) != 0;
                poly_id = h.bch_poly_id;
                want_crc16 = h.crc16;
                stored_size = h.stored_size;
                blob_size = h.blob_size;
                orig_size = h.orig_size;
                mode = h.mode;
                memcpy(sha, h.sha, 32);
            } else {
                ehdr_t h;
                r = read_entry_header(f, &h);
                if (r == 1)
                    break;
                if (r < 0) {
                    fprintf(stderr, "%s: truncated or corrupt entry header\n",
                            prog);
                    worst = EXIT_CORRUPT;
                    break;
                }
                path = h.path;
                level = h.level;
                is_bch = (h.flags & FLAG_BCH) != 0;
                rs_level = 0;
                is_dir = (h.flags & FLAG_ISDIR) != 0;
                poly_id = (uint16_t)(h.rs_level |
                                     ((uint16_t)h.reserved << 8));
                want_crc16 = h.crc16;
                stored_size = h.stored_size;
                blob_size = h.blob_size;
                orig_size = h.orig_size;
                mode = h.mode;
                memcpy(sha, h.sha, 32);
            }
            stored = xmalloc(stored_size ? (size_t)stored_size : 1);
            if (stored_size > 0 &&
                fread(stored, 1, (size_t)stored_size, f) !=
                    (size_t)stored_size) {
                fprintf(stderr, "%s: truncated data for %s\n", prog, path);
                free(stored);
                free(path);
                worst = EXIT_CORRUPT;
                break;
            }
            if (only_entry && strcmp(path, only_entry) != 0) {
                free(stored);
                free(path);
                continue;
            }
            if (is_dir) {
                char *dp = xmalloc(strlen(outdir) + strlen(path) + 2);
                sprintf(dp, "%s/%s", outdir, path);
                if (mkdir_p(dp, mode ? (mode_t)(mode & 07777) : 0755) != 0)
                    fprintf(stderr, "%s: cannot create directory %s: %s\n",
                            prog, dp, strerror(errno));
                free(dp);
                free(stored);
                free(path);
                n_dir++;
                continue;
            }
            {
                uint8_t *raw = NULL;
                size_t raw_len = 0;
                deep_stats_t st;
                int drc = deep_repair_entry(stored, (size_t)stored_size,
                                            level, is_bch, poly_id,
                                            rs_level, sha,
                                            (size_t)blob_size, want_crc16,
                                            max_level, budget,
                                            &raw, &raw_len, &st);
                free(stored);
                if (drc != 0) {
                    printf("%s: FAILED (stage %s) after %.3fs, "
                           "cands %ld crc-rejects %ld sha-rejects %ld\n",
                           path, st.fail_stage, st.t_total,
                           st.cands_tried, st.crc_rejects, st.sha_rejects);
                    if (verbose) {
                        int lv;
                        for (lv = 0; lv <= DEEP_MAX_LEVEL; lv++)
                            printf("  L%d: %.3fs trials %ld split %ld "
                                   "codewords %ld\n", lv, st.t_level[lv],
                                   st.trials[lv], st.split_pass[lv],
                                   st.codewords[lv]);
                        printf("  blocks %ld/%ld failed%s\n",
                               st.blocks_failed, st.blocks_total,
                               st.partial ? " (partial: budget hit)" : "");
                    }
                    n_fail++;
                    if (EXIT_CORRUPT > worst)
                        worst = EXIT_CORRUPT;
                    free(path);
                    continue;
                }
                if (raw_len != orig_size) {
                    fprintf(stderr, "%s: %s: size mismatch after repair "
                            "(got %zu, expected %llu)\n", prog, path,
                            raw_len, (unsigned long long)orig_size);
                    free(raw);
                    free(path);
                    n_fail++;
                    if (EXIT_CORRUPT > worst)
                        worst = EXIT_CORRUPT;
                    continue;
                }
                {
                    char *dp = xmalloc(strlen(outdir) + strlen(path) + 2);
                    char *pd;
                    sprintf(dp, "%s/%s", outdir, path);
                    pd = parent_dir(dp);
                    if (mkdir_p(pd, 0755) != 0)
                        fprintf(stderr, "%s: cannot create %s: %s\n",
                                prog, pd, strerror(errno));
                    free(pd);
                    if (write_out_file(dp, raw, raw_len, mode) != 0) {
                        fprintf(stderr, "%s: cannot write %s: %s\n",
                                prog, dp, strerror(errno));
                        if (EXIT_IO > worst)
                            worst = EXIT_IO;
                        free(dp);
                        free(raw);
                        free(path);
                        continue;
                    }
                    free(dp);
                }
                {
                    char rssuf[48];
                    rssuf[0] = '\0';
                    if (st.rs_corrected > 0)
                        snprintf(rssuf, sizeof rssuf,
                                 " (RS corrected %d symbols)",
                                 st.rs_corrected);
                    printf("%s: RECOVERED at L%d in %.3fs "
                           "(L0 %.3fs, L1 %.3fs, L2 %.3fs, L3 %.3fs) "
                           "cands %ld crc-rejects %ld sha-rejects %ld "
                           "bch-corrected %d%s\n",
                           path, st.level_landed, st.t_total,
                           st.t_level[0], st.t_level[1], st.t_level[2],
                           st.t_level[3], st.cands_tried, st.crc_rejects,
                           st.sha_rejects, st.bch_corrected, rssuf);
                }
                if (verbose) {
                    int lv;
                    for (lv = 0; lv <= DEEP_MAX_LEVEL; lv++)
                        printf("  L%d: %.3fs trials %ld split %ld "
                               "codewords %ld\n", lv, st.t_level[lv],
                               st.trials[lv], st.split_pass[lv],
                               st.codewords[lv]);
                    printf("  blocks %ld/%ld failed%s\n",
                           st.blocks_failed, st.blocks_total,
                           st.partial ? " (partial: budget hit)" : "");
                }
                landed[st.level_landed]++;
                n_ok++;
                free(raw);
                free(path);
            }
        }
        printf("deep repair: %ld recovered (L0 %ld, L1 %ld, L2 %ld, "
               "L3 %ld), %ld failed, %ld directories, %.3fs total\n",
               n_ok, landed[0], landed[1], landed[2], landed[3],
               n_fail, n_dir, bch_now() - t_start);
        fclose(f);
        return worst;
    }
}
