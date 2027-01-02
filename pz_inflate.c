/* pz_inflate.c -- serial and parallel decompression of deflate data
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* One thread reads the file and cuts it into segments, workers decompress them, and the calling thread
 * writes them in order.
 *
 * If there are independent blocks, cuts are made after a marker between them (see pz_deflate.c), and small
 * blocks stay together. Other files are cut into chunks of equal size, and a worker searches its chunk for
 * the start of a deflate block, which can be at any bit. The worker before it continues up to that block,
 * using a copy of the start of the next chunk.
 *
 * Both markers and block starts can also occur in other data, so they are only a guess. Each segment
 * therefore gets a link from the one before it, which tells where that ended, and has the 32K of output
 * (the window) before it. Without a usable result, the calling thread decompresses the segment, and passes
 * on a good link as soon as it can.
 *
 * A worker does not wait for the link to decompress a chunk that refers to the unknown window. It does
 * so twice, with two made-up windows that differ in every byte. Where the results are the same they are
 * right, and where they differ, the two values tell which byte of the window belongs there. If the link
 * arrives in the meantime, the second time continues with the real window instead. Once the last 32K of
 * both are the same, so is the rest, and the second time can stop.
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_ring.h"

/* A segment only ends after this much input, as tiny segments would be slow. Deflate compresses by at most
 * 1032, so this much always decompresses to less than MAX_SEGMENT. */
#define MIN_SEGMENT (MAX_SEGMENT / 1032)
/* Many small segments are slow too, as threads wait for each other. So small blocks are joined, which is an idea
 * from gzip-ng, up to this much input, or about this much output. The latter assumes that blocks are as long
 * as those before. How well they compress says less, as that can change suddenly. */
#define JOINED_INPUT (64 * 1024)
#define JOINED_OUTPUT (1024 * 1024)
/* How much of a member is searched for a marker before giving up on using threads, if there are too few to
 * search for blocks */
#define MAX_SEARCH (2 * 1024 * 1024)
/* With fewer threads, decompressing twice is slower than using one thread */
#define MIN_THREADS_SEARCH 3
/* Larger chunks are slightly faster, but need more memory */
#define CHUNK_SIZE (512 * 1024)
/* How much of a chunk is searched, and how much of the next one is added to each. Deflate blocks are rarely
 * larger. At most CHUNK_SIZE. */
#define OVERLAP (256 * 1024)
/* The longest header of a deflate block in bytes: 17 bits, 19 lengths of 3 bits, and 316 lengths of up to 14 bits */
#define MAX_BLOCK_HEADER 563
/* After this many wrong guesses in a row, only guess for one in so many chunks. Data without
 * usable blocks would only get slower. */
#define MAX_MISSES 4
#define RETRY_INTERVAL 32
#define PADDING 16          /* zeros after the input, as load_bits reads ahead */
/* Limits the memory used per segment, for both its compressed and decompressed data. Larger ones are
 * decompressed by the calling thread. Output buffers always have this size: only the part that is used takes
 * memory, and making them larger step by step takes more. */
#define MAX_SEGMENT (8 * 1024 * 1024)

/* What inflate adds to the number of unused bits in data_type. If that equals BETWEEN_BLOCKS, it has used all
 * bits up to the end of a block that is not the last. */
#define LAST_BLOCK 64
#define BETWEEN_BLOCKS 128
#define AFTER_HEADER 256

/* What a segment needs to know of the one before it */
typedef struct pz_link_s {
    uint8_t table[256 + PZ_WINDOW_SIZE]; /* the numbers 0 to 255, and the window */
    uint32_t window_len;
    uint64_t start;         /* the bit of the segment's input where it continues */
    int good;
} pz_link;

typedef struct pz_segment_s {
    pz_link link;
    uint8_t *in;
    uint8_t *out;
    size_t in_size;         /* bytes allocated */
    size_t in_len;
    size_t overlap;         /* bytes after in_len that are also the start of the next segment */
    size_t out_len;
    uint64_t num_blocks;    /* the number of markers in it, if they are searched for */
    size_t guessed;         /* bytes of output that can come from the made-up windows */
    uint64_t start;         /* the bits of input between which it was decompressed */
    uint64_t end;
    uint32_t check;
    int usable;             /* the output is right if the link to this segment is good */
    int stream_end;
    int linked;             /* a link has been passed to the next segment */
} pz_segment;

typedef struct pz_worker_s {
    zng_stream strm;
    zng_stream probe;
    uint8_t *out2;          /* the same decompressed with the second window */
} pz_worker;

typedef struct pz_inflater_s {
    pz_ring ring;
    pz_segment *segments;   /* one more than the ring has, as the newest one also passes on a link */
    uint8_t window1[PZ_WINDOW_SIZE];
    uint8_t window2[PZ_WINDOW_SIZE];
    int search;             /* cut into chunks, and search them for blocks */
    uint16_t code_space[4096]; /* see make_code_space */
    pz_mutex mutex;         /* protects misses and join */
    int misses;             /* chunks in a row that the calling thread had to decompress */
    uint64_t join;          /* blocks to join in a segment */
    int no_join;            /* do not join in this many segments, or if -1, until a member ends. Not shared. */
    pz_source file;         /* only used by the thread that reads, except for the format */
    pz_thread reader;
    pz_thread *workers;
    int32_t num_workers;
    pz_segment *current;    /* the segment used by the calling thread, or NULL */
    uint64_t current_number;
    size_t skip;            /* bytes of the next segment that the calling thread has used */
    zng_stream probe;       /* for is_block_start on the calling thread */
} pz_inflater;

static pz_segment *get_segment(pz_inflater *inflater, uint64_t number) {
    return &inflater->segments[number % (inflater->ring.size + 1)];
}

static int no_memory(const pz_source *src) {
    if (src->output != NULL)
        src->output->no_memory = 1;
    return pz_error("out of memory");
}

