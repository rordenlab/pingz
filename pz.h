/* pz.h -- shared declarations for pingz
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#ifndef PZ_H_
#define PZ_H_

#include <stdint.h>
#include <stdio.h>

#define PZ_BUF_SIZE (256 * 1024)

/* Print "pingz: <message>" to stderr. Always returns -1, so callers can return it. */
int pz_error(const char *format, ...);

/* Both read fin to its end, write to fout, and return 0, or -1 after reporting an error.
 * The caller flushes and closes fout. */
int pz_deflate(FILE *fin, FILE *fout, int32_t level);
int pz_inflate(FILE *fin, FILE *fout);

#endif /* PZ_H_ */
