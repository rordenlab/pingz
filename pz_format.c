/* pz_format.c -- gzip headers, indexes and the layout of NIfTI images
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* A gzip extra field describes a file whose blocks can be decompressed alone:
 *
 *     'P' 'Z'  9 (uint16)  version 1 (uint8)  first block (uint32)  other blocks (uint32)
 *
 * The lengths are uncompressed bytes. The last block may be shorter.
 */

#include <string.h>

#include <zlib-ng.h>

#include "pz.h"

#define FLAG_HCRC 2
#define FLAG_EXTRA 4
#define FLAG_NAME 8
#define FLAG_COMMENT 16
#define FLAG_RESERVED 0xe0

void pz_put_le(FILE *fout, uint64_t value, int bytes) {
    for (; bytes > 0; bytes--, value >>= 8)
        fputc((int)(value & 0xff), fout);
}

uint32_t pz_get_le(const uint8_t *src, int bytes) {
    uint32_t value = 0;

    while (bytes-- > 0)
        value = value << 8 | src[bytes];
    return value;
}

size_t pz_write_header(FILE *fout, const pz_header *header, int32_t level) {
    size_t name_size = header->name ? strlen(header->name) + 1 : 0;
    size_t comment_size = header->comment ? strlen(header->comment) + 1 : 0;

    pz_put_le(fout, 0x088b1f, 3); /* magic number and deflate */
    fputc((header->block_size ? FLAG_EXTRA : 0) | (header->name ? FLAG_NAME : 0) |
          (header->comment ? FLAG_COMMENT : 0), fout);
    pz_put_le(fout, header->mtime, 4);
    fputc(level == 9 ? 2 : level == 1 ? 4 : 0, fout);
    fputc(3, fout); /* Unix */
    if (header->block_size) {
        pz_put_le(fout, 13, 2);
        fputs("PZ", fout);
        pz_put_le(fout, 9, 2);
        fputc(1, fout);
        pz_put_le(fout, header->first_block, 4);
        pz_put_le(fout, header->block_size, 4);
    }
    if (header->name)
        fwrite(header->name, 1, name_size, fout);
    if (header->comment)
        fwrite(header->comment, 1, comment_size, fout);
    return 10 + (header->block_size ? 15 : 0) + name_size + comment_size;
}

void pz_write_index(FILE *fout, const pz_index *index) {
    fputs("GZIDX", fout);
    pz_put_le(fout, 1, 1); /* version */
    pz_put_le(fout, 0, 1); /* flags */
    pz_put_le(fout, index->compressed_size, 8);
    pz_put_le(fout, index->original_size, 8);
    pz_put_le(fout, index->block_size, 4);
    pz_put_le(fout, PZ_WINDOW_SIZE, 4);
    pz_put_le(fout, index->num_blocks, 4);
    for (size_t i = 0; i < index->num_blocks; i++) {
        pz_put_le(fout, index->offsets[2 * i], 8);
        pz_put_le(fout, index->offsets[2 * i + 1], 8);
        pz_put_le(fout, 0, 2); /* starts at bit 0, and has no window as it needs no earlier data */
    }
}

/* Return the string at *next and move *next past it, or return NULL if it does not end before end */
static const char *get_string(const uint8_t **next, const uint8_t *end) {
    const uint8_t *text = *next;
    const uint8_t *zero = memchr(text, 0, (size_t)(end - text));

    if (zero == NULL)
        return NULL;
    *next = zero + 1;
    return (const char *)text;
}

static void read_extra(const uint8_t *next, const uint8_t *end, pz_header *header) {
    while (end - next >= 4) {
        uint32_t len = pz_get_le(next + 2, 2);
        const uint8_t *data = next + 4;
        if (len > (size_t)(end - data))
            return;
        if (next[0] == 'P' && next[1] == 'Z' && len == 9 && data[0] == 1) {
            header->block_size = pz_get_le(data + 5, 4);
        }
        next = data + len;
    }
}

