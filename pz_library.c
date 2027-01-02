/* pz_library.c -- the functions of pingz.h, except streams
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pingz.h"
#include "pz.h"
#include "pz_port.h"

#define TRAILER_SIZE 8
#define INDEX_HEADER_SIZE 35
#define INDEX_POINT_SIZE 18
#define MAX_HEADER_SIZE 512     /* of members with their size, as each is read from the file */
#define GZIP_WINDOW_BITS (MAX_WBITS + 16)
/* A file without blocks gets points to continue from after this much output. When there are too many, every
 * second one is dropped, and the distance doubles. */
#define POINT_DISTANCE (4 * 1024 * 1024)
#define MAX_POINTS 1024
#define BLOCK_END 128           /* in data_type: between two blocks, or after the last if LAST_BLOCK is set */
#define LAST_BLOCK 64

/* A part of the file that is being decompressed */
typedef struct pz_cursor_s {
    zng_stream strm;
    uint64_t next;          /* where to continue reading the file, and where to stop */
    uint64_t end;
    int stream_end;
    uint8_t buf[PZ_BUF_SIZE];
    uint8_t skipped[PZ_WINDOW_SIZE];
} pz_cursor;

/* Between two deflate blocks, with the 32K of output before it */
typedef struct pz_point_s {
    uint64_t bit;           /* in the file */
    uint64_t position;      /* in the original data */
    int sized;
    uint32_t window_len;
    uint8_t window[PZ_WINDOW_SIZE];
} pz_point;

struct pingz_file_s {
    pz_mutex file_mutex;
    FILE *file;
    char *index_path;
    uint64_t size;
    uint32_t header_size;
    uint32_t first_block;
    uint32_t block_size;    /* 0 if the header does not describe blocks */
    uint32_t gap;           /* between two blocks: a trailer and header if members have their size, otherwise 0 */
    int32_t threads;

    pz_mutex mutex;         /* protects everything below, but the index no longer changes once searched */
    pz_index index;         /* has no blocks if they could not be found */
    pz_cursor *cursor;      /* to decompress in order */
    uint64_t position;      /* in the original data. At 0, starts again. */
    int sized;              /* the header of the last member had its size, as in BGZF and MiGz */
    int raw;                /* the cursor started at a point, so zlib-ng does not read the trailer */
    pz_point *points[MAX_POINTS];
    size_t num_points;
    uint64_t point_distance; /* 0 if there is no memory for more */
    int searched;           /* whether the blocks have been looked for */
};

/* The parts of pingz.c and pz_file.c that the other files use. A library should not print or exit. */
int pz_verbosity = 0;

int pz_error(const char *format, ...) {
    (void)format;
    return -1;
}

void pz_exit_if_stdin(FILE *fin) {
    (void)fin;
}

static int32_t count_threads(int threads) {
    int32_t count = threads > 0 ? threads : pz_num_processors();
    return count < 1 ? 1 : count > PZ_MAX_THREADS ? PZ_MAX_THREADS : count;
}

/* ===========================================================================
 * Decompress from a cursor
 */

static int read_file(pingz_file *file, uint8_t *buf, size_t len, uint64_t offset) {
    pz_mutex_lock(&file->file_mutex);
    int ok = fseeko(file->file, (int64_t)offset, SEEK_SET) == 0 && fread(buf, 1, len, file->file) == len;
    pz_mutex_unlock(&file->file_mutex);
    return ok ? PINGZ_OK : PINGZ_IO_ERROR;
}

/* Add to the available input, keeping what is left of it */
static int fill(pingz_file *file, pz_cursor *cursor) {
    zng_stream *strm = &cursor->strm;
    uint64_t left = cursor->end - cursor->next;
    size_t len = sizeof(cursor->buf) - strm->avail_in;

    if (len > left)
        len = (size_t)left;
    if (strm->avail_in)
        memmove(cursor->buf, strm->next_in, strm->avail_in);
    strm->next_in = cursor->buf;
    int err = len ? read_file(file, cursor->buf + strm->avail_in, len, cursor->next) : PINGZ_OK;
    if (err)
        return err;
    strm->avail_in += (uint32_t)len;
    cursor->next += len;
    return PINGZ_OK;
}

