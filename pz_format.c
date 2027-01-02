/* pz_format.c -- headers, checksums, indexes and the layout of NIfTI images
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* A gzip extra field describes a file whose blocks can be decompressed alone:
 *
 *     'P' 'Z'  9 (uint16)  version 1 (uint8)  first block (uint32)  other blocks (uint32)
 *
 * The lengths are uncompressed bytes. The last block may be shorter.
 */

#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <zlib-ng.h>

#include "pz.h"

#if ZLIBNG_VERNUM < 0x02040000L /* a parent project can provide any version */
#  error "pingz needs zlib-ng 2.4 or later"
#endif

#define FLAG_HCRC 2
#define FLAG_EXTRA 4
#define FLAG_NAME 8
#define FLAG_COMMENT 16
#define FLAG_RESERVED 0xe0
#define BLOCKS_ID 0x5a50 /* "PZ" */
#define BGZF_ID 0x4342 /* "BC" */
#define MIGZ_ID 0x5a4d /* "MZ", also in mgzip */
#define PGZIP_ID 0x4749 /* "IG", also in old versions of mgzip */
#define TRAILER_SIZE 8

#define ZIP_LOCAL_SIZE 30       /* without the name and extra field */
#define ZIP_ENCRYPTED 1
#define ZIP_DESCRIPTOR 8
#define ZIP_UTF8 0x800
#define ZIP_UNKNOWN 0xf7f0      /* all flags except those above and the deflate level */
#define ZIP64_ID 1
#define ZIP_TIME_ID 0x5455
#define ZIP_NO_DATE (1 << 21 | 1 << 16) /* 1 January 1980, the first valid date */
#define ZIP_VERSION 45          /* 4.5, the first with 64-bit lengths */

size_t pz_read(pz_stream in, void *buf, size_t len) {
    return in.file != NULL ? fread(buf, 1, len, in.file) : in.callbacks->read(in.callbacks, buf, len);
}

int pz_at_end(pz_stream in) {
    return in.file != NULL ? feof(in.file) : in.callbacks->end;
}

int pz_has_failed(pz_stream stream) {
    return stream.file != NULL ? ferror(stream.file) : stream.callbacks->failed;
}

size_t pz_write(pz_stream out, const void *data, size_t len) {
    return out.file != NULL ? fwrite(data, 1, len, out.file) : out.callbacks->write(out.callbacks, data, len);
}

void pz_put_le(pz_stream out, uint64_t value, int bytes) {
    uint8_t buf[8];

    for (int i = 0; i < bytes; i++, value >>= 8)
        buf[i] = (uint8_t)value;
    pz_write(out, buf, (size_t)bytes);
}

uint32_t pz_get_le(const uint8_t *src, int bytes) {
    uint32_t value = 0;

    while (bytes-- > 0)
        value = value << 8 | src[bytes];
    return value;
}

/* ===========================================================================
 * Zip files with one entry, laid out as by pigz: lengths are not known in advance, so they follow the data
 * in 64 bits
 */

static uint32_t to_dos_time(uint32_t mtime) {
    time_t seconds = (time_t)mtime;
    const struct tm *local = localtime(&seconds);

    if (local == NULL || local->tm_year < 80)
        return ZIP_NO_DATE;
    return (uint32_t)(local->tm_year - 80) << 25 | (uint32_t)(local->tm_mon + 1) << 21 |
           (uint32_t)local->tm_mday << 16 | (uint32_t)local->tm_hour << 11 | (uint32_t)local->tm_min << 5 |
           (uint32_t)local->tm_sec >> 1;
}

static uint32_t from_dos_time(uint32_t dos) {
    struct tm local = {0};

    if (dos <= ZIP_NO_DATE)
        return 0;
    local.tm_year = (int)(dos >> 25) + 80;
    local.tm_mon = (int)(dos >> 21 & 15) - 1;
    local.tm_mday = (int)(dos >> 16 & 31);
    local.tm_hour = (int)(dos >> 11 & 31);
    local.tm_min = (int)(dos >> 5 & 63);
    local.tm_sec = (int)(dos & 31) * 2;
    local.tm_isdst = -1;
    int64_t seconds = (int64_t)mktime(&local);
    return seconds > 0 && seconds <= UINT32_MAX ? (uint32_t)seconds : 0;
}

