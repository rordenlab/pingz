/* library.c -- check the library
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

/* Passes on data in parts of changing length */
typedef struct {
    FILE *file;
    size_t left;            /* bytes until it fails */
    int calls;
    int failed;
} stream;

static int64_t read_stream(void *context, void *buf, size_t len) {
    stream *in = context;
    size_t part = (size_t)(++in->calls % 7) * 9973 + 1;
    if (in->left == 0) {
        in->failed = 1;
        return -1;
    }
    part = part < len ? part : len;
    part = part < in->left ? part : in->left;
    in->left -= part;
    return (int64_t)fread(buf, 1, part, in->file);
}

static int64_t write_stream(void *context, const void *buf, size_t len) {
    stream *out = context;
    if (out->left == 0) {
        out->failed = 1;
        return -1;
    }
    size_t part = (size_t)(++out->calls % 7) * 9973 + 1;
    len = part < len ? part : len;
    len = len < out->left ? len : out->left;
    out->left -= len;
    return (int64_t)fwrite(buf, 1, len, out->file);
}

/* Read a stream that fails after some bytes, with reads of len */
static void check_reader(const char *name, const char *path, const uint8_t *data, size_t size, size_t limit, size_t len,
                         int threads, int64_t result) {
    stream in = {fopen(path, "rb"), limit, 0, 0};
    uint8_t *buf = malloc(len);
    pingz_reader *reader;
    size_t done = 0;
    int64_t got;

    expect(name, pingz_reader_open(&reader, read_stream, &in, threads), PINGZ_OK);
    while ((got = pingz_reader_read(reader, buf, len)) > 0) {
        expect(name, in.failed, 0);
        if ((size_t)got > size - done || memcmp(buf, data + done, (size_t)got) != 0) {
            fprintf(stderr, "%s: wrong data at %zu\n", name, done);
            failures++;
            break;
        }
        done += (size_t)got;
    }
    expect(name, got, result);
    expect(name, pingz_reader_read(reader, buf, len), result);
    if (result == PINGZ_OK)
        expect(name, (int64_t)done, (int64_t)size);
    pingz_reader_close(reader);
    fclose(in.file);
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
    check_reader(name, path, data, size, SIZE_MAX, 1000003, 4, PINGZ_OK);
    check_reader(name, path, data, size, SIZE_MAX, 4099, 1, PINGZ_OK);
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

/* Write data in parts, and compare the output with a file from pingz_write_file */
static void check_writer(const char *path, const uint8_t *data, size_t size, size_t part, int threads) {
    uint8_t *expected = malloc(2 * SIZE);
    uint8_t *got = malloc(2 * SIZE);
    size_t len = load(path, expected, 2 * SIZE);
    for (size_t limit = SIZE_MAX; limit; limit = limit == SIZE_MAX ? len / 2 : 0) {
        stream out = {fopen("stream.gz", "wb"), limit, 0, 0};
        pingz_writer *writer;
        int err = pingz_writer_open(&writer, write_stream, &out, 6, threads);
        for (size_t done = 0; !err && done < size; done += part)
            err = pingz_writer_write(writer, data + done, part < size - done ? part : size - done);
        if (!err)
            err = pingz_writer_finish(writer);
        expect("writer", err, limit == SIZE_MAX ? PINGZ_OK : PINGZ_IO_ERROR);
        pingz_writer_close(writer);
        fclose(out.file);
        if (limit == SIZE_MAX && (load("stream.gz", got, 2 * SIZE) != len || memcmp(got, expected, len) != 0)) {
            fprintf(stderr, "writer: differs from pingz_write_file\n");
            failures++;
        }
    }
    remove("stream.gz");
    free(expected);
    free(got);
}

/* A write must not succeed after the callback has failed */
static void check_failed_writes(const uint8_t *data) {
    for (int i = 0; i < 20; i++) {
        stream out = {0};
        pingz_writer *writer;
        int err = pingz_writer_open(&writer, write_stream, &out, 0, 4);
        while (!err && !out.failed)
            err = pingz_writer_write(writer, data, 4096);
        expect("failed write", err, PINGZ_IO_ERROR);
        pingz_writer_close(writer);
    }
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
        /* Stored blocks, and then others, which can end at any bit */
        data[i] = (uint8_t)(noise >> (i < SIZE / 2 ? 24 : 26));
    }
    expect("write", pingz_write_file(path, data, HEADER_SIZE, data + HEADER_SIZE, SIZE - HEADER_SIZE, 6, 4), PINGZ_OK);
    check("blocks", path, data, SIZE);
    check_writer(path, data, SIZE, 100003, 4);
    check_writer(path, data, SIZE, SIZE, 1);
    check_failed_writes(data);
    check_reader("failed input", path, data, SIZE, SIZE / 4, 1000, 4, PINGZ_IO_ERROR);
    check_reader("failed input", path, data, SIZE, SIZE / 2, 100000, 1, PINGZ_IO_ERROR);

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
    expect("write first", pingz_write_file(path, joined, size, NULL, 0, 6, 4), PINGZ_OK);
    size_t first_len = load(path, first, 2 * size);
    expect("write second", pingz_write_file(path, joined + size, 1000, NULL, 0, 6, 4), PINGZ_OK);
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
    check_reader("damaged stream", path, data, SIZE, SIZE_MAX, 2 * SIZE, 4, PINGZ_DATA_ERROR);
    expect("open damaged", pingz_open(&file, path, 1), PINGZ_OK);
    expect("before damage", pingz_read_at(file, &byte, 1, HEADER_SIZE + VOLUME_SIZE), 1);
    expect("after damage", pingz_read_at(file, &byte, 1, SIZE), PINGZ_DATA_ERROR);
    expect("after damage, again", pingz_read_at(file, &byte, 1, SIZE), PINGZ_DATA_ERROR);
    pingz_close(file);

    /* Noise is stored as it is, so these look like the ends of blocks */
    for (size_t i = HEADER_SIZE + 1000; i < SIZE; i += 1000000)
        memcpy(data + i, marker, sizeof(marker));
    expect("write markers", pingz_write_file(path, data, HEADER_SIZE, data + HEADER_SIZE, SIZE - HEADER_SIZE, 6, 1),
           PINGZ_OK);
    check("false markers", path, data, SIZE);

    remove(path);
    expect("missing file", pingz_open(&file, path, 1), PINGZ_IO_ERROR);
    free(data);
    free(packed);
    return failures != 0;
}
