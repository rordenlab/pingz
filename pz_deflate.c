/* pz_deflate.c -- gzip compression
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdlib.h>

#include <zlib-ng.h>

#include "pz.h"

/* ===========================================================================
 * Compress fin to fout as a single gzip member
 */
int pz_deflate(FILE *fin, FILE *fout, int32_t level) {
    zng_stream strm = {0};
    uint8_t *in_buf = malloc(PZ_BUF_SIZE);
    uint8_t *out_buf = malloc(PZ_BUF_SIZE);
    int32_t flush = Z_NO_FLUSH;
    int status = 0;

    if (in_buf == NULL || out_buf == NULL ||
        zng_deflateInit2(&strm, level, Z_DEFLATED, MAX_WBITS + 16, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
        free(in_buf);
        free(out_buf);
        return pz_error("out of memory");
    }

    while (status == 0 && flush != Z_FINISH) {
        strm.next_in = in_buf;
        strm.avail_in = (uint32_t)fread(in_buf, 1, PZ_BUF_SIZE, fin);
        if (ferror(fin)) {
            status = pz_error("read error");
            break;
        }
        if (feof(fin))
            flush = Z_FINISH;
        do {
            strm.next_out = out_buf;
            strm.avail_out = PZ_BUF_SIZE;
            zng_deflate(&strm, flush);
            size_t have = PZ_BUF_SIZE - strm.avail_out;
            if (fwrite(out_buf, 1, have, fout) != have)
                status = pz_error("write error");
        } while (status == 0 && strm.avail_out == 0);
    }

    zng_deflateEnd(&strm);
    free(in_buf);
    free(out_buf);
    return status;
}