static pz_cursor *new_cursor(int window_bits) {
    pz_cursor *cursor = malloc(sizeof(*cursor));

    if (cursor == NULL)
        return NULL;
    memset(&cursor->strm, 0, sizeof(cursor->strm));
    if (zng_inflateInit2(&cursor->strm, window_bits) == Z_OK)
        return cursor;
    free(cursor);
    return NULL;
}

/* Start a new stream at this part of the file */
static void set_cursor(pz_cursor *cursor, uint64_t start, uint64_t end) {
    zng_inflateReset(&cursor->strm);
    cursor->strm.avail_in = 0;
    cursor->stream_end = 0;
    cursor->next = start;
    cursor->end = end;
}

static void free_cursor(pz_cursor *cursor) {
    if (cursor != NULL)
        zng_inflateEnd(&cursor->strm);
    free(cursor);
}

/* Returns the number of bytes decompressed, which is only less than len at the end of the input or of the
 * deflate stream, or with flush Z_BLOCK at the end of a block, or an error */
static int64_t inflate_some(pingz_file *file, pz_cursor *cursor, uint8_t *out, size_t len, int32_t flush) {
    zng_stream *strm = &cursor->strm;
    size_t done = 0;

    while (done < len && !cursor->stream_end) {
        if (strm->avail_in == 0) {
            int err = fill(file, cursor);
            if (err)
                return err;
        }
        uint32_t size = len - done < 1u << 30 ? (uint32_t)(len - done) : 1u << 30;
        strm->next_out = out + done;
        strm->avail_out = size;
        int32_t err = zng_inflate(strm, flush);
        if (err != Z_OK && err != Z_STREAM_END && err != Z_BUF_ERROR)
            return err == Z_MEM_ERROR ? PINGZ_MEMORY_ERROR : PINGZ_DATA_ERROR;
        cursor->stream_end = err == Z_STREAM_END;
        done += size - strm->avail_out;
        if (strm->avail_out == size && strm->avail_in == 0 && cursor->next == cursor->end)
            break;
        if (flush == Z_BLOCK && (strm->data_type & BLOCK_END))
            break;
    }
    return (int64_t)done;
}

/* ===========================================================================
 * Find the blocks
 */

static uint64_t get_le64(const uint8_t *src) {
    return pz_get_le(src, 4) | (uint64_t)pz_get_le(src + 4, 4) << 32;
}

/* Use the index written by pingz --index. Any other is ignored, as is one that does not fit the file. */
static int load_index(pingz_file *file, uint32_t stored_len) {
    pz_index *index = &file->index;
    uint8_t buf[INDEX_HEADER_SIZE + 1];
    FILE *in = fopen(file->index_path, "rb");

    if (in == NULL)
        return 0;
    int ok = fread(buf, 1, INDEX_HEADER_SIZE, in) == INDEX_HEADER_SIZE && memcmp(buf, "GZIDX\1\0", 7) == 0 &&
             get_le64(buf + 7) == file->size && (uint32_t)get_le64(buf + 15) == stored_len;
    index->original_size = ok ? get_le64(buf + 15) : 0;
    uint32_t num_blocks = ok ? pz_get_le(buf + 31, 4) : 0;
    uint64_t compressed = 0;
    uint64_t original = 0;
    for (uint32_t i = 0; ok && i < num_blocks; i++) {
        ok = fread(buf, 1, INDEX_POINT_SIZE, in) == INDEX_POINT_SIZE && buf[16] == 0 && buf[17] == 0 &&
             (i == 0 ? get_le64(buf) == file->header_size && get_le64(buf + 8) == 0
                     : get_le64(buf) > compressed && get_le64(buf + 8) > original);
        compressed = get_le64(buf);
        original = get_le64(buf + 8);
        ok = ok && compressed < file->size - TRAILER_SIZE && original < index->original_size &&
             pz_add_to_index(index, compressed, original) == 0;
    }
    fclose(in);
    return ok && num_blocks > 0;
}