int pz_read_header(const uint8_t *buf, size_t len, pz_header *header) {
    const uint8_t *next = buf + 10;
    const uint8_t *end = buf + len;

    memset(header, 0, sizeof(*header));
    if (len < 10 || buf[0] != 0x1f || buf[1] != 0x8b || buf[2] != 8 || (buf[3] & FLAG_RESERVED))
        return -1;
    header->mtime = pz_get_le(buf + 4, 4);
    if (buf[3] & FLAG_EXTRA) {
        if (end - next < 2)
            return -1;
        uint32_t extra_len = pz_get_le(next, 2);
        next += 2;
        if (extra_len > (size_t)(end - next))
            return -1;
        read_extra(next, next + extra_len, header);
        next += extra_len;
    }
    if ((buf[3] & FLAG_NAME) && (header->name = get_string(&next, end)) == NULL)
        return -1;
    if ((buf[3] & FLAG_COMMENT) && (header->comment = get_string(&next, end)) == NULL)
        return -1;
    if (buf[3] & FLAG_HCRC) {
        if (end - next < 2 || pz_get_le(next, 2) != (zng_crc32_z(0, buf, (size_t)(next - buf)) & 0xffff))
            return -1;
        next += 2;
    }
    header->size = (size_t)(next - buf);
    return 0;
}

/* ===========================================================================
 * NIfTI
 */

/* Read a signed number in either byte order */
static int64_t get_int(const uint8_t *src, int bytes, int big_endian) {
    uint64_t value = 0;

    for (int i = 0; i < bytes; i++)
        value = value << 8 | src[big_endian ? i : bytes - 1 - i];
    int unused = 64 - 8 * bytes;
    return (int64_t)(value << unused) >> unused;
}

/* Return size times count, or 0 if that is not positive or implausibly large */
static uint64_t multiply(uint64_t size, int64_t count) {
    return count > 0 && size <= (UINT64_MAX >> 1) / (uint64_t)count ? size * (uint64_t)count : 0;
}

void pz_fit_nifti(const uint8_t *data, size_t len, uint32_t *first_block, uint32_t *block_size) {
    int64_t dims[8];
    int64_t bits, offset;
    int big_endian = len > 0 && data[0] == 0;

    if (len >= 352 && get_int(data, 4, big_endian) == 348 && memcmp(data + 344, "n+1", 4) == 0) {
        uint32_t offset_bits = (uint32_t)get_int(data + 108, 4, big_endian);
        float float_offset;
        memcpy(&float_offset, &offset_bits, sizeof(float_offset));
        if (!(float_offset >= 0 && float_offset <= PZ_MAX_BLOCK))
            return;
        offset = (int64_t)float_offset;
        bits = get_int(data + 72, 2, big_endian);
        for (int i = 0; i < 8; i++)
            dims[i] = get_int(data + 40 + 2 * i, 2, big_endian);
    } else if (len >= 540 && get_int(data, 4, big_endian) == 540 && memcmp(data + 4, "n+2", 4) == 0) {
        offset = get_int(data + 168, 8, big_endian);
        bits = get_int(data + 14, 2, big_endian);
        for (int i = 0; i < 8; i++)
            dims[i] = get_int(data + 16 + 8 * i, 8, big_endian);
    } else
        return;
    if (offset < 352 || dims[0] < 1 || dims[0] > 7 || bits < 8 || bits % 8 != 0)
        return;

    uint64_t slice = 0;
    uint64_t volume = 0;
    uint64_t size = (uint64_t)bits / 8;
    for (int i = 1; i <= 7; i++) {
        size = multiply(size, i <= dims[0] ? dims[i] : 1);
        if (i == 2)
            slice = size;
        if (i == 3)
            volume = size;
    }
    if (size <= *block_size) /* invalid, or too small to divide */
        return;
    uint64_t unit = volume <= 2 * (uint64_t)*block_size ? volume : slice;
    if (unit > 2 * (uint64_t)*block_size)
        return;
    uint32_t fitted = (uint32_t)((*block_size + unit / 2) / unit * unit);
    if (offset > fitted)
        return;
    *first_block = (uint32_t)offset;
    *block_size = fitted;
}
