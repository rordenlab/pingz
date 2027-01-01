/* pz_inflate.c -- serial and parallel decompression of deflate data
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* One thread reads the file and cuts it into segments, workers decompress them, and the calling thread
 * writes them in order.
 *
 * Cuts are made after markers: the bytes 00 00 FF FF of an empty stored block, which pigz writes after
 * about half of its blocks, or the longer form between independent blocks (see pz_deflate.c). These
 * bytes can also occur in other data, so a cut is only a guess. Each segment therefore gets a link from
 * the one before it, which tells whether that ended exactly between two deflate blocks at the cut, and
 * has the 32K of output (the window) before it. Without a good link, the calling thread decompresses the
 * segment, and passes on a good link as soon as it can.
 *
 * A worker does not wait for the link to decompress a segment that refers to the unknown window. It does
 * so twice, with two made-up windows that differ in every byte. Where the results are the same they are
 * right, and where they differ, the two values tell which byte of the window belongs there.
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_ring.h"

#define SHORT_MARKER_SIZE 4
/* A marker is only searched for after this much input, as tiny segments would be slow. Deflate compresses
 * by at most 1032, so this much always decompresses to less than MAX_SEGMENT. */
#define MIN_SEGMENT (MAX_SEGMENT / 1032)
/* How much of a member is searched for a marker before giving up on using threads */
#define MAX_SEARCH (2 * 1024 * 1024)
/* With fewer threads, decompressing twice is slower than using one thread */
#define MIN_THREADS_SHORT 4
/* Limits the memory used per segment, for both its compressed and decompressed data. Larger ones are
 * decompressed by the calling thread. */
#define MAX_SEGMENT (8 * 1024 * 1024)

/* Value of data_type when inflate has used all bits up to the end of a block that is not the last */
#define BETWEEN_BLOCKS 128

/* What a segment needs to know of the one before it */
typedef struct pz_link_s {
    uint8_t table[256 + PZ_WINDOW_SIZE]; /* the numbers 0 to 255, and the window */
    uint32_t window_len;
    int good;
} pz_link;

typedef struct pz_segment_s {
    pz_link link;
    uint8_t *in;
    uint8_t *out;
    uint8_t *out2;          /* the same decompressed with the second window */
    size_t in_size;         /* bytes allocated */
    size_t out_size;
    size_t out2_size;
    size_t in_len;
    size_t out_len;
    size_t unused;          /* bytes of input after the end of the deflate stream */
    uint32_t check;
    int usable;             /* the output is right if the link to this segment is good */
    int stream_end;
    int linked;             /* the worker has passed a link to the next segment */
} pz_segment;

