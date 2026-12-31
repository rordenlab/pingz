/* pz_inflate.c -- serial and parallel gzip decompression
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

#define MARKER_SIZE 9
#define SHORT_MARKER_SIZE 4
/* Segments that end with a short marker have at least this size, which is small enough that they always
 * decompress to less than MAX_SEGMENT before that marker is searched */
#define MIN_SEGMENT (8 * 1024)
/* How much of a member is searched for a marker before giving up on using threads */
#define MAX_SEARCH (2 * 1024 * 1024)
/* With fewer threads, decompressing twice is slower than using one thread */
#define MIN_THREADS_SHORT 4
/* Limits the memory used per segment, for both its compressed and decompressed data. Larger ones are
 * decompressed by the calling thread. */
#define MAX_SEGMENT (16 * 1024 * 1024)

/* Value of data_type when inflate has used all bits up to the end of a block that is not the last */
#define BETWEEN_BLOCKS 128

typedef struct pz_segment_s {
    uint8_t *in;
    uint8_t *out;
    uint8_t *out2;          /* the same decompressed with the second window */
    size_t in_size;         /* bytes allocated */
    size_t out_size;
    size_t out2_size;
    size_t in_len;
    size_t out_len;
    size_t unused;          /* bytes of input after the end of the deflate stream */
    uint32_t crc;
    int usable;             /* the output is right if the link to this segment is good */
    int stream_end;
    int linked;             /* the worker has passed a link to the next segment */
} pz_segment;

typedef struct pz_link_s {
    uint8_t table[256 + PZ_WINDOW_SIZE]; /* the numbers 0 to 255, and the window */
    size_t window_len;
    int good;
} pz_link;

typedef struct pz_inflater_s {
    pz_ring ring;
    pz_segment *segments;
    pz_link *links;         /* one more than segments, as the oldest and the next one can both be in use */
    uint8_t window1[PZ_WINDOW_SIZE];
    uint8_t window2[PZ_WINDOW_SIZE];
    size_t marker_size;
    pz_source file;         /* only used by the thread that reads */
    pz_thread reader;
    pz_thread *workers;
    int32_t num_workers;
    const pz_segment *current; /* the segment used by the calling thread, or NULL */
    uint64_t current_number;
} pz_inflater;

/* A member of which the calling thread writes the output */
typedef struct pz_member_s {
    zng_stream *strm;
    int strm_active;        /* strm has the state at the current position */
    uint32_t crc;
    uint64_t total;
} pz_member;

/* Return the end of the first marker, or NULL. Compares the last byte first, so that most steps skip
 * the length of the marker. */
static const uint8_t *find_marker(const uint8_t *data, size_t len, size_t marker_size) {
    static const uint8_t marker[MARKER_SIZE] = {0, 0, 0xff, 0xff, 0, 0, 0, 0xff, 0xff};

    for (size_t i = marker_size - 1; i < len;) {
        if (data[i] == 0xff) {
            if (memcmp(data + i + 1 - marker_size, marker + MARKER_SIZE - marker_size, marker_size) == 0)
                return data + i + 1;
            i++;
        } else
            i += data[i] == 0 ? 2 : marker_size;
    }
    return NULL;
}