/* Enlarge a buffer to at least need bytes, and at most max_size if that is enough. Returns 0, or -1 if out of
 * memory. */
static int grow(uint8_t **buf, size_t *size, size_t need, size_t max_size) {
    if (need <= *size)
        return 0;
    size_t new_size = *size > max_size / 2 ? max_size : 2 * *size;
    if (new_size < need)
        new_size = need;
    uint8_t *grown = realloc(*buf, new_size);
    if (grown == NULL)
        return -1;
    *buf = grown;
    *size = new_size;
    return 0;
}

/* ===========================================================================
 * Search for deflate blocks
 */

/* Return at least 57 bits, with the first one lowest. Can read 7 bytes after the one with that bit. */
static uint64_t load_bits(const uint8_t *in, uint64_t bit) {
    const uint8_t *p = in + bit / 8;
    uint64_t word = (uint64_t)p[0] | (uint64_t)p[1] << 8 | (uint64_t)p[2] << 16 | (uint64_t)p[3] << 24 |
                    (uint64_t)p[4] << 32 | (uint64_t)p[5] << 40 | (uint64_t)p[6] << 48 | (uint64_t)p[7] << 56;
    return word >> (bit % 8);
}

/* A code of n bits takes 2^-n of the space of all codes. Get what four lengths of 3 bits take, times 128. */
static void make_code_space(pz_inflater *inflater) {
    for (unsigned i = 0; i < 4096; i++)
        for (unsigned lengths = i; lengths; lengths >>= 3)
            if (lengths & 7)
                inflater->code_space[i] += (uint16_t)(128 >> (lengths & 7));
}

/* Continue at a bit of the input. The caller sets avail_in, counted from the new next_in. */
static void set_position(zng_stream *strm, const uint8_t *in, uint64_t bit) {
    strm->next_in = in + bit / 8;
    if (bit % 8) {
        zng_inflatePrime(strm, 8 - (int32_t)(bit % 8), *strm->next_in >> (bit % 8));
        strm->next_in++;
    }
}

/* Return whether a block with its own codes, which is not the last one, seems to start at a bit. The first 17
 * bits must have been checked. */
static int has_codes(const pz_inflater *inflater, zng_stream *probe, const uint8_t *in, size_t len, uint64_t bit) {
    const uint16_t *space = inflater->code_space;
    unsigned num_lengths = (load_bits(in, bit + 13) & 15) + 4;
    uint64_t lengths = load_bits(in, bit + 17) & ((1ULL << (3 * num_lengths)) - 1);
    uint8_t unused;

    if (space[lengths & 4095] + space[lengths >> 12 & 4095] + space[lengths >> 24 & 4095] +
        space[lengths >> 36 & 4095] + space[lengths >> 48] != 128)
        return 0;
    /* About one in 250 gets here, and inflate checks the rest of the header */
    zng_inflateReset(probe);
    set_position(probe, in, bit);
    size_t avail = len - (size_t)(probe->next_in - in);
    probe->avail_in = (uint32_t)(avail < MAX_BLOCK_HEADER ? avail : MAX_BLOCK_HEADER);
    probe->next_out = &unused;
    probe->avail_out = 1;
    return zng_inflate(probe, Z_TREES) == Z_OK && (probe->data_type & AFTER_HEADER);
}

/* Return which of the first bits can start such a block: it starts with 001, and the next two numbers of 5
 * bits are at most 29. That takes 13 bits, and load_bits has 57. */
#define NUM_CANDIDATES 44
static uint64_t find_candidates(uint64_t bits) {
    uint64_t pairs = bits & bits >> 1;
    uint64_t fours = pairs & pairs >> 2;
    return ~bits & ~(bits >> 1) & bits >> 2 & ~(fours >> 4) & ~(fours >> 9) & ((1ULL << NUM_CANDIDATES) - 1);
}

/* Return the first bit from start at which a block seems to start, or end */
static uint64_t find_block(const pz_inflater *inflater, zng_stream *probe, const uint8_t *in, size_t len,
                           uint64_t start, uint64_t end) {
    for (uint64_t bit = start; bit < end; bit += NUM_CANDIDATES) {
        for (uint64_t candidates = find_candidates(load_bits(in, bit)); candidates; candidates &= candidates - 1) {
            uint64_t found = bit + (uint64_t)pz_count_zeros(candidates);
            if (found >= end)
                return end;
            if (has_codes(inflater, probe, in, len, found))
                return found;
        }
    }
    return end;
}

/* Return whether the length of a stored block at a byte matches its complement, and get the length */
static int get_stored_len(const uint8_t *in, size_t pos, size_t *stored_len) {
    uint64_t header = load_bits(in, 8 * (uint64_t)pos + 8);
    *stored_len = header & 0xffff;
    return ((header ^ header >> 16) & 0xffff) == 0xffff;
}

/* Return whether a stored block that is not empty or the last one, and then another block, seem to start at a bit.
 * Its type must be followed by zeros up to the next byte. */
static int is_stored_block(const pz_inflater *inflater, zng_stream *probe, const uint8_t *in, size_t len,
                           uint64_t bit) {
    size_t pos = (size_t)(bit / 8), stored_len, unused;

    if (bit % 8 || in[pos] || !get_stored_len(in, pos, &stored_len) || stored_len == 0)
        return 0;
    pos += 5 + stored_len;
    if (pos + 5 > len)
        return 0;
    if (in[pos] <= 1 && get_stored_len(in, pos, &unused))
        return 1;
    return (find_candidates(load_bits(in, 8 * (uint64_t)pos)) & 1) &&
           has_codes(inflater, probe, in, len, 8 * (uint64_t)pos);
}