/* Return whether a member may end in this part of a block, and another start. The length that is stored
 * before the next header must fit the block. */
static int has_next_member(const uint8_t *data, size_t len, uint32_t block_start, uint32_t block_size) {
    const uint8_t *end = data + len;
    const uint8_t *next = data + 4;

    while (end - next >= 3 && (next = memchr(next, 0x1f, (size_t)(end - next) - 2)) != NULL) {
        if (next[1] == 0x8b && next[2] == 8 && pz_get_le(next - 4, 4) - block_start - 1 < block_size)
            return 1;
        next++;
    }
    return 0;
}

/* Data can contain markers too. The length stored at the end of the file shows whether there are more
 * markers than blocks, unless the difference is a multiple of 4 GiB. Finds no blocks if there are several
 * members. */
static int scan_markers(pingz_file *file, uint32_t stored_len) {
    pz_index *index = &file->index;
    pz_cursor *cursor = file->cursor;
    zng_stream *strm = &cursor->strm;
    uint64_t original = file->first_block;

    file->position = 0;
    set_cursor(cursor, file->header_size, file->size - TRAILER_SIZE);
    if (pz_add_to_index(index, file->header_size, 0))
        return PINGZ_MEMORY_ERROR;
    while (cursor->next < cursor->end) {
        int err = fill(file, cursor);
        if (err)
            return err;
        const uint8_t *end = strm->next_in + strm->avail_in;
        for (;;) {
            const uint8_t *next = pz_find_marker(strm->next_in, (size_t)(end - strm->next_in));
            size_t len = (size_t)((next != NULL ? next : end) - strm->next_in);
            uint64_t start = index->offsets[2 * index->num_blocks - 1];
            if (has_next_member(strm->next_in, len, (uint32_t)start, file->block_size)) {
                index->num_blocks = 0;
                return PINGZ_OK;
            }
            if (next == NULL)
                break;
            strm->next_in = next;
            if (pz_add_to_index(index, cursor->next - (uint64_t)(end - next), original))
                return PINGZ_MEMORY_ERROR;
            original += file->block_size;
        }
        if (end - strm->next_in >= PZ_MARKER_SIZE) /* keep what may be the start of a marker */
            strm->next_in = end - (PZ_MARKER_SIZE - 1);
        strm->avail_in = (uint32_t)(end - strm->next_in);
    }
    original -= file->block_size; /* the start of the last block */
    uint32_t last_len = stored_len - (uint32_t)original;
    if (index->num_blocks < 2 || last_len == 0 || last_len > file->block_size)
        index->num_blocks = 0;
    index->original_size = original + last_len;
    return PINGZ_OK;
}

/* Find the members from their sizes. Fails if anything else is in the file, or if one is too large, as those
 * are better read from points. */
static int scan_members(pingz_file *file) {
    pz_index *index = &file->index;
    uint8_t buf[MAX_HEADER_SIZE];
    uint32_t header_size = file->header_size;
    uint64_t next = 0;
    pz_header header;

    index->original_size = 0;
    while (next < file->size) {
        if (header_size > sizeof(buf) || file->size - next < file->gap)
            return PINGZ_DATA_ERROR;
        if (read_file(file, buf, header_size, next))
            return PINGZ_IO_ERROR;
        if (pz_read_header(buf, header_size, &header) != 0 || header.size != header_size ||
            header.member_size < file->gap || header.member_size > file->size - next)
            return PINGZ_DATA_ERROR;
        if (pz_add_to_index(index, next + header_size, index->original_size))
            return PINGZ_MEMORY_ERROR;
        next += header.member_size;
        if (read_file(file, buf, 4, next - 4))
            return PINGZ_IO_ERROR;
        uint32_t len = pz_get_le(buf, 4);
        if (len > POINT_DISTANCE || len / 1032 > header.member_size)
            return PINGZ_DATA_ERROR;
        index->original_size += len;
    }
    return PINGZ_OK;
}

