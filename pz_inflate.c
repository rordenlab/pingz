/* pz_inflate.c -- gzip decompression
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdlib.h>

#include <zlib-ng.h>

#include "pz.h"

/* ===========================================================================
 * Decompress every gzip member of fin to fout. Empty input gives empty output.
 */
int pz_inflate(FILE *fin, FILE *fout) {
    zng_stream strm = {0};
    uint8_t *in_buf = malloc(PZ_BUF_SIZE);
    uint8_t *out_buf = malloc(PZ_BUF_SIZE);
    int member_start = 1;
    int first_member = 1;
    int status = 0;

    if (in_buf == NULL || out_buf == NULL || zng_inflateInit2(&strm, MAX_WBITS + 16) != Z_OK) {
        free(in_buf);
        free(out_buf);
        return pz_error("out of memory");
    }

    while (status == 0) {
        /* Keep two bytes available, so that a member's magic number is never split */
        if (strm.avail_in < 2 && !feof(fin)) {
            if (strm.avail_in)
                in_buf[0] = *strm.next_in;
            strm.next_in = in_buf;
            strm.avail_in += (uint32_t)fread(in_buf + strm.avail_in, 1, PZ_BUF_SIZE - strm.avail_in, fin);
            if (ferror(fin)) {
                status = pz_error("read error");
                break;
            }
        }
        if (member_start) {
            if (strm.avail_in == 0)
                break;
            if (strm.avail_in < 2 || strm.next_in[0] != 0x1f || strm.next_in[1] != 0x8b) {
                if (first_member)
                    status = pz_error("not in gzip format");
                else
                    pz_error("warning: trailing data ignored");
                break;
            }
            member_start = 0;
            first_member = 0;
        }

        strm.next_out = out_buf;
        strm.avail_out = PZ_BUF_SIZE;
        int32_t err = zng_inflate(&strm, Z_NO_FLUSH);
        size_t have = PZ_BUF_SIZE - strm.avail_out;
        if (fwrite(out_buf, 1, have, fout) != have)
            status = pz_error("write error");
        else if (err == Z_STREAM_END) {
            zng_inflateReset(&strm);
            member_start = 1;
        } else if (err == Z_BUF_ERROR && feof(fin))
            status = pz_error("unexpected end of file");
        else if (err != Z_OK && err != Z_BUF_ERROR)
            status = pz_error("corrupt data: %s", strm.msg ? strm.msg : "invalid stream");
    }

    zng_inflateEnd(&strm);
    free(in_buf);
    free(out_buf);
    return status;
}