/* Return the first bit of a stored block in [0, end_byte), or end_byte * 8 */
static uint64_t find_stored_block(const pz_inflater *inflater, zng_stream *probe, const uint8_t *in, size_t len,
                                  size_t end_byte) {
    const uint8_t *p = in;
    const uint8_t *limit = in + end_byte;
    while (p < limit && (p = memchr(p, 0, (size_t)(limit - p))) != NULL) {
        uint64_t bit = (uint64_t)(p - in) * 8;
        if (is_stored_block(inflater, probe, in, len, bit))
            return bit;
        p++;
    }
    return (uint64_t)end_byte * 8;
}

/* If strm is between two blocks in the overlap of a segment, and a search could find the second, return 1
 * and set end */
static int at_next_start(const pz_inflater *inflater, zng_stream *probe, const pz_segment *segment,
                         const zng_stream *strm, uint64_t *end) {
    if ((strm->data_type & (BETWEEN_BLOCKS | LAST_BLOCK)) != BETWEEN_BLOCKS)
        return 0;
    *end = (uint64_t)(strm->next_in - segment->in) * 8 - (uint64_t)(strm->data_type & (LAST_BLOCK - 1));
    size_t len = segment->in_len + segment->overlap;
    return *end >= (uint64_t)segment->in_len * 8 &&
           (((find_candidates(load_bits(segment->in, *end)) & 1) &&
             has_codes(inflater, probe, segment->in, len, *end)) ||
            is_stored_block(inflater, probe, segment->in, len, *end));
}

/* ===========================================================================
 * Threads
 */

/* Read one or more blocks, each up to and including a marker. Returns 0, or -1 after an error. */
static int read_segment(pz_inflater *inflater, pz_segment *segment) {
    pz_source *file = &inflater->file;

    pz_mutex_lock(&inflater->mutex);
    uint64_t join = inflater->join;
    pz_mutex_unlock(&inflater->mutex);
    segment->in_len = 0;
    segment->num_blocks = 0;
    for (;;) {
        if (pz_fill(file, PZ_BUF_SIZE / 2))
            return -1;
        const uint8_t *marker_end = pz_find_marker(file->next, file->avail);
        size_t len = file->avail;
        if (marker_end != NULL)
            len = (size_t)(marker_end - file->next);
        else if (!feof(file->file))
            len -= PZ_MARKER_SIZE - 1; /* may be the start of a marker */
        if (len == 0) /* the end of the file; segment->in may be NULL */
            return 0;
        if (grow(&segment->in, &segment->in_size, segment->in_len + len, SIZE_MAX))
            return no_memory(file);
        memcpy(segment->in + segment->in_len, file->next, len);
        segment->in_len += len;
        file->next += len;
        file->avail -= len;
        segment->num_blocks += marker_end != NULL;
        int enough = segment->in_len >= JOINED_INPUT || (segment->num_blocks >= join && segment->in_len >= MIN_SEGMENT);
        if ((marker_end != NULL && enough) || segment->in_len >= MAX_SEGMENT)
            return 0;
    }
}

/* Read a chunk and its overlap. Returns 0, or -1 after an error. */
static int read_chunk(pz_inflater *inflater, uint64_t number) {
    pz_source *file = &inflater->file;
    pz_segment *segment = get_segment(inflater, number);
    /* The element before it. Only this thread changes its input, so that is still there after its release. */
    const pz_segment *last = get_segment(inflater, number + inflater->ring.size);
    size_t len = last->overlap;

    if (grow(&segment->in, &segment->in_size, CHUNK_SIZE + OVERLAP + PADDING, SIZE_MAX))
        return no_memory(file);
    if (len)
        memcpy(segment->in, last->in + last->in_len, len);
    while (len < CHUNK_SIZE + OVERLAP) {
        if (pz_fill(file, 1))
            return -1;
        if (file->avail == 0)
            break;
        size_t count = CHUNK_SIZE + OVERLAP - len < file->avail ? CHUNK_SIZE + OVERLAP - len : file->avail;
        memcpy(segment->in + len, file->next, count);
        file->next += count;
        file->avail -= count;
        len += count;
    }
    memset(segment->in + len, 0, PADDING);
    segment->in_len = len < CHUNK_SIZE ? len : CHUNK_SIZE;
    segment->overlap = len - segment->in_len;
    return 0;
}

static pz_thread_ret PZ_THREAD_CALL read_thread(void *arg) {
    pz_inflater *inflater = arg;
    pz_ring *ring = &inflater->ring;

    for (uint64_t number = 0; pz_ring_wait_free(ring, number); number++) {
        pz_segment *segment = get_segment(inflater, number);
        if (inflater->search ? read_chunk(inflater, number) : read_segment(inflater, segment))
            pz_ring_fail(ring);
        else if (segment->in_len == 0)
            break;
        else
            pz_ring_publish(ring);
    }
    pz_ring_finish(ring);
    return 0;
}

static int allocate_output(uint8_t **out) {
    if (*out == NULL)
        *out = malloc(MAX_SEGMENT);
    return *out != NULL;
}

/* Use the rest of the output buffer. Returns 0, or -1 if it is full or there is no memory. */
static int set_output(zng_stream *strm, uint8_t **out) {
    if (strm->total_out >= MAX_SEGMENT || !allocate_output(out))
        return -1;
    strm->next_out = *out + strm->total_out;
    strm->avail_out = (uint32_t)(MAX_SEGMENT - strm->total_out);
    return 0;
}

/* Decompress independent blocks. Returns 1 if that worked up to the end of a deflate block at the end of the
 * segment, or up to the end of the stream. */
static int inflate_segment(zng_stream *strm, pz_segment *segment) {
    int32_t err;

    zng_inflateReset(strm);
    strm->next_in = segment->in;
    strm->avail_in = (uint32_t)segment->in_len;
    do {
        if (set_output(strm, &segment->out))
            return 0;
        err = zng_inflate(strm, Z_NO_FLUSH);
    } while ((err == Z_OK || err == Z_BUF_ERROR) && strm->avail_out == 0 &&
             (strm->avail_in != 0 || strm->data_type != BETWEEN_BLOCKS));
    segment->stream_end = err == Z_STREAM_END;
    segment->end = (uint64_t)(segment->in_len - strm->avail_in) * 8;
    segment->out_len = strm->total_out;
    return segment->stream_end || (strm->avail_in == 0 && strm->data_type == BETWEEN_BLOCKS);
}