typedef struct pz_inflater_s {
    pz_ring ring;
    pz_segment *segments;   /* one more than the ring has, as the newest one also passes on a link */
    uint8_t window1[PZ_WINDOW_SIZE];
    uint8_t window2[PZ_WINDOW_SIZE];
    size_t marker_size;
    pz_source file;         /* only used by the thread that reads, except for the format */
    uint8_t file_buf[PZ_BUF_SIZE];
    pz_thread reader;
    pz_thread *workers;
    int32_t num_workers;
    const pz_segment *current; /* the segment used by the calling thread, or NULL */
    uint64_t current_number;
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
 * Threads
 */

/* Read up to and including the next marker. Returns 0, or -1 after an error. */
static int read_segment(pz_source *file, pz_segment *segment, size_t marker_size) {
    segment->in_len = 0;
    for (;;) {
        if (pz_fill(file, PZ_BUF_SIZE / 2))
            return -1;
        size_t skip = segment->in_len < MIN_SEGMENT ? MIN_SEGMENT - segment->in_len : 0;
        const uint8_t *marker_end = NULL;
        if (skip < file->avail)
            marker_end = pz_find_marker(file->next + skip, file->avail - skip, marker_size);
        size_t len = file->avail;
        if (marker_end != NULL)
            len = (size_t)(marker_end - file->next);
        else if (!feof(file->file))
            len -= marker_size - 1; /* may be the start of a marker */
        if (len == 0) /* the end of the file; segment->in may be NULL */
            return 0;
        if (grow(&segment->in, &segment->in_size, segment->in_len + len, SIZE_MAX))
            return no_memory(file);
        memcpy(segment->in + segment->in_len, file->next, len);
        segment->in_len += len;
        file->next += len;
        file->avail -= len;
        if (marker_end != NULL || file->avail == 0 || segment->in_len >= MAX_SEGMENT)
            return 0;
    }
}

static pz_thread_ret PZ_THREAD_CALL read_thread(void *arg) {
    pz_inflater *inflater = arg;
    pz_ring *ring = &inflater->ring;

    for (uint64_t number = 0; pz_ring_wait_free(ring, number); number++) {
        pz_segment *segment = get_segment(inflater, number);
        if (read_segment(&inflater->file, segment, inflater->marker_size))
            pz_ring_fail(ring);
        else if (segment->in_len == 0)
            break;
        else
            pz_ring_publish(ring);
    }
    pz_ring_finish(ring);
    return 0;
}

/* Decompress a segment, starting with a window unless that is NULL. Returns 1 if that worked up to the
 * end of a deflate block at the end of the segment, or up to the end of the stream. */
static int inflate_segment(zng_stream *strm, pz_segment *segment, const uint8_t *window, uint8_t **out,
                           size_t *out_size) {
    int32_t err;

    zng_inflateReset(strm);
    if (window != NULL)
        zng_inflateSetDictionary(strm, window, PZ_WINDOW_SIZE);
    strm->next_in = segment->in;
    strm->avail_in = (uint32_t)segment->in_len;
    do {
        if (strm->total_out >= MAX_SEGMENT ||
            grow(out, out_size, strm->total_out ? strm->total_out + 1 : 1024 * 1024, SIZE_MAX))
            return 0;
        strm->next_out = *out + strm->total_out;
        strm->avail_out = (uint32_t)(*out_size - strm->total_out);
        err = zng_inflate(strm, Z_NO_FLUSH);
    } while ((err == Z_OK || err == Z_BUF_ERROR) && strm->avail_out == 0 &&
             (strm->avail_in != 0 || strm->data_type != BETWEEN_BLOCKS));
    segment->stream_end = err == Z_STREAM_END;
    segment->unused = strm->avail_in;
    segment->out_len = strm->total_out;
    return segment->stream_end || (strm->avail_in == 0 && strm->data_type == BETWEEN_BLOCKS);
}

/* Replace the bytes that came from the made-up windows, see make_windows. For a byte that is the same in
 * both results, the lookup returns the byte itself. */
static void resolve(pz_segment *segment, size_t start, size_t end, const pz_link *link) {
    uint8_t *out = segment->out;
    const uint8_t *out2 = segment->out2;
    size_t i = start;

    for (; end - i >= 8; i += 8) {
        uint64_t word, word2;
        memcpy(&word, out + i, 8);
        memcpy(&word2, out2 + i, 8);
        if (word != word2)
            for (int k = 0; k < 8; k++)
                out[i + k] = link->table[(size_t)(out[i + k] ^ out2[i + k]) << 8 | out[i + k]];
    }
    for (; i < end; i++)
        out[i] = link->table[(size_t)(out[i] ^ out2[i]) << 8 | out[i]];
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
}

static void run_job(pz_inflater *inflater, zng_stream *strm, uint64_t number) {
    pz_ring *ring = &inflater->ring;
    pz_segment *segment = get_segment(inflater, number);
    const pz_link *link = &segment->link;

    segment->usable = 0;
    segment->linked = 0;
    int needs_window = !inflate_segment(strm, segment, NULL, &segment->out, &segment->out_size);
    if (needs_window && (!inflate_segment(strm, segment, inflater->window1, &segment->out, &segment->out_size) ||
                         !inflate_segment(strm, segment, inflater->window2, &segment->out2, &segment->out2_size)))
        return;
    /* If a segment needs no window, do not wait. The calling thread checks the link. */
    int good = pz_ring_wait_link(ring, number, needs_window) && link->good;
    /* With a shorter window, a reference to data before the start of the member would go unnoticed */
    if (needs_window && (!good || link->window_len < PZ_WINDOW_SIZE))
        return;
    size_t tail = segment->out_len < PZ_WINDOW_SIZE ? 0 : segment->out_len - PZ_WINDOW_SIZE;
    if (needs_window)
        resolve(segment, tail, segment->out_len, link);
    if (good && !segment->stream_end) {
        pz_link *next = &get_segment(inflater, number + 1)->link;
        next_window(next, segment);
        next->good = 1;
        segment->linked = 1;
        pz_ring_link(ring);
    }
    if (needs_window)
        resolve(segment, 0, tail, link);
    segment->check = pz_checksum(inflater->file.format, segment->out, segment->out_len);
    segment->usable = 1;
}

static pz_thread_ret PZ_THREAD_CALL inflate_thread(void *arg) {
    pz_inflater *inflater = arg;
    zng_stream strm = {0};
    uint64_t number;

    zng_inflateInit2(&strm, -MAX_WBITS); /* if this fails, no segment becomes usable */
    while (pz_ring_start(&inflater->ring, &number)) {
        run_job(inflater, &strm, number);
        pz_ring_done(&inflater->ring, number);
    }
    zng_inflateEnd(&strm);
    return 0;
}

static void stop_threads(pz_inflater *inflater, int have_reader) {
    pz_ring_fail(&inflater->ring);
    if (have_reader)
        pz_thread_join(inflater->reader);
    while (inflater->num_workers > 0)
        pz_thread_join(inflater->workers[--inflater->num_workers]);
    for (uint64_t i = 0; inflater->segments != NULL && i <= inflater->ring.size; i++) {
        free(inflater->segments[i].in);
        free(inflater->segments[i].out);
        free(inflater->segments[i].out2);
    }
    pz_ring_destroy(&inflater->ring);
    free(inflater->workers);
    free(inflater->segments);
    free(inflater);
}

/* ===========================================================================
 * Let threads read the rest of src. If that is not possible, src is left as it is. at_start is whether
 * this is the start of a deflate stream.
 */
static void start_threads(pz_source *src, int32_t threads, size_t marker_size, int at_start) {
    uint64_t num_segments = 2 * (uint64_t)threads;
    pz_inflater *inflater = calloc(1, sizeof(*inflater));

    if (inflater == NULL || pz_ring_init(&inflater->ring, num_segments) != 0) {
        free(inflater);
        return;
    }
    inflater->segments = calloc((size_t)num_segments + 1, sizeof(*inflater->segments));
    inflater->workers = malloc((size_t)threads * sizeof(*inflater->workers));
    if (inflater->segments == NULL || inflater->workers == NULL) {
        stop_threads(inflater, 0);
        return;
    }
    inflater->file = *src;
    inflater->file.buf = inflater->file.next = inflater->file_buf;
    make_windows(inflater);
    for (size_t i = 0; i < (num_segments + 1) * 256; i++)
        inflater->segments[i / 256].link.table[i % 256] = (uint8_t)i;
    inflater->marker_size = marker_size;
    inflater->segments[0].link.good = at_start;
    pz_ring_link(&inflater->ring);
    memcpy(inflater->file.buf, src->next, src->avail);
    while (inflater->num_workers < threads &&
           pz_thread_create(&inflater->workers[inflater->num_workers], inflate_thread, inflater) == 0)
        inflater->num_workers++;
    if (inflater->num_workers == 0 || pz_thread_create(&inflater->reader, read_thread, inflater) != 0) {
        stop_threads(inflater, 0);
        return;
    }
    src->avail = 0;
    src->inflater = inflater;
}

/* ===========================================================================
 * Input for the calling thread
 */

/* Use threads if the header describes blocks, or if there is a marker in the available input */
static void consider_threads(pz_source *src, uint32_t block_size, int32_t threads, int at_start) {
    size_t marker_size = PZ_MARKER_SIZE;

    if (threads == 1 || src->inflater != NULL || src->no_marker)
        return;
    if (!block_size && pz_find_marker(src->next, src->avail, PZ_MARKER_SIZE) == NULL) {
        marker_size = SHORT_MARKER_SIZE;
        if (threads < MIN_THREADS_SHORT || pz_find_marker(src->next, src->avail, SHORT_MARKER_SIZE) == NULL) {
            src->no_marker = 1; /* searching again for each small member would be slow */
            return;
        }
    }
    start_threads(src, threads, marker_size, at_start);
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
            if (strm != NULL && strm->data_type == BETWEEN_BLOCKS)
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
    src->next = inflater->current->in;
    src->avail = inflater->current->in_len;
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
            memcpy(joined + kept, segment->in, segment->in_len);
            src->buf = src->next = joined;
            src->avail = kept + segment->in_len;
        }
        return 0;
    }
    if (feof(src->file)) /* reading a terminal again would wait for more input */
        return 0;
    src->no_marker = 0;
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
        /* If the last call filled the output buffer inside a block, there may be more output without more
         * input. Between blocks, another call would hide that state from next_segment. */
        if (src->avail == 0 && (!strm_active || strm->avail_out != 0 || strm->data_type == BETWEEN_BLOCKS)) {
            if (src->inflater != NULL) {
                segment = next_segment(src, strm_active ? strm : NULL);
                if (segment != NULL && segment->usable && segment->link.good) {
                    uint32_t check = segment->check;
                    if (src->format != src->inflater->file.format) /* zip or zlib after a gzip member */
                        check = pz_checksum(src->format, segment->out, segment->out_len);
                    if (pz_write_output(src, totals, fout, segment->out, segment->out_len, check))
                        return -1;
                    size_t used = segment->in_len - segment->unused;
                    src->next += used;
                    src->avail -= used;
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
            if (segment != NULL && segment->link.good)
                zng_inflateSetDictionary(strm, segment->link.table + 256, segment->link.window_len);
            strm_active = 1;
        }
        strm->next_in = src->next;
        strm->avail_in = (uint32_t)src->avail;
        strm->next_out = out_buf;
        strm->avail_out = PZ_BUF_SIZE;
        err = zng_inflate(strm, Z_NO_FLUSH);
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
    int tried_bgzf = 0;
    int found;

    while ((found = next_header(src, &header)) == 1 && header.method == Z_DEFLATED) {
        src->format = header.format;
        src->bgzf = header.member_size != 0;
        if (header.member_size && threads > 1 && src->inflater == NULL && !tried_bgzf) {
            tried_bgzf = 1; /* it may use no input, and starting threads for each part of a mixed file is slow */
            if (pz_inflate_bgzf(src, fout, threads, totals))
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
    if (status == 0 && (magic == 0x8b1f || magic == 0x9d1f ||
                        (src->avail >= 4 && pz_get_le(src->next, 4) == PZ_ZIP_LOCAL)))
        /* gzip fails here too, but pigz ignores the rest and removes the file */
        status = pz_error("corrupt: damaged or unsupported header");
    else if (status == 0 && pass_through)
        status = copy(src, fout);
    else if (status == 0 && src->bgzf && pz_has_data(src->next, src->avail))
        /* BGZF has so many headers that this is more likely a damaged one. pigz ignores the rest. */
        status = pz_error("corrupt: damaged header, or other data after a BGZF member");
    else if (status == 0 && src->avail && pz_verbosity > 1) {
        pz_error("warning: trailing junk was ignored");
        status = 1;
    }
    if (status < 0 && src->inflater != NULL && !pz_ring_is_finished(&src->inflater->ring))
        pz_exit_if_stdin(src->file);
    if (src->inflater != NULL)
        stop_threads(src->inflater, 1);
    return status;
}
