/* corrupt_run.c - flip N consecutive bytes in a file, starting at
 * an absolute offset. The counterpart of corrupt.c (which flips
 * bytes at pseudo-random offsets) for burst-error testing: a
 * contiguous run of damaged bytes is what a burst error looks
 * like on disk, and it is what Reed-Solomon is for.
 *
 * Usage: corrupt_run <file> <start> <count> [xor]
 * Flips `count` bytes starting at `start` by XORing each with
 * `xor` (default 0xff). Prints the range flipped.
 */
#include <stdio.h>
#include <stdlib.h>
#include <stdint.h>

int main(int argc, char **argv)
{
    const char *path;
    long start, count, xorv = 0xff;
    FILE *f;
    long size, i;
    uint8_t *data;

    if (argc < 4) {
        fprintf(stderr, "Usage: %s <file> <start> <count> [xor]\n",
                argv[0]);
        return 1;
    }
    path = argv[1];
    start = atol(argv[2]);
    count = atol(argv[3]);
    if (argc >= 5)
        xorv = strtol(argv[4], NULL, 0) & 0xff;

    f = fopen(path, "r+b");
    if (!f) {
        perror("open");
        return 1;
    }
    fseek(f, 0, SEEK_END);
    size = ftell(f);
    if (start < 0 || count < 0 || start + count > size) {
        fprintf(stderr, "corrupt_run: bad range (start=%ld count=%ld size=%ld)\n",
                start, count, size);
        fclose(f);
        return 1;
    }
    data = malloc((size_t)(count ? count : 1));
    if (!data) {
        fclose(f);
        return 1;
    }
    fseek(f, start, SEEK_SET);
    if (count > 0 && fread(data, 1, (size_t)count, f) != (size_t)count) {
        fclose(f);
        free(data);
        return 1;
    }
    for (i = 0; i < count; i++)
        data[i] ^= (uint8_t)xorv;
    fseek(f, start, SEEK_SET);
    if (count > 0)
        fwrite(data, 1, (size_t)count, f);
    printf("%ld..%ld\n", start, start + count - 1);
    fclose(f);
    free(data);
    return 0;
}