/* Decompress from the start of a chunk up to the first block in the overlap that a search could find, or up to
 * the end of the stream. Returns 1 if that worked. */
static int inflate_chunk(const pz_inflater *inflater, zng_stream *strm, zng_stream *probe, pz_segment *segment,
                         const uint8_t *window, uint32_t window_len) {
    int32_t flush = Z_NO_FLUSH;

    zng_inflateReset(strm);
    zng_inflateSetDictionary(strm, window, window_len);
    set_position(strm, segment->in, segment->start);
    strm->avail_in = (uint32_t)(segment->in + segment->in_len - strm->next_in);
    for (;;) {
        if (set_output(strm, &segment->out))
            return 0;
        int32_t err = zng_inflate(strm, flush);
        segment->out_len = strm->total_out;
        segment->stream_end = err == Z_STREAM_END;
        if (segment->stream_end) {
            segment->end = (uint64_t)(strm->next_in - segment->in) * 8;
            return 1;
        }
        if (err != Z_OK && err != Z_BUF_ERROR)
            return 0;
        if (at_next_start(inflater, probe, segment, strm, &segment->end))
            return 1;
        if (strm->avail_out == 0)
            continue;
        if (flush == Z_NO_FLUSH) {
            flush = Z_BLOCK; /* slower, so only used in the overlap */
            strm->avail_in += (uint32_t)segment->overlap;
        } else if (strm->avail_in == 0)
            return 0;
    }
}

/* Replace the bytes that came from the made-up windows, see make_windows. For a byte that is the same in
 * both results, the lookup returns the byte itself. */
static void resolve(uint8_t *restrict out, const uint8_t *restrict out2, size_t start, size_t end,
                    const uint8_t *restrict table) {
    size_t i = start;

    for (; end - i >= 8; i += 8) {
        uint64_t word, word2;
        memcpy(&word, out + i, 8);
        memcpy(&word2, out2 + i, 8);
        if (word != word2) {
            uint8_t *p = out + i;
            const uint8_t *q = out2 + i;
            for (int k = 0; k < 8; k++)
                p[k] = table[(size_t)(p[k] ^ q[k]) << 8 | p[k]];
        }
    }
    for (; i < end; i++)
        out[i] = table[(size_t)(out[i] ^ out2[i]) << 8 | out[i]];
}

/* Return whether a guessed chunk can use the link. With a shorter window, a reference to data before the start
 * of the member would go unnoticed. */
static int link_fits(const pz_segment *segment) {
    return segment->link.good && segment->link.start == segment->start && segment->link.window_len == PZ_WINDOW_SIZE;
}

/* Decompress a chunk again, until that makes no difference: with the second window, or with the real one as soon
 * as there is a link. Returns 1 if that worked. */
static int inflate_again(pz_inflater *inflater, pz_worker *worker, pz_segment *segment, uint64_t number) {
    zng_stream *strm = &worker->strm;
    size_t count;
    int real = 0, same = 0;

    if (!allocate_output(&worker->out2))
        return 0;
    zng_inflateReset(strm);
    zng_inflateSetDictionary(strm, inflater->window2, PZ_WINDOW_SIZE);
    set_position(strm, segment->in, segment->start);
    strm->avail_in = (uint32_t)(segment->in + segment->in_len + segment->overlap - strm->next_in);
    for (size_t len = 0; len < segment->out_len && !same; len += count) {
        if (!real && pz_ring_wait_link(&inflater->ring, number, 0)) {
            const uint8_t *window = segment->link.table + 256;
            if (!link_fits(segment))
                return 0;
            if (len) {
                segment->guessed = len - PZ_WINDOW_SIZE;
                window = segment->out + segment->guessed;
                resolve(segment->out, worker->out2, segment->guessed, len, segment->link.table);
            }
            zng_inflateSetDictionary(strm, window, PZ_WINDOW_SIZE);
            real = 1;
        }
        count = segment->out_len - len < 2 * PZ_WINDOW_SIZE ? segment->out_len - len : 2 * PZ_WINDOW_SIZE;
        /* Only the guessed bytes of out2 are still needed after the switch */
        size_t start = real ? segment->guessed : len;
        strm->next_out = worker->out2 + start;
        strm->avail_out = (uint32_t)count;
        zng_inflate(strm, Z_NO_FLUSH); /* cannot fail, as it did not with the first window */
        same = count >= PZ_WINDOW_SIZE && memcmp(segment->out + len + count - PZ_WINDOW_SIZE,
                                                 worker->out2 + start + count - PZ_WINDOW_SIZE, PZ_WINDOW_SIZE) == 0;
        if (real)
            memcpy(segment->out + len, worker->out2 + start, count);
        else
            segment->guessed = len + count;
    }
    return 1;
}

/* Adapt to the last segment: count misses in a row, and choose how many blocks to join */
static void adapt(pz_inflater *inflater, const pz_segment *segment, int usable) {
    pz_mutex_lock(&inflater->mutex);
    inflater->misses = usable ? 0 : inflater->misses + 1;
    if (!usable)
        inflater->no_join = -1; /* the calling thread decompresses such segments, so large ones cost more */
    else if (segment->stream_end)
        inflater->no_join = 16; /* more small members may follow, and a worker stops at the end of the first */
    else if (inflater->no_join > 0)
        inflater->no_join--;
    inflater->join = 1;
    if (!inflater->no_join && segment->out_len) {
        inflater->join = segment->num_blocks * JOINED_OUTPUT / segment->out_len;
        /* It ended at JOINED_INPUT. If blocks become longer, this many could exceed MAX_SEGMENT. */
        if (segment->in_len >= JOINED_INPUT && inflater->join > segment->num_blocks * (MAX_SEGMENT / JOINED_OUTPUT))
            inflater->join = segment->num_blocks;
    }
    pz_mutex_unlock(&inflater->mutex);
}

