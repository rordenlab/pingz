/* pz.h -- shared declarations for pingz
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#ifndef PZ_H_
#define PZ_H_

#include <stdint.h>
#include <stdio.h>

#define PZ_BUF_SIZE (256 * 1024)
#define PZ_WINDOW_SIZE 32768
#define PZ_MIN_BLOCK PZ_WINDOW_SIZE
#define PZ_MAX_BLOCK (1024 * 1024 * 1024)
#define PZ_MAX_THREADS 1024

typedef struct pz_options_s {
    int32_t level;
    int32_t threads;
    uint32_t block_size;    /* uncompressed bytes per block */
    int independent;        /* blocks can be decompressed alone, and the header describes them */
} pz_options;

/* Print "pingz: <message>" to stderr. Always returns -1, so callers can return it. */
int pz_error(const char *format, ...);

/* Both read fin to its end, write to fout, and return 0, or -1 after reporting an error.
 * The caller flushes and closes fout. */
int pz_deflate(FILE *fin, FILE *fout, const pz_options *opts);
int pz_inflate(FILE *fin, FILE *fout);

#endif /* PZ_H_ */