/* ===========================================================================
 * Read from independent blocks
 */

typedef struct pz_request_s {
    pingz_file *file;
    uint8_t *out;
    uint64_t start;         /* in the original data */
    uint64_t end;
    pz_mutex mutex;         /* protects everything below */
    size_t next_block;
    int err;
} pz_request;

/* Decompress the part of a block that was requested */
static int read_block(const pz_request *request, pz_cursor *cursor, size_t number) {
    pingz_file *file = request->file;
    const pz_index *index = &file->index;
    const uint64_t *offsets = &index->offsets[2 * number];
    int last = number + 1 == index->num_blocks;
    int stream_end = last || file->gap;
    uint64_t block_end = last ? index->original_size : offsets[3];
    uint64_t start = request->start > offsets[1] ? request->start : offsets[1];
    uint64_t end = request->end < block_end ? request->end : block_end;
    uint64_t skip = start - offsets[1];
    int64_t got;

    set_cursor(cursor, offsets[0], last ? file->size - TRAILER_SIZE : offsets[2] - file->gap);
    for (; skip > 0; skip -= (uint64_t)got) {
        got = inflate_some(file, cursor, cursor->skipped,
                           skip < PZ_WINDOW_SIZE ? (size_t)skip : PZ_WINDOW_SIZE, Z_NO_FLUSH);
        if (got <= 0)
            return got ? (int)got : PINGZ_DATA_ERROR;
    }
    got = inflate_some(file, cursor, request->out + (start - request->start), (size_t)(end - start), Z_NO_FLUSH);
    if (got >= 0 && (uint64_t)got != end - start)
        return PINGZ_DATA_ERROR;
    if (got >= 0 && end == block_end) { /* if the block does not end here, the index is wrong */
        got = inflate_some(file, cursor, cursor->skipped, 1, Z_NO_FLUSH);
        if (got > 0 || (got == 0 && (cursor->stream_end != stream_end || cursor->strm.avail_in ||
                                     cursor->next != cursor->end)))
            return PINGZ_DATA_ERROR;
    }
    return got < 0 ? (int)got : PINGZ_OK;
}

/* Check that the last block ends where the file does, and has the expected length. If not, there are several
 * members or other data after the first, or the index belongs to an older file. */
static int check_last_block(pingz_file *file) {
    uint8_t byte;
    pz_request request = {.file = file, .out = &byte};
    pz_cursor *cursor = new_cursor(-MAX_WBITS);

    if (cursor == NULL)
        return PINGZ_MEMORY_ERROR;
    request.start = file->index.original_size - 1;
    request.end = file->index.original_size;
    int err = read_block(&request, cursor, file->index.num_blocks - 1);
    free_cursor(cursor);
    return err;
}

static int find_blocks(pingz_file *file) {
    uint8_t trailer[TRAILER_SIZE];
    int err = read_file(file, trailer, TRAILER_SIZE, file->size - TRAILER_SIZE);

    if (err)
        return err;
    uint32_t stored_len = pz_get_le(trailer + 4, 4);
    if (file->gap)
        err = scan_members(file);
    else if (!load_index(file, stored_len) || check_last_block(file) != PINGZ_OK) {
        file->index.num_blocks = 0;
        if (file->block_size)
            err = scan_markers(file, stored_len);
        if (!err && file->index.num_blocks)
            err = check_last_block(file);
    }
    if (err)
        file->index.num_blocks = 0;
    if (err == PINGZ_DATA_ERROR) /* decompress in order */
        err = PINGZ_OK;
    file->searched = !err;
    return err;
}

static pz_thread_ret PZ_THREAD_CALL read_thread(void *arg) {
    pz_request *request = arg;
    const pz_index *index = &request->file->index;
    pz_cursor *cursor = new_cursor(-MAX_WBITS);
    int err = cursor == NULL ? PINGZ_MEMORY_ERROR : PINGZ_OK;

    for (;;) {
        pz_mutex_lock(&request->mutex);
        if (err)
            request->err = err;
        size_t number = request->next_block++;
        int done = request->err || number >= index->num_blocks || index->offsets[2 * number + 1] >= request->end;
        pz_mutex_unlock(&request->mutex);
        if (done)
            break;
        err = read_block(request, cursor, number);
    }
    free_cursor(cursor);
    return 0;
}