static int is_utf8(const char *text) {
    const uint8_t *next = (const uint8_t *)text;

    while (*next) {
        int more = *next < 0x80 ? 0 : *next >> 5 == 6 ? 1 : *next >> 4 == 14 ? 2 : *next >> 3 == 30 ? 3 : -1;
        if (more < 0)
            return 0;
        for (next++; more > 0; more--)
            if (*next++ >> 6 != 2)
                return 0;
    }
    return 1;
}

/* Write the local header, or the one in the central directory, and return its length */
static size_t write_zip_entry(pz_stream out, const pz_header *header, const pz_totals *totals, int central) {
    size_t name_size = strlen(header->name);
    size_t comment_size = central && header->comment ? strlen(header->comment) : 0;
    /* The lengths are not known yet when the local header is written */
    int zip64 = !central || totals->in >= UINT32_MAX || totals->out >= UINT32_MAX;
    size_t extra_size = (zip64 ? 20 : 0) + (header->mtime ? 9 : 0);
    /* Some programs reject the whole file if this is wrong */
    int utf8 = is_utf8(header->name) && (header->comment == NULL || is_utf8(header->comment));

    pz_put_le(out, central ? PZ_ZIP_CENTRAL : PZ_ZIP_LOCAL, 4);
    if (central)
        pz_put_le(out, 0xff00 | ZIP_VERSION, 2); /* made by a system without file attributes */
    pz_put_le(out, ZIP_VERSION, 2);
    pz_put_le(out, ZIP_DESCRIPTOR | (utf8 ? ZIP_UTF8 : 0), 2);
    pz_put_le(out, Z_DEFLATED, 2);
    pz_put_le(out, to_dos_time(header->mtime), 4);
    pz_put_le(out, totals->check, 4);
    pz_put_le(out, zip64 ? UINT32_MAX : totals->in, 4);
    pz_put_le(out, zip64 ? UINT32_MAX : totals->out, 4);
    pz_put_le(out, name_size, 2);
    pz_put_le(out, extra_size, 2);
    if (central) {
        pz_put_le(out, comment_size, 2);
        pz_put_le(out, 0, 8); /* disk number and attributes */
        pz_put_le(out, 0, 4); /* offset of the local header */
    }
    pz_write(out, header->name, name_size);
    if (zip64) {
        pz_put_le(out, ZIP64_ID, 2);
        pz_put_le(out, 16, 2);
        pz_put_le(out, totals->out, 8);
        pz_put_le(out, totals->in, 8);
    }
    if (header->mtime) {
        pz_put_le(out, ZIP_TIME_ID, 2);
        pz_put_le(out, 5, 2);
        pz_put_le(out, 1, 1); /* only the modification time */
        pz_put_le(out, header->mtime, 4);
    }
    if (comment_size)
        pz_write(out, header->comment, comment_size);
    return (central ? 46 : ZIP_LOCAL_SIZE) + name_size + extra_size + comment_size;
}

static void write_zip_trailer(pz_stream out, const pz_header *header, size_t header_size, const pz_totals *totals) {
    uint64_t central = header_size + totals->in + 24; /* offset of the central directory */

    pz_put_le(out, PZ_ZIP_DESCRIPTOR, 4);
    pz_put_le(out, totals->check, 4);
    pz_put_le(out, totals->in, 8);
    pz_put_le(out, totals->out, 8);

    uint64_t central_size = write_zip_entry(out, header, totals, 1);
    int large = central >= UINT32_MAX;
    if (large) {
        pz_put_le(out, 0x06064b50, 4); /* 64-bit end of central directory */
        pz_put_le(out, 44, 8);
        pz_put_le(out, ZIP_VERSION, 2);
        pz_put_le(out, ZIP_VERSION, 2);
        pz_put_le(out, 0, 8); /* disk numbers */
        pz_put_le(out, 1, 8); /* entries on this disk, and in total */
        pz_put_le(out, 1, 8);
        pz_put_le(out, central_size, 8);
        pz_put_le(out, central, 8);
        pz_put_le(out, 0x07064b50, 4); /* its locator */
        pz_put_le(out, 0, 4);
        pz_put_le(out, central + central_size, 8);
        pz_put_le(out, 1, 4);
    }
    pz_put_le(out, 0x06054b50, 4); /* end of central directory */
    pz_put_le(out, 0, 4);
    pz_put_le(out, large ? UINT16_MAX : 1, 2);
    pz_put_le(out, large ? UINT16_MAX : 1, 2);
    pz_put_le(out, large ? UINT32_MAX : central_size, 4);
    pz_put_le(out, large ? UINT32_MAX : central, 4);
    pz_put_le(out, 0, 2);
}