static int should_guess(pz_inflater *inflater, uint64_t number) {
    pz_mutex_lock(&inflater->mutex);
    int guess = inflater->misses < MAX_MISSES || number % RETRY_INTERVAL == 0;
    pz_mutex_unlock(&inflater->mutex);
    return guess;
}

/* Find a block and decompress from there with window1. Returns 1 if that worked. */
static int guess_chunk(const pz_inflater *inflater, pz_worker *worker, pz_segment *segment) {
    zng_stream *strm = &worker->strm;
    zng_stream *probe = &worker->probe;
    size_t len = segment->in_len + segment->overlap;
    uint64_t work = 0;
    size_t search_bytes = segment->in_len < OVERLAP ? segment->in_len : OVERLAP;
    uint64_t search_end = 8 * (uint64_t)search_bytes;

    /* Check for a stored block first, so stored data containing another gzip stream is not misparsed */
    segment->start = find_stored_block(inflater, probe, segment->in, len, search_bytes);
    if (segment->start < search_end &&
        inflate_chunk(inflater, strm, probe, segment, inflater->window1, PZ_WINDOW_SIZE))
        return 1;

    for (segment->start = 0;; segment->start++) {
        segment->start = find_block(inflater, probe, segment->in, len, segment->start, search_end);
        if (segment->start == search_end)
            return 0;
        if (inflate_chunk(inflater, strm, probe, segment, inflater->window1, PZ_WINDOW_SIZE))
            return 1;
        /* If the problem is further on, each of many small blocks would fail after the same work */
        work += strm->total_in + strm->total_out;
        if (segment->out_len >= MAX_SEGMENT || work >= 2 * MAX_SEGMENT)
            return 0;
    }
}

/* The two values of a byte are its position modulo 256, and that XOR (1 + its position / 256) */
static void make_windows(pz_inflater *inflater) {
    for (size_t i = 0; i < PZ_WINDOW_SIZE; i++) {
        inflater->window1[i] = (uint8_t)i;
        inflater->window2[i] = (uint8_t)(i ^ (1 + (i >> 8)));
    }
}

/* Get the window at the end of a segment */
static void next_window(pz_link *next, const pz_segment *segment) {
    const pz_link *link = &segment->link;
    size_t added = segment->out_len < PZ_WINDOW_SIZE ? segment->out_len : PZ_WINDOW_SIZE;
    size_t kept = link->window_len < PZ_WINDOW_SIZE - added ? link->window_len : PZ_WINDOW_SIZE - added;

    memcpy(next->table + 256, link->table + 256 + link->window_len - kept, kept);
    memcpy(next->table + 256 + kept, segment->out + segment->out_len - added, added);
    next->window_len = (uint32_t)(kept + added);
    next->start = segment->end - (uint64_t)segment->in_len * 8;
}

static void run_job(pz_inflater *inflater, pz_worker *worker, uint64_t number) {
    pz_ring *ring = &inflater->ring;
    pz_segment *segment = get_segment(inflater, number);
    const pz_link *link = &segment->link;
    int good = 1;

    segment->usable = 0;
    segment->linked = 0;
    segment->guessed = 0;
    if (!inflater->search) {
        if (!inflate_segment(&worker->strm, segment))
            return;
        /* Do not wait, as no window is needed. The calling thread checks the link. */
        good = pz_ring_wait_link(ring, number, 0) && link->good;
    } else {
        int linked = pz_ring_wait_link(ring, number, 0); /* the first chunk, or a late start: no need to guess */
        if (!linked) {
            if (!should_guess(inflater, number) || !guess_chunk(inflater, worker, segment))
                return;
            linked = pz_ring_wait_link(ring, number, 0) && !link_fits(segment); /* a wrong guess */
        }
        if (linked) {
            segment->start = link->start;
            if (!link->good || !inflate_chunk(inflater, &worker->strm, &worker->probe, segment, link->table + 256,
                                              link->window_len))
                return;
        } else if (!inflate_again(inflater, worker, segment, number) || !pz_ring_wait_link(ring, number, 1) ||
                   !link_fits(segment))
            return;
    }
    size_t tail = segment->out_len < PZ_WINDOW_SIZE ? 0 : segment->out_len - PZ_WINDOW_SIZE;
    if (tail > segment->guessed)
        tail = segment->guessed;
    resolve(segment->out, worker->out2, tail, segment->guessed, link->table);
    if (good && !segment->stream_end) {
        pz_link *next = &get_segment(inflater, number + 1)->link;
        next_window(next, segment);
        next->good = 1;
        segment->linked = 1;
        pz_ring_link(ring);
    }
    resolve(segment->out, worker->out2, 0, tail, link->table);
    segment->check = pz_checksum(inflater->file.format, segment->out, segment->out_len);
    segment->usable = 1;
}

static pz_thread_ret PZ_THREAD_CALL inflate_thread(void *arg) {
    pz_inflater *inflater = arg;
    pz_worker worker = {0};
    uint64_t number;

    zng_inflateInit2(&worker.strm, -MAX_WBITS); /* if this fails, no segment becomes usable */
    zng_inflateInit2(&worker.probe, -MAX_WBITS);
    while (pz_ring_start(&inflater->ring, &number)) {
        run_job(inflater, &worker, number);
        pz_ring_done(&inflater->ring, number);
    }
    free(worker.out2);
    zng_inflateEnd(&worker.probe);
    zng_inflateEnd(&worker.strm);
    return 0;
}