static int64_t read_blocks(pingz_file *file, uint8_t *out, size_t len, uint64_t offset) {
    const pz_index *index = &file->index;
    pz_request request = {0};
    size_t low = 0;
    size_t high = index->num_blocks;

    if (offset >= index->original_size)
        return 0;
    if (len > index->original_size - offset)
        len = (size_t)(index->original_size - offset);
    while (high - low > 1) { /* find the last block that starts at or before offset */
        size_t middle = low + (high - low) / 2;
        if (index->offsets[2 * middle + 1] <= offset)
            low = middle;
        else
            high = middle;
    }
    request.file = file;
    request.out = out;
    request.start = offset;
    request.end = offset + len;
    request.next_block = low;
    pz_mutex_init(&request.mutex);

    pz_thread *threads = malloc((size_t)file->threads * sizeof(*threads));
    int32_t num_threads = 0;
    /* The calling thread does the same work, so that failing to create others is not an error */
    while (threads != NULL && num_threads + 1 < file->threads && low + (size_t)num_threads + 1 < index->num_blocks &&
           index->offsets[2 * (low + (size_t)num_threads + 1) + 1] < request.end &&
           pz_thread_create(&threads[num_threads], read_thread, &request) == 0)
        num_threads++;
    read_thread(&request);
    while (num_threads > 0)
        pz_thread_join(threads[--num_threads]);
    free(threads);
    pz_mutex_destroy(&request.mutex);
    return request.err ? request.err : (int64_t)len;
}

/* ===========================================================================
 * Read any gzip file in order, or from a point
 */

static void free_points(pingz_file *file) {
    while (file->num_points > 0)
        free(file->points[--file->num_points]);
}

/* The cursor is between two blocks. Without memory, there are just no more points. */
static void add_point(pingz_file *file) {
    zng_stream *strm = &file->cursor->strm;
    pz_point *point = malloc(sizeof(*point));

    if (point == NULL || zng_inflateGetDictionary(strm, point->window, &point->window_len) != Z_OK) {
        free(point);
        file->point_distance = 0;
        return;
    }
    point->bit = (file->cursor->next - strm->avail_in) * 8 - (uint64_t)(strm->data_type & (LAST_BLOCK - 1));
    point->position = file->position;
    point->sized = file->sized;
    if (file->num_points == MAX_POINTS) {
        for (size_t i = 0; i < MAX_POINTS / 2; i++) {
            free(file->points[2 * i]);
            file->points[i] = file->points[2 * i + 1];
        }
        file->num_points = MAX_POINTS / 2;
        file->point_distance *= 2;
    }
    file->points[file->num_points++] = point;
}

/* Move the cursor to the last point before offset, or to the start of the file, unless it already is between
 * that and offset */
static int find_start(pingz_file *file, uint64_t offset) {
    pz_cursor *cursor = file->cursor;
    zng_stream *strm = &cursor->strm;
    size_t low = 0;
    size_t high = file->num_points;

    while (low < high) { /* count the points up to offset */
        size_t middle = low + (high - low) / 2;
        if (file->points[middle]->position <= offset)
            low = middle + 1;
        else
            high = middle;
    }
    const pz_point *point = low ? file->points[low - 1] : NULL;
    if (file->position && file->position <= offset && (point == NULL || file->position >= point->position))
        return PINGZ_OK;
    file->raw = point != NULL;
    file->position = 0;
    set_cursor(cursor, point ? point->bit / 8 : 0, file->size);
    if (zng_inflateReset2(strm, point ? -MAX_WBITS : GZIP_WINDOW_BITS) != Z_OK)
        return PINGZ_MEMORY_ERROR;
    if (point == NULL)
        return PINGZ_OK;
    int err = fill(file, cursor);
    if (err)
        return err;
    zng_inflateSetDictionary(strm, point->window, point->window_len);
    int32_t used = (int32_t)(point->bit % 8);
    if (used) {
        zng_inflatePrime(strm, 8 - used, *strm->next_in >> used);
        strm->next_in++;
        strm->avail_in--;
    }
    file->sized = point->sized;
    file->position = point->position;
    return PINGZ_OK;
}

