/* library.c -- check reading parts of a file with the library
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pingz.h"

#define HEADER_SIZE 352
#define VOLUME_SIZE (64 * 64 * 36 * 2)
#define VOLUMES 40
#define SIZE (HEADER_SIZE + (size_t)VOLUMES * VOLUME_SIZE)

static int failures;

#ifdef TEST_OWN_ZLIBNG
/* A program can have another version of zlib-ng, which a shared library must not use */
int32_t zng_inflate(void *strm, int32_t flush);
int32_t zng_inflate(void *strm, int32_t flush) {
    (void)strm;
    (void)flush;
    fprintf(stderr, "the library used the zlib-ng of the program\n");
    exit(1);
}
#endif

static void expect(const char *name, int64_t got, int64_t expected) {
    if (got == expected)
        return;
    fprintf(stderr, "%s: %lld instead of %lld\n", name, (long long)got, (long long)expected);
    failures++;
}

static void read_part(pingz_file *file, const char *name, const uint8_t *data, size_t size, size_t offset, size_t len) {
    uint8_t *buf = malloc(len);
    size_t expected = offset >= size ? 0 : len < size - offset ? len : size - offset;

    expect(name, pingz_read_at(file, buf, len, offset), (int64_t)expected);
    if (expected && memcmp(buf, data + offset, expected) != 0) {
        fprintf(stderr, "%s: wrong data at %zu\n", name, offset);
        failures++;
    }
    free(buf);
}

/* Read everything; then parts forwards, backwards, and past the end */
static void check(const char *name, const char *path, const uint8_t *data, size_t size) {
    pingz_file *file;
    void *all;
    size_t len;

    expect(name, pingz_read_file(path, &all, &len, size - 1, 4), PINGZ_SIZE_ERROR);
    expect(name, pingz_read_file(path, &all, &len, size, 4), PINGZ_OK);
    expect(name, (int64_t)len, (int64_t)size);
    expect(name, len != size || memcmp(all, data, size) != 0, 0);
    pingz_free(all);
    expect(name, pingz_open(&file, path, 4), PINGZ_OK);
    if (file == NULL)
        return;
    read_part(file, name, data, size, 0, HEADER_SIZE);
    read_part(file, name, data, size, HEADER_SIZE + 30 * VOLUME_SIZE, 5 * VOLUME_SIZE);
    read_part(file, name, data, size, HEADER_SIZE + 7 * VOLUME_SIZE + 5, 100);
    read_part(file, name, data, size, size - 10, 20);
    read_part(file, name, data, size, size, 1);
    read_part(file, name, data, size, 0, size);
    pingz_close(file);
}

static size_t load(const char *path, uint8_t *buf, size_t size) {
    FILE *in = fopen(path, "rb");
    size_t len = in == NULL ? 0 : fread(buf, 1, size, in);
    if (in != NULL)
        fclose(in);
    return len;
}

static void save(const char *path, const uint8_t *buf, size_t len, int copies) {
    FILE *out = fopen(path, "wb");
    if (out == NULL)
        return;
    while (copies-- > 0)
        fwrite(buf, 1, len, out);
    fclose(out);
}

static void put_le(FILE *out, uint32_t value, int bytes) {
    for (; bytes > 0; bytes--, value >>= 8)
        fputc((int)(value & 0xff), out);
}

/* Fields with the size: of the member - 1, of the deflate data, or of the member */
typedef enum { BGZF, MIGZ, PGZIP } size_field;

/* Write a gzip member that is not compressed, with its size. error is added to that. */
static void write_member(FILE *out, const uint8_t *data, size_t len, size_field field, uint32_t error) {
    uint32_t size = (uint32_t)(len + 5 * (len / 65535 + 1)) + error;
    uint32_t crc = 0xffffffff;

    fwrite("\x1f\x8b\10\4\0\0\0\0\0\xff", 1, 10, out);
    fwrite(field == BGZF ? "\6\0BC\2" : field == MIGZ ? "\10\0MZ\4" : "\10\0IG\4", 1, 6, out);
    put_le(out, field == BGZF ? size + 25 : field == MIGZ ? size : size + 28, field == BGZF ? 2 : 4);
    for (size_t i = 0; i < len; i++) {
        crc ^= data[i];
        for (int bit = 0; bit < 8; bit++)
            crc = crc >> 1 ^ (0xedb88320 & (0 - (crc & 1)));
    }
    for (size_t done = 0; done <= len; done += 65535) {
        uint32_t part = len - done < 65535 ? (uint32_t)(len - done) : 65535;
        put_le(out, part < 65535, 1);
        put_le(out, part, 2);
        put_le(out, ~part, 2);
        fwrite(data + done, 1, part, out);
    }
    put_le(out, ~crc, 4);
    put_le(out, (uint32_t)len, 4);
}

/* Write BGZF members, and the empty one that ends a file */
static void write_bgzf(FILE *out, const uint8_t *data, size_t size) {
    for (; size > 65280; data += 65280, size -= 65280)
        write_member(out, data, 65280, BGZF, 0);
    write_member(out, data, size, BGZF, 0);
    write_member(out, data, 0, BGZF, 0);
}