/* src is NULL if there is no reader yet */
static void stop_threads(pz_inflater *inflater, pz_source *src) {
    pz_ring_fail(&inflater->ring);
    if (src != NULL) {
        pz_thread_join(inflater->reader); /* it counts in its own copy */
        src->total = inflater->file.total;
    }
    while (inflater->num_workers > 0)
        pz_thread_join(inflater->workers[--inflater->num_workers]);
    for (uint64_t i = 0; inflater->segments != NULL && i <= inflater->ring.size; i++) {
        free(inflater->segments[i].in);
        free(inflater->segments[i].out);
    }
    pz_ring_destroy(&inflater->ring);
    pz_mutex_destroy(&inflater->mutex);
    zng_inflateEnd(&inflater->probe);
    free(inflater->file.buf);
    free(inflater->workers);
    free(inflater->segments);
    free(inflater);
}

/* ===========================================================================
 * Let threads read the rest of src. If that is not possible, src is left as it is. at_start is whether
 * this is the start of a deflate stream.
 */
static void start_threads(pz_source *src, int32_t threads, int search, int at_start) {
    uint64_t num_segments = search ? (uint64_t)threads + 2 : 2 * (uint64_t)threads; /* chunks need more memory */
    pz_inflater *inflater = calloc(1, sizeof(*inflater));

    if (inflater == NULL || pz_ring_init(&inflater->ring, num_segments) != 0) {
        free(inflater);
        return;
    }
    pz_mutex_init(&inflater->mutex);
    inflater->segments = calloc((size_t)num_segments + 1, sizeof(*inflater->segments));
    inflater->workers = malloc((size_t)threads * sizeof(*inflater->workers));
    inflater->file = *src;
    inflater->file.buf = inflater->file.next = malloc(src->size);
    if (inflater->segments == NULL || inflater->workers == NULL || inflater->file.buf == NULL ||
        zng_inflateInit2(&inflater->probe, -MAX_WBITS) != Z_OK) {
        stop_threads(inflater, NULL);
        return;
    }
    make_windows(inflater);
    make_code_space(inflater);
    for (size_t i = 0; i < (num_segments + 1) * 256; i++)
        inflater->segments[i / 256].link.table[i % 256] = (uint8_t)i;
    inflater->search = search;
    inflater->join = 1;
    inflater->segments[0].link.good = at_start;
    pz_ring_link(&inflater->ring);
    memcpy(inflater->file.buf, src->next, src->avail);
    while (inflater->num_workers < threads &&
           pz_thread_create(&inflater->workers[inflater->num_workers], inflate_thread, inflater) == 0)
        inflater->num_workers++;
    if (inflater->num_workers == 0 || pz_thread_create(&inflater->reader, read_thread, inflater) != 0) {
        stop_threads(inflater, NULL);
        return;
    }
    src->avail = 0;
    src->inflater = inflater;
}

/* ===========================================================================
 * Input for the calling thread
 */

/* Use threads if the header describes independent blocks, or if there is a marker in the available input.
 * Otherwise, search for blocks if there are enough threads and more input than that. */
static void consider_threads(pz_source *src, uint32_t block_size, int32_t threads, int at_start) {
    if (threads == 1 || src->inflater != NULL || src->no_marker)
        return;
    int search = !block_size && pz_find_marker(src->next, src->avail) == NULL;
    int little_left = feof(src->file) && src->avail <= PZ_BUF_SIZE; /* the buffer can be larger */
    if (search && (threads < MIN_THREADS_SEARCH || !at_start || little_left))
        src->no_marker = 1; /* searching again for each small member would be slow */
    else
        start_threads(src, threads, search, at_start);
}

/* If strm has used a chunk, let it continue into the overlap to find out where the next one starts. Returns 1
 * if there is a good link to it, so that strm is not needed. */
static int link_next_chunk(pz_source *src, zng_stream *strm) {
    pz_inflater *inflater = src->inflater;
    pz_segment *segment = inflater->current;
    uint64_t end;

    if (!inflater->search || segment == NULL)
        return 0;
    if (src->avail == 0 && inflater->skip == 0) {
        strm->next_in = src->next = segment->in + segment->in_len; /* it can have been in src->buf */
        src->avail = inflater->skip = segment->overlap;
    }
    if (inflater->skip == 0 || segment->linked || !at_next_start(inflater, &inflater->probe, segment, strm, &end))
        return 0;
    pz_link *next = &get_segment(inflater, inflater->current_number + 1)->link;
    zng_inflateGetDictionary(strm, next->table + 256, &next->window_len);
    next->start = end - (uint64_t)segment->in_len * 8;
    next->good = 1;
    segment->linked = 1;
    pz_ring_link(&inflater->ring);
    inflater->skip = (size_t)(next->start + 7) / 8;
    src->avail = 0;
    return 1;
}

/* Make the next segment the available input. All earlier input must have been used. strm has the state
 * after it, or is NULL if a worker decompressed that input or it was not deflate data. Returns NULL at
 * the end of the file or after an error. */
static const pz_segment *next_segment(pz_source *src, zng_stream *strm) {
    pz_inflater *inflater = src->inflater;
    pz_ring *ring = &inflater->ring;

    if (inflater->current != NULL) {
        const pz_segment *segment = inflater->current;
        if (!segment->linked) {
            pz_link *next = &get_segment(inflater, inflater->current_number + 1)->link;
            next->good = 1;
            next->start = 0;
            if (!inflater->search && strm != NULL && strm->data_type == BETWEEN_BLOCKS)
                zng_inflateGetDictionary(strm, next->table + 256, &next->window_len);
            else if (strm == NULL && segment->link.good && segment->usable && !segment->stream_end)
                next_window(next, segment);
            else
                next->good = 0;
            pz_ring_link(ring);
        }
        pz_ring_release(ring);
        inflater->current = NULL;
    }
    if (!pz_ring_wait_done(ring, &inflater->current_number))
        return NULL;
    inflater->current = get_segment(inflater, inflater->current_number);
    src->next = inflater->current->in + inflater->skip;
    src->avail = inflater->current->in_len - inflater->skip;
    inflater->skip = 0;
    return inflater->current;
}