/* After a member, start the next. Anything else that follows is ignored, as gzip does, but not if the member has
 * its size, as in pz_inflate. */
static int next_member(pingz_file *file) {
    pz_cursor *cursor = file->cursor;
    zng_stream *strm = &cursor->strm;
    pz_header header;
    int err = strm->avail_in < 1024 ? fill(file, cursor) : PINGZ_OK; /* most headers fit */

    if (!err && file->raw) {
        if (strm->avail_in < TRAILER_SIZE)
            return PINGZ_DATA_ERROR;
        strm->next_in += TRAILER_SIZE;
        strm->avail_in -= TRAILER_SIZE;
    }
    if (!err && strm->avail_in >= 2 && pz_get_le(strm->next_in, 2) == 0x8b1f) {
        file->sized = pz_read_header(strm->next_in, strm->avail_in, &header) == 0 && header.member_size;
        file->raw = 0;
        cursor->stream_end = 0;
        return zng_inflateReset2(strm, GZIP_WINDOW_BITS) == Z_OK ? PINGZ_OK : PINGZ_MEMORY_ERROR;
    }
    while (!err && file->sized && strm->avail_in) { /* padding can be longer than the buffer */
        if (pz_has_data(strm->next_in, strm->avail_in))
            return PINGZ_DATA_ERROR;
        strm->avail_in = 0;
        err = fill(file, cursor);
    }
    return err;
}

static int64_t read_in_order(pingz_file *file, uint8_t *out, size_t len, uint64_t offset) {
    pz_cursor *cursor = file->cursor;
    size_t done = 0;
    int err = find_start(file, offset);

    while (!err && done < len && !cursor->stream_end) {
        uint64_t skip = offset > file->position ? offset - file->position : 0;
        uint8_t *dest = skip ? cursor->skipped : out + done;
        size_t size = !skip ? len - done : skip < PZ_WINDOW_SIZE ? (size_t)skip : PZ_WINDOW_SIZE;
        /* Stop where the next point should be, and then at the next block */
        uint64_t next_point = file->point_distance;
        if (file->num_points)
            next_point += file->points[file->num_points - 1]->position;
        int want_point = file->point_distance && file->position >= next_point;
        if (file->position < next_point && size > next_point - file->position)
            size = (size_t)(next_point - file->position);
        int64_t got = inflate_some(file, cursor, dest, size, want_point ? Z_BLOCK : Z_NO_FLUSH);
        if (got < 0) {
            err = (int)got;
            break;
        }
        file->position += (uint64_t)got;
        if (!skip)
            done += (size_t)got;
        if (cursor->stream_end)
            err = next_member(file);
        else if (want_point && (cursor->strm.data_type & (BLOCK_END | LAST_BLOCK)) == BLOCK_END)
            add_point(file);
        else if ((size_t)got < size && !(want_point && (cursor->strm.data_type & BLOCK_END)))
            err = PINGZ_DATA_ERROR; /* unexpected end of file */
    }
    if (err)
        file->position = 0;
    if (err == PINGZ_DATA_ERROR) { /* only reading from the start verifies checksums, so it fails again */
        free_points(file);
        file->point_distance = 0;
    }
    return err ? err : (int64_t)done;
}

/* ===========================================================================
 * The functions of pingz.h
 */

/* Output in memory, enlarged as needed */
typedef struct pz_buffer_s {
    uint8_t *data;
    size_t len;
    size_t size;            /* bytes allocated */
    size_t max_size;
} pz_buffer;

/* Allocate the length stored at the end, if that is possible. It is wrong for several members, and above
 * 4 GiB; the buffer then grows. */