int main(void) {
    static const int16_t dims[8] = {4, 64, 64, 36, VOLUMES, 1, 1, 1};
    static const uint8_t marker[9] = {0, 0, 0xff, 0xff, 0, 0, 0, 0xff, 0xff};
    const char *path = "library.gz";
    const int32_t header_size = 348;
    const int16_t bits = 16;
    const float offset = HEADER_SIZE;
    uint8_t *data = calloc(2, SIZE);
    uint8_t *packed = malloc(2 * SIZE);
    uint32_t noise = 1;

    memcpy(data, &header_size, 4);
    memcpy(data + 40, dims, 16);
    memcpy(data + 72, &bits, 2);
    memcpy(data + 108, &offset, 4);
    memcpy(data + 344, "n+1", 4);
    for (size_t i = HEADER_SIZE; i < SIZE; i++) {
        noise = noise * 1664525 + 1013904223;
        data[i] = (uint8_t)(noise >> 24);
    }
    expect("write", pingz_write(path, data, HEADER_SIZE, data + HEADER_SIZE, SIZE - HEADER_SIZE, 6, 4), PINGZ_OK);
    check("blocks", path, data, SIZE);

    /* Two members have no common index */
    size_t len = load(path, packed, 2 * SIZE);
    save(path, packed, len, 2);
    memcpy(data + SIZE, data, SIZE);
    check("two members", path, data, 2 * SIZE);

    /* The second length is also possible for the last block of the first member */
    static const int16_t one_volume[8] = {3, 128, 128, 48, 1, 1, 1, 1};
    const size_t size = HEADER_SIZE + 128 * 128 * 48 * 2;
    uint8_t *joined = malloc(size + 1000);
    memcpy(joined, data, size);
    memcpy(joined + 40, one_volume, 16);
    memcpy(joined + size, data + 5000, 1000);
    uint8_t *first = malloc(2 * size);
    expect("write first", pingz_write(path, joined, size, NULL, 0, 6, 4), PINGZ_OK);
    size_t first_len = load(path, first, 2 * size);
    expect("write second", pingz_write(path, joined + size, 1000, NULL, 0, 6, 4), PINGZ_OK);
    first_len += load(path, first + first_len, 2 * size - first_len);
    save(path, first, first_len, 1);
    check("short second member", path, joined, size + 1000);
    free(first);
    free(joined);

    /* Joined BGZF files have empty members in the middle. With any other member, there are no blocks. */
    FILE *out = fopen(path, "wb");
    write_bgzf(out, data, SIZE);
    write_bgzf(out, data, SIZE);
    fclose(out);
    check("BGZF", path, data, 2 * SIZE);
    out = fopen(path, "wb");
    write_bgzf(out, data, SIZE);
    fwrite(packed, 1, len, out);
    fclose(out);
    check("BGZF and another", path, data, 2 * SIZE);

    /* Other members can be larger than the buffers. After a wrong size, other threads get what was read. */
    pingz_file *file;
    void *all;
    size_t all_len;
    uint8_t byte;
    for (size_field field = MIGZ; field <= PGZIP; field++) {
        const char *name = field == MIGZ ? "MiGz" : "pgzip";
        out = fopen(path, "wb");
        write_member(out, data, 3000000, field, 0);
        write_member(out, data + 3000000, 1000, field, 0);
        write_member(out, data + 3001000, 3000000, field, 1);
        write_member(out, data + 6001000, SIZE - 6001000, field, 0);
        fclose(out);
        check(name, path, data, SIZE);
        /* Other data after a member with a size is an error, also after padding longer than the buffer */
        out = fopen(path, "ab");
        for (int i = 0; i < 300000; i++)
            fputc(0, out);
        fputc(1, out);
        fclose(out);
        expect(name, pingz_read_file(path, &all, &all_len, 0, 4), PINGZ_DATA_ERROR);
        expect(name, pingz_open(&file, path, 4), PINGZ_OK);
        expect(name, pingz_read_at(file, &byte, 1, SIZE), PINGZ_DATA_ERROR);
        pingz_close(file);
    }

    /* Damage in a volume that is not read does not matter */
    packed[len / 2] ^= 1;
    packed[len - 1] ^= 1; /* makes the markers useless, so that the checksum is verified */
    save(path, packed, len, 1);
    expect("read damaged", pingz_read_file(path, &all, &len, 0, 4), PINGZ_DATA_ERROR);
    expect("open damaged", pingz_open(&file, path, 1), PINGZ_OK);
    expect("before damage", pingz_read_at(file, &byte, 1, HEADER_SIZE + VOLUME_SIZE), 1);
    expect("after damage", pingz_read_at(file, &byte, 1, SIZE), PINGZ_DATA_ERROR);
    pingz_close(file);

    /* Noise is stored as it is, so these look like the ends of blocks */
    for (size_t i = HEADER_SIZE + 1000; i < SIZE; i += 1000000)
        memcpy(data + i, marker, sizeof(marker));
    expect("write markers", pingz_write(path, data, HEADER_SIZE, data + HEADER_SIZE, SIZE - HEADER_SIZE, 6, 1), PINGZ_OK);
    check("false markers", path, data, SIZE);

    remove(path);
    expect("missing file", pingz_open(&file, path, 1), PINGZ_IO_ERROR);
    free(data);
    free(packed);
    return failures != 0;
}
