/* pz_inflate.c -- gzip decompression
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"

int pz_fill(pz_source *src) {
    if (src->avail >= PZ_BUF_SIZE / 2 || feof(src->file))
        return 0;
    if (src->avail)
        memmove(src->buf, src->next, src->avail);
    src->next = src->buf;
    size_t have = fread(src->buf + src->avail, 1, PZ_BUF_SIZE - src->avail, src->file);
    src->avail += have;
    src->total += have;
    return ferror(src->file) ? pz_error("read error") : 0;
}

static int copy(pz_source *src, FILE *fout) {
    while (src->avail) {
        if (fwrite(src->next, 1, src->avail, fout) != src->avail)
            return pz_error("write error");
        src->avail = 0;
        if (pz_fill(src))
            return -1;
    }
    return 0;
}

/* ===========================================================================
 * Decompress one gzip member. Its header is known to be valid.
 */
static int inflate_member(pz_source *src, FILE *fout, zng_stream *strm, uint8_t *out_buf, pz_totals *totals) {
    int32_t err = Z_OK;

    zng_inflateReset(strm);
    while (err != Z_STREAM_END) {
        if (pz_fill(src))
            return -1;
        strm->next_in = src->next;
        strm->avail_in = (uint32_t)src->avail;
        strm->next_out = out_buf;
        strm->avail_out = PZ_BUF_SIZE;
        err = zng_inflate(strm, Z_NO_FLUSH);
        src->next += src->avail - strm->avail_in;
        src->avail = strm->avail_in;

        size_t have = PZ_BUF_SIZE - strm->avail_out;
        if (fout != NULL && fwrite(out_buf, 1, have, fout) != have)
            return pz_error("write error");
        if (err == Z_BUF_ERROR && src->avail == 0 && feof(src->file))
            return pz_error("corrupt: unexpected end of file");
        if (err != Z_OK && err != Z_STREAM_END && err != Z_BUF_ERROR)
            return pz_error("corrupt: %s", strm->msg ? strm->msg : "invalid data");
    }
    totals->crc = zng_crc32_combine(totals->crc, strm->adler, (z_off64_t)strm->total_out);
    totals->out += strm->total_out;
    totals->in += strm->total_in - 8;
    return 0;
}

int pz_inflate(pz_source *src, FILE *fout, int pass_through, pz_totals *totals) {
    zng_stream strm = {0};
    uint8_t *out_buf = malloc(PZ_BUF_SIZE);
    pz_header header;
    int status;

    memset(totals, 0, sizeof(*totals));
    if (out_buf == NULL || zng_inflateInit2(&strm, MAX_WBITS + 16) != Z_OK) {
        free(out_buf);
        return pz_error("out of memory");
    }
    while ((status = pz_fill(src)) == 0 && pz_read_header(src->next, src->avail, &header) == 0) {
        status = inflate_member(src, fout, &strm, out_buf, totals);
        if (status)
            break;
        totals->in -= header.size;
    }
    zng_inflateEnd(&strm);
    free(out_buf);
    if (status)
        return status;

    if (pass_through)
        return copy(src, fout);
    /* gzip fails here too, but pigz ignores the damaged member and removes the file */
    if (src->avail >= 2 && src->next[0] == 0x1f && src->next[1] == 0x8b)
        return pz_error("corrupt: damaged header");
    if (src->avail && pz_verbosity > 1) {
        pz_error("warning: trailing junk was ignored");
        return 1;
    }
    return 0;
}
