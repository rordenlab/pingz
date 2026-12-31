/* pz_inflate.c -- serial and parallel gzip decompression
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* A file with independent blocks is cut into segments after each marker (see pz_deflate.c). One thread
 * reads and cuts, workers decompress segments, and the calling thread checks and writes them in order.
 *
 * The bytes of a marker can also occur in compressed data, so a cut is only a guess. The result of a
 * worker is used if the data before it ended exactly between two deflate blocks at the cut, and if it
 * decompressed without needing earlier data. It is then the same as that of a serial decoder. Other
 * segments, which includes those with the end of one member and the start of the next, are decompressed
 * by the calling thread. It can return to using the results of workers at any later cut.
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_ring.h"

#define MARKER_SIZE 9
/* Limits the memory used per segment, for both its compressed and decompressed data. Larger ones are
 * decompressed by the calling thread. */
#define MAX_SEGMENT (16 * 1024 * 1024)

/* Value of data_type when inflate has used all bits up to the end of a block that is not the last */
#define BETWEEN_BLOCKS 128

typedef struct pz_segment_s {
    uint8_t *in;
    uint8_t *out;
    size_t in_size;         /* bytes allocated */
    size_t out_size;
    size_t in_len;
    size_t out_len;
    size_t unused;          /* bytes of input after the end of the deflate stream */
    uint32_t crc;
    int usable;             /* decompressed from its start up to the end of a deflate block */
    int stream_end;
} pz_segment;

typedef struct pz_inflater_s {
    pz_ring ring;
    pz_segment *segments;
    pz_source file;         /* only used by the thread that reads */
    pz_thread reader;
    pz_thread *workers;
    int32_t num_workers;
    int holds_segment;      /* the calling thread is still using the oldest segment */
} pz_inflater;

/* Decompression of one member by the calling thread */
typedef struct pz_member_s {
    zng_stream *strm;
    int strm_active;        /* strm has the state at the current position */
    uint8_t window[PZ_WINDOW_SIZE]; /* the last window_len bytes of output, if there are threads */
    size_t window_len;
    uint32_t crc;
    uint64_t total;
} pz_member;

/* Return the end of the first marker, or NULL. Compares the last byte first, so that most steps skip
 * the length of the marker. */