static void read_extra(const uint8_t *next, const uint8_t *end, pz_header *header, uint32_t *data_size) {
    while (end - next >= 4) {
        uint32_t id = pz_get_le(next, 2);
        uint32_t len = pz_get_le(next + 2, 2);
        const uint8_t *data = next + 4;
        if (len > (size_t)(end - data))
            return;
        next = data + len;
        if (header->format == PZ_GZIP) {
            if (id == BLOCKS_ID && len == 9 && data[0] == 1) {
                header->first_block = pz_get_le(data + 1, 4);
                header->block_size = pz_get_le(data + 5, 4);
            } else if (id == BGZF_ID && len == 2)
                header->member_size = pz_get_le(data, 2) + 1;
            else if (id == PGZIP_ID && len == 4)
                header->member_size = pz_get_le(data, 4);
            else if (id == MIGZ_ID && len == 4) /* only has the size of the deflate data */
                *data_size = pz_get_le(data, 4);
        } else if (id == ZIP64_ID) {
            header->zip64 = 1;
            /* Only has the lengths that do not fit in the header */
            if (header->stored.out == UINT32_MAX && next - data >= 8) {
                header->stored.out = pz_get_le(data, 4);
                data += 8;
            }
            if (header->stored.in == UINT32_MAX && next - data >= 8)
                header->stored.in = pz_get_le(data, 4);
        } else if (id == ZIP_TIME_ID && len >= 5 && (data[0] & 1))
            header->mtime = pz_get_le(data + 1, 4);
    }
}

static int read_zip_header(const uint8_t *buf, size_t len, pz_header *header) {
    if (len < ZIP_LOCAL_SIZE)
        return -1;
    uint32_t flags = pz_get_le(buf + 6, 2);
    size_t extra_size = pz_get_le(buf + 28, 2);
    header->name_len = pz_get_le(buf + 26, 2);
    header->size = ZIP_LOCAL_SIZE + header->name_len + extra_size;
    if ((flags & ZIP_UNKNOWN) || header->size > len)
        return -1;
    header->format = PZ_ZIP;
    header->has_descriptor = (flags & ZIP_DESCRIPTOR) != 0;
    header->method = (flags & ZIP_ENCRYPTED) || buf[9] ? 256 : buf[8];
    header->mtime = from_dos_time(pz_get_le(buf + 10, 4));
    header->stored.check = pz_get_le(buf + 14, 4);
    header->stored.in = pz_get_le(buf + 18, 4);
    header->stored.out = pz_get_le(buf + 22, 4);
    header->name = (const char *)buf + ZIP_LOCAL_SIZE;
    read_extra(buf + ZIP_LOCAL_SIZE + header->name_len, buf + header->size, header, NULL);
    return 0;
}

/* ===========================================================================
 * Gzip and zlib
 */

uint32_t pz_checksum(pz_format format, const uint8_t *data, size_t len) {
    return format == PZ_ZLIB ? zng_adler32_z(1, data, len) : zng_crc32_z(0, data, len);
}

uint32_t pz_checksum_combine(pz_format format, uint32_t first, uint32_t second, uint64_t second_len) {
    return format == PZ_ZLIB ? zng_adler32_combine(first, second, (z_off64_t)second_len)
                             : zng_crc32_combine(first, second, (z_off64_t)second_len);
}

/* zlib stores its checksum in big-endian order */
static uint32_t swap(uint32_t value) {
    return value << 24 | (value & 0xff00) << 8 | (value >> 8 & 0xff00) | value >> 24;
}