static void allocate_output(FILE *file, pz_buffer *output) {
    uint8_t stored_len[4];
    int64_t size = fseeko(file, -4, SEEK_END) == 0 ? (int64_t)ftello(file) : 0;

    if (size > 0 && fread(stored_len, 1, 4, file) == 4) {
        output->size = pz_get_le(stored_len, 4);
        if (output->size / 1032 > (uint64_t)size) /* more than deflate can compress */
            output->size = 0;
        if (output->size > output->max_size)
            output->size = output->max_size;
    }
    if (output->size == 0) /* an empty file also needs a pointer */
        output->size = 1;
    output->data = malloc(output->size);
    if (output->data == NULL)
        output->size = 0;
}

static size_t write_to_buffer(pz_callbacks *callbacks, const void *data, size_t len) {
    pz_buffer *output = callbacks->context;

    if (len > output->max_size - output->len) {
        callbacks->failed = 1;
        return 0;
    }
    if (pz_grow(&output->data, &output->size, output->len + len, output->max_size)) {
        callbacks->no_memory = 1;
        return 0;
    }
    memcpy(output->data + output->len, data, len);
    output->len += len;
    return len;
}

int pz_decompress_all(pz_stream in, pz_callbacks *output, int threads) {
    pz_source src = {.in = in, .output = output, .size = PZ_BUF_SIZE};
    pz_header header;
    pz_totals totals;
    int err = PINGZ_DATA_ERROR;

    src.buf = src.next = malloc(src.size);
    if (src.buf == NULL)
        return PINGZ_MEMORY_ERROR;
    if (pz_fill(&src, PZ_BUF_SIZE / 2) == 0 && pz_read_header(src.next, src.avail, &header) == 0 &&
        header.format == PZ_GZIP && pz_inflate(&src, NULL, count_threads(threads), 0, &totals) == 0)
        err = PINGZ_OK;
    else if (output->no_memory)
        err = PINGZ_MEMORY_ERROR;
    else if (pz_has_failed(in))
        err = PINGZ_IO_ERROR;
    free(src.buf);
    return err;
}

int pingz_read_file(const char *path, void **data, size_t *len, size_t max_len, int threads) {
    pz_buffer output = {.max_size = max_len ? max_len : SIZE_MAX};
    pz_callbacks callbacks = {.write = write_to_buffer, .context = &output};
    FILE *in = fopen(path, "rb");

    *data = NULL;
    *len = 0;
    if (in == NULL)
        return PINGZ_IO_ERROR;
    allocate_output(in, &output);
    rewind(in);
    int err = output.data == NULL ? PINGZ_MEMORY_ERROR
                                  : pz_decompress_all((pz_stream){.file = in}, &callbacks, threads);
    if (err && callbacks.failed)
        err = PINGZ_SIZE_ERROR;
    fclose(in);
    if (err) {
        free(output.data);
        return err;
    }
    *data = output.data;
    *len = output.len;
    return PINGZ_OK;
}

void pingz_free(void *data) {
    free(data);
}