int pz_fill(pz_source *src, size_t need) {
    if (src->avail >= need)
        return 0;
    if (src->avail)
        memmove(src->buf, src->next, src->avail);
    src->next = src->buf;
    if (src->inflater != NULL) {
        /* Rare: a trailer or header continues in the next segment, or the data is not gzip */
        while (src->avail < need) {
            size_t kept = src->avail;
            const pz_segment *segment = next_segment(src, NULL);
            if (segment == NULL)
                return pz_ring_has_failed(&src->inflater->ring) ? -1 : 0;
            uint8_t *joined = realloc(src->buf, PZ_BUF_SIZE + segment->in_len);
            if (joined == NULL)
                return no_memory(src);
            memcpy(joined + kept, src->next, src->avail);
            src->buf = src->next = joined;
            src->avail += kept;
        }
        return 0;
    }
    if (feof(src->file)) /* reading a terminal again would wait for more input */
        return 0;
    if (need > src->size / 2) {
        uint8_t *larger = realloc(src->buf, 2 * need);
        if (larger == NULL)
            return no_memory(src);
        src->buf = src->next = larger;
        src->size = 2 * need;
    }
    src->no_marker = 0;
    size_t have = fread(src->buf + src->avail, 1, src->size - src->avail, src->file);
    src->avail += have;
    src->total += have;
    return ferror(src->file) ? pz_error("read error") : 0;
}

static int copy(pz_source *src, FILE *fout) {
    while (src->avail) {
        if (fwrite(src->next, 1, src->avail, fout) != src->avail)
            return pz_error("write error");
        src->avail = 0;
        if (pz_fill(src, 1))
            return -1;
    }
    return 0;
}

/* ===========================================================================
 * Decompression
 */

int pz_write_output(const pz_source *src, pz_totals *totals, FILE *fout, const uint8_t *data, size_t len,
                    uint32_t check) {
    pz_buffer *output = src->output;

    if (output != NULL) {
        if (len > output->max_size - output->len) {
            output->too_small = 1;
            return -1;
        }
        if (grow(&output->data, &output->size, output->len + len, output->max_size))
            return no_memory(src);
        memcpy(output->data + output->len, data, len);
        output->len += len;
    }
    if (fout != NULL && fwrite(data, 1, len, fout) != len)
        return pz_error("write error");
    totals->check = pz_checksum_combine(src->format, totals->check, check, len);
    totals->out += len;
    return 0;
}

/* Decompress the deflate stream of a member. Returns 0, or -1 after an error. */
static int inflate_member(pz_source *src, FILE *fout, int32_t threads, zng_stream *strm, uint8_t *out_buf,
                          pz_totals *totals) {
    const pz_segment *segment = NULL;
    int strm_active = 0;    /* strm has the state at the current position */
    uint64_t searched = 0;
    int32_t err = Z_OK;

    while (err != Z_STREAM_END) {
        if (strm_active && src->inflater != NULL && link_next_chunk(src, strm))
            strm_active = 0;
        /* If the last call filled the output buffer inside a block, there may be more output without more
         * input. Between blocks, another call would hide that state from next_segment. After the last block,
         * which can end the file, another call returns Z_STREAM_END. */
        int ended = strm_active && (strm->data_type & BETWEEN_BLOCKS) && (strm->data_type & LAST_BLOCK);
        if (src->avail == 0 && !ended &&
            (!strm_active || strm->avail_out != 0 || strm->data_type == BETWEEN_BLOCKS)) {
            if (src->inflater != NULL) {
                segment = next_segment(src, strm_active ? strm : NULL);
                int usable = segment != NULL && segment->usable && segment->link.good;
                adapt(src->inflater, segment, usable);
                if (usable) {
                    uint32_t check = segment->check;
                    if (src->format != src->inflater->file.format) /* zip or zlib after a gzip member */
                        check = pz_checksum(src->format, segment->out, segment->out_len);
                    if (pz_write_output(src, totals, fout, segment->out, segment->out_len, check))
                        return -1;
                    /* It can end in the overlap, which is not in src->avail */
                    size_t used = (size_t)(segment->end + 7) / 8 - (size_t)(src->next - segment->in);
                    src->inflater->skip = used > src->avail ? used - src->avail : 0;
                    src->next += used;
                    src->avail -= used - src->inflater->skip;
                    totals->in += used;
                    strm_active = 0;
                    if (segment->stream_end)
                        return 0;
                    continue;
                }
                if (pz_ring_has_failed(&src->inflater->ring))
                    return -1;
            } else {
                if (pz_fill(src, 1))
                    return -1;
                searched += src->avail;
                if (searched <= MAX_SEARCH) {
                    consider_threads(src, 0, threads, 0);
                    if (src->inflater != NULL)
                        continue;
                }
            }
            if (src->avail == 0)
                return pz_error("corrupt: unexpected end of file");
        }
        if (!strm_active) {
            zng_inflateReset(strm);
            if (segment != NULL && segment->link.good) {
                zng_inflateSetDictionary(strm, segment->link.table + 256, segment->link.window_len);
                set_position(strm, segment->in, segment->link.start);
            }
            strm_active = 1;
        }
        strm->next_in = src->next;
        strm->avail_in = (uint32_t)src->avail;
        strm->next_out = out_buf;
        strm->avail_out = PZ_BUF_SIZE;
        err = zng_inflate(strm, src->inflater != NULL && src->inflater->skip ? Z_BLOCK : Z_NO_FLUSH);
        if (err != Z_OK && err != Z_STREAM_END && err != Z_BUF_ERROR)
            return pz_error("corrupt: %s", strm->msg ? strm->msg : "invalid data");
        totals->in += src->avail - strm->avail_in;
        src->next += src->avail - strm->avail_in;
        src->avail = strm->avail_in;
        size_t have = PZ_BUF_SIZE - strm->avail_out;
        if (pz_write_output(src, totals, fout, out_buf, have, pz_checksum(src->format, out_buf, have)))
            return -1;
    }
    return 0;
}

