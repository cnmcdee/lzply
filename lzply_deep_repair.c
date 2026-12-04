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
 * The archive-walking driver lives in repair_cmd.c (shared with
 * the lzply -r mode); this file is only the option parsing.
 *
 * Exit codes: 0 all entries recovered, 1 usage, 2 I/O error,
 * 3 any entry unrecoverable (matching lzply's EXIT_CORRUPT).
 */
#define _FILE_OFFSET_BITS 64
#define _DEFAULT_SOURCE

#include <getopt.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "deep_repair.h"
#include "lzply_lib.h"
#include "repair_cmd.h"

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

int main(int argc, char **argv)
{
    int max_level = DEEP_MAX_LEVEL;
    double budget = DEEP_DEFAULT_BUDGET_SEC;
    int verbose = 0;
    const char *outdir = "./repaired";
    const char *only_entry = NULL;
    const char *archive = NULL;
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

    return repair_archive(prog, archive, outdir, max_level, budget,
                          only_entry, verbose);
}