int pingz_open(pingz_file **result, const char *path, int threads) {
    pingz_file *file = calloc(1, sizeof(*file));
    size_t path_len = strlen(path);
    pz_header header;
    int err;

    *result = NULL;
    if (file == NULL)
        return PINGZ_MEMORY_ERROR;
    pz_mutex_init(&file->file_mutex);
    pz_mutex_init(&file->mutex);
    file->cursor = new_cursor(GZIP_WINDOW_BITS); /* gzip, with its checksum */
    file->index_path = malloc(path_len + 4);
    if (file->cursor == NULL || file->index_path == NULL)
        err = PINGZ_MEMORY_ERROR;
    else if ((file->file = fopen(path, "rb")) == NULL || fseeko(file->file, 0, SEEK_END) != 0)
        err = PINGZ_IO_ERROR;
    else {
        zng_stream *strm = &file->cursor->strm;
        file->size = (uint64_t)ftello(file->file);
        set_cursor(file->cursor, 0, file->size);
        err = fill(file, file->cursor);
        if (!err && (pz_read_header(strm->next_in, strm->avail_in, &header) != 0 || header.format != PZ_GZIP ||
                     file->size < header.size + TRAILER_SIZE))
            err = PINGZ_DATA_ERROR;
    }
    if (err) {
        pingz_close(file);
        return err;
    }
    memcpy(file->index_path, path, path_len);
    memcpy(file->index_path + path_len, "idx", 4);
    file->threads = count_threads(threads);
    file->header_size = (uint32_t)header.size;
    file->first_block = header.first_block;
    file->block_size = header.first_block ? header.block_size : 0;
    file->sized = header.member_size != 0;
    file->point_distance = POINT_DISTANCE;
    if (header.member_size) {
        const pz_cursor *cursor = file->cursor;
        file->gap = TRAILER_SIZE + file->header_size;
        /* So that reading a header is fast */
        if (header.member_size > file->gap && header.member_size <= cursor->strm.avail_in)
            file->first_block = pz_get_le(cursor->strm.next_in + header.member_size - 4, 4);
    }
    *result = file;
    return PINGZ_OK;
}

int64_t pingz_read_at(pingz_file *file, void *buf, size_t len, uint64_t offset) {
    int64_t got = PINGZ_OK;

    pz_mutex_lock(&file->mutex);
    /* Reading only a header should not read the whole file */
    int in_first_block = offset < file->first_block && len <= file->first_block - offset;
    if (!file->searched && !in_first_block)
        got = find_blocks(file);
    int has_blocks = file->index.num_blocks > 0;
    if (got == PINGZ_OK && !has_blocks)
        got = read_in_order(file, buf, len, offset);
    pz_mutex_unlock(&file->mutex);
    return got == PINGZ_OK && has_blocks ? read_blocks(file, buf, len, offset) : got;
}

void pingz_close(pingz_file *file) {
    if (file == NULL)
        return;
    if (file->file != NULL)
        fclose(file->file);
    free_cursor(file->cursor);
    free_points(file);
    pz_mutex_destroy(&file->file_mutex);
    pz_mutex_destroy(&file->mutex);
    free(file->index.offsets);
    free(file->index_path);
    free(file);
}

typedef struct pz_memory_s {
    const uint8_t *data;
    size_t len;
} pz_memory;

static size_t read_memory(pz_callbacks *callbacks, void *buf, size_t len) {
    pz_memory *parts = callbacks->context;
    size_t done = 0;

    for (int i = 0; i < 2; i++) {
        size_t count = parts[i].len < len - done ? parts[i].len : len - done;
        if (count == 0) /* data may be NULL */
            continue;
        memcpy((uint8_t *)buf + done, parts[i].data, count);
        parts[i].data += count;
        parts[i].len -= count;
        done += count;
    }
    return done;
}

int pz_compress_all(pz_stream in, pz_stream out, int level, int threads) {
    pz_options opts = {0};

    opts.level = level;
    opts.threads = count_threads(threads);
    opts.block_size = 1024 * 1024;
    opts.independent = 1;
    opts.fit_images = 1;
    return pz_deflate(in, out, &opts) == 0 ? PINGZ_OK : pz_has_failed(out) ? PINGZ_IO_ERROR : PINGZ_MEMORY_ERROR;
}

int pingz_write_file(const char *path, const void *header, size_t header_len, const void *data, size_t len,
                     int level, int threads) {
    pz_memory memory[2] = {{header, header_len}, {data, len}};
    pz_callbacks callbacks = {.read = read_memory, .context = memory};
    FILE *out = fopen(path, "wb");

    if (out == NULL)
        return PINGZ_IO_ERROR;
    int err = pz_compress_all((pz_stream){.callbacks = &callbacks}, (pz_stream){.file = out}, level, threads);
    if (fclose(out) != 0 && !err)
        err = PINGZ_IO_ERROR;
    struct stat info;
    if (err && lstat(path, &info) == 0 && S_ISREG(info.st_mode)) /* not a link or device */
        remove(path);
    return err;
}