/* Enlarge a buffer to at least need bytes. Returns 0, or -1 if out of memory. */
static int grow(uint8_t **buf, size_t *size, size_t need) {
    if (need <= *size)
        return 0;
    size_t new_size = need > 2 * *size ? need : 2 * *size;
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
    size_t min_size = marker_size == SHORT_MARKER_SIZE ? MIN_SEGMENT : 0;

    segment->in_len = 0;
    for (;;) {
        if (pz_fill(file, PZ_BUF_SIZE / 2))
            return -1;
        size_t skip = segment->in_len < min_size ? min_size - segment->in_len : 0;
        const uint8_t *marker_end = NULL;
        if (skip < file->avail)
            marker_end = find_marker(file->next + skip, file->avail - skip, marker_size);
        size_t len = file->avail;
        if (marker_end != NULL)
            len = (size_t)(marker_end - file->next);
        else if (!feof(file->file))
            len -= marker_size - 1; /* may be the start of a marker */
        if (grow(&segment->in, &segment->in_size, segment->in_len + len))
            return pz_error("out of memory");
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
        pz_segment *segment = &inflater->segments[number % ring->size];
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
        if (strm->total_out >= MAX_SEGMENT || grow(out, out_size, strm->total_out ? strm->total_out + 1 : 1024 * 1024))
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

/* Get what a segment needs to know of the one before it */
static pz_link *get_link(pz_inflater *inflater, uint64_t number) {
    return &inflater->links[number % (inflater->ring.size + 1)];
}

/* Get the window at the end of a segment */
static void next_window(pz_link *next, const pz_link *link, const pz_segment *segment) {
    size_t added = segment->out_len < PZ_WINDOW_SIZE ? segment->out_len : PZ_WINDOW_SIZE;
    size_t kept = link->window_len < PZ_WINDOW_SIZE - added ? link->window_len : PZ_WINDOW_SIZE - added;

    memcpy(next->table + 256, link->table + 256 + link->window_len - kept, kept);
    memcpy(next->table + 256 + kept, segment->out + segment->out_len - added, added);
    next->window_len = kept + added;
}

static void run_job(pz_inflater *inflater, zng_stream *strm, uint64_t number) {
    pz_ring *ring = &inflater->ring;
    pz_segment *segment = &inflater->segments[number % ring->size];
    const pz_link *link = get_link(inflater, number);
    pz_link *next = get_link(inflater, number + 1);

    segment->usable = 0;
    segment->linked = 0;
    int complete = inflate_segment(strm, segment, NULL, &segment->out, &segment->out_size);
    int needs_window = !complete;
    if (needs_window)
        complete = inflate_segment(strm, segment, inflater->window1, &segment->out, &segment->out_size) &&
                   inflate_segment(strm, segment, inflater->window2, &segment->out2, &segment->out2_size);
    /* If a segment needs no window, do not wait. The calling thread then checks the link. */
    if (complete && !needs_window && !pz_ring_wait_link(ring, number, 0)) {
        segment->crc = zng_crc32_z(0, segment->out, segment->out_len);
        segment->usable = 1;
        return;
    }
    /* With a shorter window, a reference to data before the start of the member would go unnoticed */
    if (!complete || !pz_ring_wait_link(ring, number, 1) || !link->good ||
        (needs_window && link->window_len < PZ_WINDOW_SIZE))
        return;
    size_t tail = segment->out_len < PZ_WINDOW_SIZE ? 0 : segment->out_len - PZ_WINDOW_SIZE;
    if (needs_window)
        resolve(segment, tail, segment->out_len, link);
    if (!segment->stream_end) {
        next_window(next, link, segment);
        next->good = 1;
        segment->linked = 1;
        pz_ring_link(ring);
    }
    if (needs_window)
        resolve(segment, 0, tail, link);
    segment->crc = zng_crc32_z(0, segment->out, segment->out_len);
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
    for (uint64_t i = 0; i < inflater->ring.size; i++) {
        free(inflater->segments[i].in);
        free(inflater->segments[i].out);
        free(inflater->segments[i].out2);
    }
    pz_ring_destroy(&inflater->ring);
    free(inflater->file.buf);
    free(inflater->workers);
    free(inflater->segments);
    free(inflater->links);
    free(inflater);
}

/* ===========================================================================
 * Let threads read the rest of src. If that is not possible, src is left as it is. at_start is whether
 * this is the start of a deflate stream.
 */
static void start_threads(pz_source *src, int32_t threads, size_t marker_size, int at_start) {
    uint64_t num_segments = 2 * (uint64_t)threads;
    pz_inflater *inflater = calloc(1, sizeof(*inflater));

    if (inflater == NULL)
        return;
    inflater->segments = calloc((size_t)num_segments, sizeof(*inflater->segments));
    inflater->links = calloc((size_t)num_segments + 1, sizeof(*inflater->links));
    inflater->workers = malloc((size_t)threads * sizeof(*inflater->workers));
    inflater->file = *src;
    inflater->file.buf = inflater->file.next = malloc(PZ_BUF_SIZE);
    if (inflater->segments == NULL || inflater->links == NULL || inflater->workers == NULL || inflater->file.buf == NULL ||
        pz_ring_init(&inflater->ring, num_segments) != 0) {
        free(inflater->file.buf);
        free(inflater->workers);
        free(inflater->segments);
        free(inflater->links);
        free(inflater);
        return;
    }
    make_windows(inflater);
    for (size_t i = 0; i < (num_segments + 1) * 256; i++)
        inflater->links[i / 256].table[i % 256] = (uint8_t)i;
    inflater->marker_size = marker_size;
    inflater->links[0].good = at_start;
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
    size_t marker_size = MARKER_SIZE;

    if (threads == 1 || src->inflater != NULL || src->no_marker)
        return;
    if (!block_size && find_marker(src->next, src->avail, MARKER_SIZE) == NULL) {
        marker_size = SHORT_MARKER_SIZE;
        if (threads < MIN_THREADS_SHORT || find_marker(src->next, src->avail, SHORT_MARKER_SIZE) == NULL) {
            src->no_marker = 1; /* searching again for each small member would be slow */
            return;
        }
    }
    start_threads(src, threads, marker_size, at_start);
}

/* Make the next segment the available input. All earlier input must have been used. strm has the state
 * after it, or is NULL if this is not inside a deflate stream. Returns NULL at the end of the file or
 * after an error. */
static const pz_segment *next_segment(pz_source *src, zng_stream *strm) {
    pz_inflater *inflater = src->inflater;
    pz_ring *ring = &inflater->ring;

    if (inflater->current != NULL) {
        const pz_segment *segment = inflater->current;
        if (!segment->linked) {
            const pz_link *link = get_link(inflater, inflater->current_number);
            pz_link *next = get_link(inflater, inflater->current_number + 1);
            uint32_t window_len = 0;
            next->good = 1;
            if (strm != NULL && strm->data_type == BETWEEN_BLOCKS) {
                zng_inflateGetDictionary(strm, next->table + 256, &window_len);
                next->window_len = window_len;
            } else if (strm == NULL && link->good && segment->usable && !segment->stream_end)
                next_window(next, link, segment);
            else
                next->good = 0;
            pz_ring_link(ring);
        }
        pz_ring_release(ring);
        inflater->current = NULL;
    }
    if (!pz_ring_wait_done(ring, &inflater->current_number))
        return NULL;
    inflater->current = &inflater->segments[inflater->current_number % ring->size];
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
                return pz_error("out of memory");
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

static int write_output(pz_member *member, FILE *fout, const uint8_t *data, size_t len, uint32_t crc) {
    if (fout != NULL && fwrite(data, 1, len, fout) != len)
        return pz_error("write error");
    member->crc = zng_crc32_combine(member->crc, crc, (z_off64_t)len);
    member->total += len;
    return 0;
}

/* Decompress the deflate stream of a member. Returns 0, or -1 after an error. */
static int inflate_member(pz_source *src, FILE *fout, int32_t threads, pz_member *member, uint8_t *out_buf,
                          pz_totals *totals) {
    zng_stream *strm = member->strm;
    const pz_link *link = NULL;
    uint64_t searched = 0;
    int32_t err = Z_OK;

    while (err != Z_STREAM_END) {
        /* If the last call filled the output buffer, there may be more output without more input */
        if (src->avail == 0 && (!member->strm_active || strm->avail_out != 0)) {
            if (src->inflater != NULL) {
                const pz_segment *segment = next_segment(src, member->strm_active ? strm : NULL);
                link = get_link(src->inflater, src->inflater->current_number);
                if (segment != NULL && segment->usable && link->good) {
                    if (write_output(member, fout, segment->out, segment->out_len, segment->crc))
                        return -1;
                    size_t used = segment->in_len - segment->unused;
                    src->next += used;
                    src->avail -= used;
                    totals->in += used;
                    member->strm_active = 0;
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
        if (!member->strm_active) {
            zng_inflateReset(strm);
            if (link != NULL && link->good)
                zng_inflateSetDictionary(strm, link->table + 256, (uint32_t)link->window_len);
            member->strm_active = 1;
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
        if (write_output(member, fout, out_buf, have, zng_crc32_z(0, out_buf, have)))
            return -1;
    }
    return 0;
}

/* Get the next header. Returns 1, 0 if the rest of the input is not gzip, or -1 after an error. */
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

static int inflate_members(pz_source *src, FILE *fout, int32_t threads, zng_stream *strm, uint8_t *out_buf,
                           pz_totals *totals) {
    pz_header header;
    int found;

    while ((found = next_header(src, &header)) == 1) {
        pz_member member = {0};
        member.strm = strm;
        src->next += header.size;
        src->avail -= header.size;
        consider_threads(src, header.block_size, threads, 1);
        if (inflate_member(src, fout, threads, &member, out_buf, totals) || pz_fill(src, 8))
            return -1;
        if (src->avail < 8)
            return pz_error("corrupt: unexpected end of file");
        if (pz_get_le(src->next, 4) != member.crc)
            return pz_error("corrupt: incorrect data check");
        if (pz_get_le(src->next + 4, 4) != (uint32_t)member.total)
            return pz_error("corrupt: incorrect length check");
        src->next += 8;
        src->avail -= 8;
        totals->crc = zng_crc32_combine(totals->crc, member.crc, (z_off64_t)member.total);
        totals->out += member.total;
    }
    return found;
}

int pz_inflate(pz_source *src, FILE *fout, int32_t threads, int pass_through, pz_totals *totals) {
    zng_stream strm = {0};
    uint8_t *out_buf = malloc(PZ_BUF_SIZE);
    int status;

    memset(totals, 0, sizeof(*totals));
    if (out_buf == NULL || zng_inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        free(out_buf);
        return pz_error("out of memory");
    }
    status = inflate_members(src, fout, threads, &strm, out_buf, totals);
    zng_inflateEnd(&strm);
    free(out_buf);

    if (status == 0 && pass_through)
        status = copy(src, fout);
    else if (status == 0 && src->avail >= 2 && src->next[0] == 0x1f && src->next[1] == 0x8b)
        /* gzip fails here too, but pigz ignores the damaged member and removes the file */
        status = pz_error("corrupt: damaged header");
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