static const uint8_t *find_marker(const uint8_t *data, size_t len) {
    static const uint8_t marker[MARKER_SIZE] = {0, 0, 0xff, 0xff, 0, 0, 0, 0xff, 0xff};

    for (size_t i = MARKER_SIZE - 1; i < len;) {
        if (data[i] == 0xff) {
            if (memcmp(data + i - (MARKER_SIZE - 1), marker, MARKER_SIZE) == 0)
                return data + i + 1;
            i++;
        } else
            i += data[i] == 0 ? 2 : MARKER_SIZE;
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
static int read_segment(pz_source *file, pz_segment *segment) {
    segment->in_len = 0;
    for (;;) {
        if (pz_fill(file, PZ_BUF_SIZE / 2))
            return -1;
        const uint8_t *marker_end = find_marker(file->next, file->avail);
        size_t len = file->avail;
        if (marker_end != NULL)
            len = (size_t)(marker_end - file->next);
        else if (!feof(file->file))
            len -= MARKER_SIZE - 1; /* may be the start of a marker */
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
        if (read_segment(&inflater->file, segment))
            pz_ring_fail(ring);
        else if (segment->in_len == 0)
            break;
        else
            pz_ring_publish(ring);
    }
    pz_ring_finish(ring);
    return 0;
}

static void inflate_segment(zng_stream *strm, pz_segment *segment) {
    int32_t err;

    segment->usable = 0;
    zng_inflateReset(strm);
    strm->next_in = segment->in;
    strm->avail_in = (uint32_t)segment->in_len;
    do {
        if (strm->total_out >= MAX_SEGMENT ||
            grow(&segment->out, &segment->out_size, strm->total_out ? strm->total_out + 1 : 1024 * 1024))
            return;
        strm->next_out = segment->out + strm->total_out;
        strm->avail_out = (uint32_t)(segment->out_size - strm->total_out);
        err = zng_inflate(strm, Z_NO_FLUSH);
    } while ((err == Z_OK || err == Z_BUF_ERROR) && strm->avail_out == 0 &&
             (strm->avail_in != 0 || strm->data_type != BETWEEN_BLOCKS));
    segment->stream_end = err == Z_STREAM_END;
    if (!segment->stream_end && (strm->avail_in != 0 || strm->data_type != BETWEEN_BLOCKS))
        return;
    segment->unused = strm->avail_in;
    segment->out_len = strm->total_out;
    segment->crc = zng_crc32_z(0, segment->out, segment->out_len);
    segment->usable = 1;
}

static pz_thread_ret PZ_THREAD_CALL inflate_thread(void *arg) {
    pz_inflater *inflater = arg;
    zng_stream strm = {0};
    uint64_t number;

    zng_inflateInit2(&strm, -MAX_WBITS); /* if this fails, no segment becomes usable */
    while (pz_ring_start(&inflater->ring, &number)) {
        pz_segment *segment = &inflater->segments[number % inflater->ring.size];
        inflate_segment(&strm, segment);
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
    }
    pz_ring_destroy(&inflater->ring);
    free(inflater->file.buf);
    free(inflater->workers);
    free(inflater->segments);
    free(inflater);
}

/* ===========================================================================
 * Let threads read the rest of src. If that is not possible, src is left as it is.
 */
static void start_threads(pz_source *src, int32_t threads) {
    uint64_t num_segments = 2 * (uint64_t)threads;
    pz_inflater *inflater = calloc(1, sizeof(*inflater));

    if (inflater == NULL)
        return;
    inflater->segments = calloc((size_t)num_segments, sizeof(*inflater->segments));
    inflater->workers = malloc((size_t)threads * sizeof(*inflater->workers));
    inflater->file = *src;
    inflater->file.buf = inflater->file.next = malloc(PZ_BUF_SIZE);
    if (inflater->segments == NULL || inflater->workers == NULL || inflater->file.buf == NULL ||
        pz_ring_init(&inflater->ring, num_segments) != 0) {
        free(inflater->file.buf);
        free(inflater->workers);
        free(inflater->segments);
        free(inflater);
        return;
    }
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

/* Make the next segment the available input. All earlier input must have been used. Returns NULL at the
 * end of the file or after an error. */
static const pz_segment *next_segment(pz_source *src) {
    pz_inflater *inflater = src->inflater;
    uint64_t number;

    if (inflater->holds_segment)
        pz_ring_release(&inflater->ring);
    inflater->holds_segment = pz_ring_wait_done(&inflater->ring, &number);
    if (!inflater->holds_segment)
        return NULL;
    const pz_segment *segment = &inflater->segments[number % inflater->ring.size];
    src->next = segment->in;
    src->avail = segment->in_len;
    return segment;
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
            const pz_segment *segment = next_segment(src);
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

static int write_output(pz_member *member, FILE *fout, const uint8_t *data, size_t len, uint32_t crc,
                        int keep_window) {
    if (fout != NULL && fwrite(data, 1, len, fout) != len)
        return pz_error("write error");
    member->crc = zng_crc32_combine(member->crc, crc, (z_off64_t)len);
    member->total += len;
    if (keep_window) {
        size_t added = len < PZ_WINDOW_SIZE ? len : PZ_WINDOW_SIZE;
        size_t kept = member->window_len < PZ_WINDOW_SIZE - added ? member->window_len : PZ_WINDOW_SIZE - added;
        memmove(member->window, member->window + member->window_len - kept, kept);
        memcpy(member->window + kept, data + len - added, added);
        member->window_len = kept + added;
    }
    return 0;
}

/* Decompress the deflate stream of a member. Returns 0, or -1 after an error. */
static int inflate_member(pz_source *src, FILE *fout, pz_member *member, uint8_t *out_buf, pz_totals *totals) {
    zng_stream *strm = member->strm;
    int threaded = src->inflater != NULL;
    int32_t err = Z_OK;

    while (err != Z_STREAM_END) {
        /* If the last call filled the output buffer, there may be more output without more input */
        if (src->avail == 0 && (!member->strm_active || strm->avail_out != 0)) {
            if (threaded) {
                int between_blocks = !member->strm_active || strm->data_type == BETWEEN_BLOCKS;
                const pz_segment *segment = next_segment(src);
                if (segment != NULL && segment->usable && between_blocks) {
                    if (write_output(member, fout, segment->out, segment->out_len, segment->crc, 1))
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
            } else if (pz_fill(src, 1))
                return -1;
            if (src->avail == 0)
                return pz_error("corrupt: unexpected end of file");
        }
        if (!member->strm_active) {
            zng_inflateReset(strm);
            if (member->window_len)
                zng_inflateSetDictionary(strm, member->window, (uint32_t)member->window_len);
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
        if (write_output(member, fout, out_buf, have, zng_crc32_z(0, out_buf, have), threaded))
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
        pz_member member;
        member.strm = strm;
        member.strm_active = 0;
        member.window_len = 0; /* clearing the window would be slow for small members */
        member.crc = 0;
        member.total = 0;
        src->next += header.size;
        src->avail -= header.size;
        if (threads > 1 && src->inflater == NULL) {
            if (header.block_size || (!src->no_marker && find_marker(src->next, src->avail) != NULL))
                start_threads(src, threads);
            else
                src->no_marker = 1; /* searching again for each small member would be slow */
        }
        if (inflate_member(src, fout, &member, out_buf, totals) || pz_fill(src, 8))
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