/* Get the next header. Returns 1, 0 if the rest of the input is not compressed, or -1 after an error. */
static int next_header(pz_source *src, pz_header *header) {
    if (pz_fill(src, 1))
        return -1;
    if (pz_read_header(src->next, src->avail, header) == 0)
        return 1;
    /* It may only be incomplete. This is not done first, as it could join segments. */
    if (pz_fill(src, PZ_BUF_SIZE / 2))
        return -1;
    return pz_read_header(src->next, src->avail, header) == 0;
}

/* Check and skip what follows the deflate data of a member */
static int check_trailer(pz_source *src, const pz_header *header, const pz_totals *member) {
    int zip = header->format == PZ_ZIP;
    pz_totals stored = zip ? header->stored : *member;

    if (!zip || header->has_descriptor) {
        size_t length_size = header->zip64 ? 8 : 4;
        /* gzip only has the length of the output, and zlib has no lengths */
        size_t size = 4 + (zip ? 2 * length_size : header->format == PZ_GZIP ? 4 : 0);
        if (pz_fill(src, zip ? size + 4 : size))
            return -1;
        /* A zip descriptor can start with a signature, which could also be the check value */
        if (zip && src->avail >= 8 && pz_get_le(src->next, 4) == PZ_ZIP_DESCRIPTOR &&
            (member->check != PZ_ZIP_DESCRIPTOR || pz_get_le(src->next + 4, 4) == PZ_ZIP_DESCRIPTOR)) {
            src->next += 4;
            src->avail -= 4;
        }
        if (src->avail < size)
            return pz_error("corrupt: unexpected end of file");
        stored.check = pz_get_check(header->format, src->next);
        if (zip)
            stored.in = pz_get_le(src->next + 4, 4);
        if (header->format != PZ_ZLIB)
            stored.out = pz_get_le(src->next + size - length_size, 4);
        src->next += size;
        src->avail -= size;
    }
    if (stored.check != member->check)
        return pz_error("corrupt: incorrect data check");
    if ((uint32_t)stored.in != (uint32_t)member->in || (uint32_t)stored.out != (uint32_t)member->out)
        return pz_error("corrupt: incorrect length check");
    return 0;
}

static int inflate_members(pz_source *src, FILE *fout, int32_t threads, zng_stream *strm, uint8_t *out_buf,
                           pz_totals *totals) {
    pz_header header;
    int tried_sizes = 0;
    int found;

    while ((found = next_header(src, &header)) == 1 && header.method == Z_DEFLATED) {
        src->format = header.format;
        src->sized = header.member_size != 0;
        if (src->sized && threads > 1 && src->inflater == NULL && !tried_sizes) {
            tried_sizes = 1; /* it may use no input, and starting threads for each part of a mixed file is slow */
            if (pz_inflate_sized(src, fout, threads, totals))
                return -1;
            continue;
        }
        pz_totals member = {.check = pz_checksum(header.format, NULL, 0)};
        src->next += header.size;
        src->avail -= header.size;
        consider_threads(src, header.block_size, threads, 1);
        if (inflate_member(src, fout, threads, strm, out_buf, &member) || check_trailer(src, &header, &member))
            return -1;
        totals->check =
            totals->in ? pz_checksum_combine(header.format, totals->check, member.check, member.out) : member.check;
        totals->in += member.in;
        totals->out += member.out;
        if (header.format != PZ_GZIP) {
            if (pz_fill(src, 4))
                return -1;
            int complete = src->avail == 0 || (header.format == PZ_ZIP && src->avail >= 4 &&
                                                 pz_get_le(src->next, 4) == PZ_ZIP_CENTRAL);
            src->avail = 0;
            if (complete)
                return 0;
            pz_error("warning: data after the first entry was ignored");
            return 2;
        }
    }
    return found < 0 ? -1 : 0;
}

int pz_inflate(pz_source *src, FILE *fout, int32_t threads, int pass_through, pz_totals *totals) {
    zng_stream strm = {0};
    uint8_t *out_buf = malloc(PZ_BUF_SIZE);
    int status;

    memset(totals, 0, sizeof(*totals));
    if (out_buf == NULL || zng_inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        free(out_buf);
        return no_memory(src);
    }
    status = inflate_members(src, fout, threads, &strm, out_buf, totals);
    zng_inflateEnd(&strm);
    free(out_buf);

    uint32_t magic = src->avail >= 2 ? pz_get_le(src->next, 2) : 0;
    if (status == 0 && (magic == 0x8b1f || magic == 0x9d1f || (magic == 0x1e1f && !pass_through) || /* pack */
                        (src->avail >= 4 && pz_get_le(src->next, 4) == PZ_ZIP_LOCAL)))
        /* gzip fails here too, but pigz ignores the rest and removes the file */
        status = pz_error("corrupt: damaged or unsupported header");
    else if (status == 0 && pass_through)
        status = copy(src, fout);
    size_t left = src->avail;
    /* Look past padding, which can be longer than the buffer */
    while (status == 0 && src->avail > 0 && !pz_has_data(src->next, src->avail)) {
        src->avail = 0;
        status = pz_fill(src, 1);
    }
    if (status == 0 && src->sized && pz_has_data(src->next, src->avail))
        /* These files usually have so many headers that this is more likely a damaged one. pigz ignores the rest. */
        status = pz_error("corrupt: damaged header, or other data after the last member");
    if (status < 0 && src->inflater != NULL && !pz_ring_is_finished(&src->inflater->ring))
        pz_exit_if_stdin(src->file);
    /* Before stop_threads, which can free it */
    if (pz_has_data(src->next, src->avail))
        src->trailing = left == 1 ? PZ_BYTE : PZ_JUNK;
    else
        src->trailing = left ? PZ_ZEROS : PZ_NOTHING;
    if (src->inflater != NULL)
        stop_threads(src->inflater, src);
    return status;
}