uint32_t pz_get_check(pz_format format, const uint8_t *src) {
    uint32_t check = pz_get_le(src, 4);
    return format == PZ_ZLIB ? swap(check) : check;
}

size_t pz_write_header(pz_stream out, const pz_header *header, int32_t level) {
    if (header->format == PZ_ZIP)
        return write_zip_entry(out, header, &(pz_totals){0}, 0);
    if (header->format == PZ_ZLIB) {
        /* The second byte has the level and check bits */
        pz_put_le(out, level < 2 ? 0x0178 : level < 6 ? 0x5e78 : level == 6 ? 0x9c78 : 0xda78, 2);
        return 2;
    }
    size_t name_size = header->name ? strlen(header->name) + 1 : 0;
    size_t comment_size = header->comment ? strlen(header->comment) + 1 : 0;

    pz_put_le(out, 0x088b1f, 3); /* magic number and deflate */
    pz_put_le(out, (header->block_size ? FLAG_EXTRA : 0) | (header->name ? FLAG_NAME : 0) |
              (header->comment ? FLAG_COMMENT : 0), 1);
    pz_put_le(out, header->mtime, 4);
    pz_put_le(out, level == 9 ? 2 : level == 1 ? 4 : 0, 1);
    pz_put_le(out, 3, 1); /* Unix */
    if (header->block_size) {
        pz_put_le(out, 13, 2);
        pz_write(out, "PZ", 2);
        pz_put_le(out, 9, 2);
        pz_put_le(out, 1, 1);
        pz_put_le(out, header->first_block, 4);
        pz_put_le(out, header->block_size, 4);
    }
    if (header->name)
        pz_write(out, header->name, name_size);
    if (header->comment)
        pz_write(out, header->comment, comment_size);
    return 10 + (header->block_size ? 15 : 0) + name_size + comment_size;
}

void pz_write_trailer(pz_stream out, const pz_header *header, size_t header_size, const pz_totals *totals) {
    if (header->format == PZ_ZIP)
        write_zip_trailer(out, header, header_size, totals);
    else if (header->format == PZ_ZLIB)
        pz_put_le(out, swap(totals->check), 4);
    else {
        pz_put_le(out, totals->check, 4);
        pz_put_le(out, totals->out, 4);
    }
}

static const uint8_t marker[PZ_MARKER_SIZE] = {0, 0, 0xff, 0xff, 0, 0, 0, 0xff, 0xff};

static const uint8_t *find_marker_bytewise(const uint8_t *data, size_t len) {
    /* Look for the last byte first, as memchr is much faster than a loop */
    for (size_t i = PZ_MARKER_SIZE - 1; i < len; i++) {
        const uint8_t *last = memchr(data + i, 0xff, len - i);
        if (last == NULL)
            break;
        i = (size_t)(last - data);
        if (memcmp(last + 1 - PZ_MARKER_SIZE, marker, PZ_MARKER_SIZE) == 0)
            return last + 1;
    }
    return NULL;
}

/* Of the first four words of a marker, one is at offset 3 plus a multiple of 4 from data. So the words of a
 * group include one of each marker that starts in its MARKER_GROUP bytes. The compiler can compare several words
 * at once, which is faster than memchr, as one in 256 bytes is 0xff. Groups of 64 bytes are slower. */
#define MARKER_GROUP 128
const uint8_t *pz_find_marker(const uint8_t *data, size_t len) {
    uint32_t words[4];

    for (int k = 0; k < 4; k++)
        memcpy(&words[k], marker + k, 4);
    for (; len >= MARKER_GROUP + PZ_MARKER_SIZE - 1; data += MARKER_GROUP, len -= MARKER_GROUP) {
        uint32_t found = 0;
        for (size_t k = 3; k < 3 + MARKER_GROUP; k += 4) {
            uint32_t word;
            memcpy(&word, data + k, 4);
            found |= (word == words[0]) | (word == words[1]) | (word == words[2]) | (word == words[3]);
        }
        const uint8_t *end = found ? find_marker_bytewise(data, MARKER_GROUP + PZ_MARKER_SIZE - 1) : NULL;
        if (end != NULL)
            return end;
    }
    return find_marker_bytewise(data, len);
}

