/* pingz.c -- parallel gzip using zlib-ng
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include "pz.h"
#include "pz_port.h"

int pz_error(const char *format, ...) {
    va_list args;

    va_start(args, format);
    fputs("pingz: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return -1;
}

static void show_help(void) {
    printf("Usage: pingz [options] < input > output\n\n"
           "  -0 to -9 : compression level\n"
           "  -b size : block size in KiB (default 1024, or 128 with --no-index)\n"
           "  -d : decompress\n"
           "  --no-index : smaller output that cannot be decompressed in parallel\n"
           "  -p count : number of threads\n"
           "  -h : show this help\n"
           "  -V : show the version\n");
}

/* ===========================================================================
 * Parse a whole number. Returns fallback if text is not a number between min and max.
 */
static int64_t parse_number(const char *text, int64_t min, int64_t max, int64_t fallback) {
    char *end;
    long long value = strtoll(text, &end, 10);

    return end == text || *end != 0 || value < min || value > max ? fallback : value;
}

int main(int argc, char **argv) {
    pz_options opts = {6, 0, 0, 1};
    int64_t block_kib = 0;
    int decompress = 0;
    int status;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0)
            decompress = 1;
        else if (argv[i][0] == '-' && argv[i][1] >= '0' && argv[i][1] <= '9' && argv[i][2] == 0)
            opts.level = argv[i][1] - '0';
        else if (strcmp(argv[i], "--no-index") == 0)
            opts.independent = 0;
        else if (strcmp(argv[i], "-b") == 0 && i + 1 < argc) {
            block_kib = parse_number(argv[++i], PZ_MIN_BLOCK / 1024, PZ_MAX_BLOCK / 1024, -1);
            if (block_kib < 0) {
                pz_error("invalid block size: %s", argv[i]);
                return 64;   /* EX_USAGE */
            }
        } else if (strcmp(argv[i], "-p") == 0 && i + 1 < argc) {
            opts.threads = (int32_t)parse_number(argv[++i], 1, PZ_MAX_THREADS, -1);
            if (opts.threads < 0) {
                pz_error("invalid number of threads: %s", argv[i]);
                return 64;   /* EX_USAGE */
            }
        } else if (strcmp(argv[i], "-h") == 0) {
            show_help();
            return 0;
        } else if (strcmp(argv[i], "-V") == 0) {
            printf("pingz %s\n", PINGZ_VERSION);
            return 0;
        } else {
            pz_error("unsupported argument: %s", argv[i]);
            return 64;   /* EX_USAGE */
        }
    }

    if (block_kib == 0)
        block_kib = opts.independent ? 1024 : 128;
    opts.block_size = (uint32_t)block_kib * 1024;
    if (opts.threads == 0) {
        opts.threads = pz_num_processors();
        if (opts.threads < 1 || opts.threads > PZ_MAX_THREADS)
            opts.threads = 8;
    }

    SET_BINARY_MODE(stdin);
    SET_BINARY_MODE(stdout);

    status = decompress ? pz_inflate(stdin, stdout) : pz_deflate(stdin, stdout, &opts);
    /* A full disk may only be reported when the last buffer is written */
    if (fclose(stdout) != 0 && status == 0)
        status = pz_error("write error");
    return status ? 1 : 0;
}
