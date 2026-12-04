/* repair_cmd.h - shared archive repair driver.
 *
 * repair_archive() is the archive-walking repair loop used by both
 * the lzply -r mode and the lzply_deep_repair binary: it validates
 * the archive, then attempts the escalating deep-repair ladder
 * (L0-L3) per entry, writing recovered files under outdir.
 * Returns the worst exit code: 0 all entries recovered, 2 I/O
 * error, 3 any entry unrecoverable (matching lzply's EXIT_*).
 */
#ifndef LZPLY_REPAIR_CMD_H
#define LZPLY_REPAIR_CMD_H

int repair_archive(const char *prog, const char *archive,
                   const char *outdir, int max_level, double budget,
                   const char *only_entry, int verbose);

#endif /* LZPLY_REPAIR_CMD_H */