int pz_has_data(const uint8_t *data, size_t len) {
    while (len > 0 && data[len - 1] == 0)
        len--;
    return len > 0;
}

int pz_add_to_index(pz_index *index, uint64_t compressed, uint64_t original) {
    if (index->num_blocks == index->max_blocks) {
        size_t max_blocks = index->max_blocks ? 2 * index->max_blocks : 256;
        uint64_t *offsets = realloc(index->offsets, 2 * max_blocks * sizeof(*offsets));
        if (offsets == NULL)
            return -1;
        index->offsets = offsets;
        index->max_blocks = max_blocks;
    }
    index->offsets[2 * index->num_blocks] = compressed;
    index->offsets[2 * index->num_blocks + 1] = original;
    index->num_blocks++;
    return 0;
}

void pz_write_index(pz_stream out, const pz_index *index) {
    pz_write(out, "GZIDX", 5);
    pz_put_le(out, 1, 1); /* version */
    pz_put_le(out, 0, 1); /* flags */
    pz_put_le(out, index->compressed_size, 8);
    pz_put_le(out, index->original_size, 8);
    pz_put_le(out, index->block_size, 4);
    pz_put_le(out, PZ_WINDOW_SIZE, 4);
    pz_put_le(out, index->num_blocks, 4);
    for (size_t i = 0; i < index->num_blocks; i++) {
        pz_put_le(out, index->offsets[2 * i], 8);
        pz_put_le(out, index->offsets[2 * i + 1], 8);
        pz_put_le(out, 0, 2); /* starts at bit 0, and has no window as it needs no earlier data */
    }
}

void pz_write_gzi(pz_stream out, const pz_index *index) {
    pz_put_le(out, index->num_blocks ? index->num_blocks - 1 : 0, 8);
    for (size_t i = 2; i < 2 * index->num_blocks; i++) /* the first block is implied */
        pz_put_le(out, index->offsets[i], 8);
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

int pz_read_header(const uint8_t *buf, size_t len, pz_header *header) {
    const uint8_t *next = buf + 10;
    const uint8_t *end = buf + len;
    uint32_t data_size = 0;

    memset(header, 0, sizeof(*header));
    if (len >= 4 && pz_get_le(buf, 4) == PZ_ZIP_LOCAL)
        return read_zip_header(buf, len, header);
    /* zlib without a preset dictionary */
    if (len >= 2 && (buf[0] & 0x8f) == 8 && !(buf[1] & 0x20) && (buf[0] << 8 | buf[1]) % 31 == 0) {
        header->format = PZ_ZLIB;
        header->method = Z_DEFLATED;
        header->size = 2;
        return 0;
    }
    if (len >= 3 && buf[0] == 0x1f && buf[1] == 0x9d) {
        header->format = PZ_LZW;
        header->size = 3;
        return 0;
    }
    if (len < 10 || buf[0] != 0x1f || buf[1] != 0x8b || buf[2] != 8 || (buf[3] & FLAG_RESERVED))
        return -1;
    header->method = Z_DEFLATED;
    header->mtime = pz_get_le(buf + 4, 4);
    if (buf[3] & FLAG_EXTRA) {
        if (end - next < 2)
            return -1;
        uint32_t extra_len = pz_get_le(next, 2);
        next += 2;
        if (extra_len > (size_t)(end - next))
            return -1;
        read_extra(next, next + extra_len, header, &data_size);
        next += extra_len;
    }
    if (buf[3] & FLAG_NAME) {
        if ((header->name = get_string(&next, end)) == NULL)
            return -1;
        header->name_len = strlen(header->name);
    }
    if ((buf[3] & FLAG_COMMENT) && (header->comment = get_string(&next, end)) == NULL)
        return -1;
    if (buf[3] & FLAG_HCRC) {
        if (end - next < 2 || pz_get_le(next, 2) != (zng_crc32_z(0, buf, (size_t)(next - buf)) & 0xffff))
            return -1;
        next += 2;
    }
    header->size = (size_t)(next - buf);
    if (data_size) /* if this overflows, it is too small to be used */
        header->member_size = (uint32_t)header->size + data_size + TRAILER_SIZE;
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
