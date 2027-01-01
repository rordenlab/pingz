/* pz_deflate.c -- parallel compression
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* The input is cut into blocks that are compressed separately and joined into one deflate stream. The
 * calling thread reads, workers compress, and a writer thread emits the blocks in order.
 *
 * Independent blocks use no history, and each but the last ends with two empty stored blocks. The
 * resulting bytes 00 00 FF FF 00 00 00 FF FF (as written by pigz -i) let a reader find the blocks.
 * Otherwise each block is primed with the 32K before it, which compresses slightly better.
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_ring.h"

/* With rsyncable, deflate blocks end where a rolling hash of the last 12 bytes has this value, which is
 * every 4096 bytes on average. A change in the input then only affects the output nearby. The hash and
 * its constants are those of pigz. */
#define RSYNC_MASK 0xfffu
#define RSYNC_HIT 0x7ffu

typedef struct pz_job_s {
    uint8_t *history;       /* PZ_WINDOW_SIZE bytes of preceding input, followed by the block */
    uint8_t *in;
    uint8_t *out;
    size_t read_len;        /* bytes in the buffer; those after in_len belong to the next job */
    size_t in_len;
    size_t out_len;
    uint32_t check;
    int last;
} pz_job;

typedef struct pz_deflater_s {
    FILE *fin;
    pz_memory memory[2];
    FILE *fout;
    const pz_options *opts;
    pz_job *jobs;           /* num_jobs elements, used as described in pz_ring.h */
    uint64_t num_jobs;
    size_t out_size;
    uint8_t start[PZ_NIFTI_SIZE]; /* the first start_len bytes of input */
    size_t start_len;
    uint32_t first_block;   /* length of the first block if it is different, or 0 */
    pz_totals totals;       /* only used by the thread that writes, as is header_size */
    size_t header_size;
    pz_ring ring;           /* only used with more than one thread */
} pz_deflater;

static int init_stream(zng_stream *strm, const pz_options *opts) {
    memset(strm, 0, sizeof(*strm));
    return zng_deflateInit2(strm, opts->level, Z_DEFLATED, -MAX_WBITS, 8, opts->strategy) == Z_OK;
}

/* Return the length of the data up to and including the next hash hit, or len if there is none */
static size_t next_hit(const uint8_t *data, size_t len) {
    uint32_t hash = RSYNC_HIT;

    for (size_t i = 0; i < len; i++) {
        hash = ((hash << 1) ^ data[i]) & RSYNC_MASK;
        if (hash == RSYNC_HIT)
            return i + 1;
    }
    return len;
}

/* Return the end of the last whole piece in a block, or its length if that leaves too little history */
static size_t last_hit(const uint8_t *data, size_t len) {
    size_t end = 0;

    for (;;) {
        size_t piece = next_hit(data + end, len - end);
        if (end + piece == len)
            return end < PZ_WINDOW_SIZE ? len : end;
        end += piece;
    }
}

static size_t read_input(pz_deflater *state, uint8_t *dest, size_t len) {
    if (state->fin != NULL) /* reading a terminal again after its end would wait for more input */
        return feof(state->fin) ? 0 : fread(dest, 1, len, state->fin);
    size_t done = 0;
    for (int i = 0; i < 2; i++) {
        pz_memory *part = &state->memory[i];
        size_t count = part->len < len - done ? part->len : len - done;
        if (count == 0) /* data may be NULL */
            continue;
        memcpy(dest + done, part->data, count);
        part->data += count;
        part->len -= count;
        done += count;
    }
    return done;
}

/* ===========================================================================
 * Fill a job with the next block of input. Buffers are allocated on first use, so that small inputs
 * need little memory.
 */
static int read_job(pz_deflater *state, pz_job *job, const pz_job *previous) {
    uint32_t block_size = state->opts->block_size;

    if (job->history == NULL) {
        job->history = malloc(PZ_WINDOW_SIZE + (size_t)block_size);
        job->out = malloc(state->out_size);
        if (job->history == NULL || job->out == NULL)
            return pz_error("out of memory");
        job->in = job->history + PZ_WINDOW_SIZE;
    }
    size_t kept = 0;
    if (previous == NULL) {
        kept = state->start_len;
        memcpy(job->in, state->start, kept);
    } else {
        kept = previous->read_len - previous->in_len;
        memcpy(job->in, previous->in + previous->in_len, kept);
        if (!state->opts->independent) /* a short block is preceded by its own history */
            memcpy(job->history, previous->in + previous->in_len - PZ_WINDOW_SIZE, PZ_WINDOW_SIZE);
    }
    job->read_len = kept + read_input(state, job->in + kept, block_size - kept);
    if (state->fin != NULL && ferror(state->fin))
        return pz_error("read error");
    job->in_len = job->read_len;
    if (previous == NULL && state->first_block && state->first_block < job->read_len)
        job->in_len = state->first_block;
    if (state->opts->rsyncable && job->read_len == block_size)
        job->in_len = last_hit(job->in, job->read_len);
    return 0;
}

static int compress_job(const pz_deflater *state, zng_stream *strm, pz_job *job, int first) {
    static const uint8_t empty_block[5] = {0, 0, 0, 0xff, 0xff};
    int independent = state->opts->independent;

    if (first || independent)
        zng_deflateReset(strm);
    else {
        /* A stream that is reset before deflateSetDictionary can choose matches that depend on its
         * earlier input. A new stream keeps the output independent of which thread runs the job. */
        zng_deflateEnd(strm);
        if (!init_stream(strm, state->opts))
            return pz_error("out of memory");
        zng_deflateSetDictionary(strm, job->history, PZ_WINDOW_SIZE);
    }
    strm->next_in = job->in;
    strm->next_out = job->out;
    strm->avail_out = (uint32_t)(state->out_size - sizeof(empty_block));
    size_t left = job->in_len;
    if (state->opts->rsyncable) {
        size_t piece;
        while ((piece = next_hit(strm->next_in, left)) < left) {
            strm->avail_in = (uint32_t)piece;
            zng_deflate(strm, Z_SYNC_FLUSH);
            left -= piece;
        }
    }
    strm->avail_in = (uint32_t)left;
    int32_t err = zng_deflate(strm, job->last ? Z_FINISH : Z_SYNC_FLUSH);
    if (err != (job->last ? Z_STREAM_END : Z_OK) || strm->avail_in != 0 || strm->avail_out == 0)
        return pz_error("internal error: compressed block is too large");
    job->out_len = state->out_size - sizeof(empty_block) - strm->avail_out;
    if (independent && !job->last) {
        memcpy(job->out + job->out_len, empty_block, sizeof(empty_block));
        job->out_len += sizeof(empty_block);
    }
    job->check = pz_checksum(state->opts->header.format, job->in, job->in_len);
    return 0;
}

/* ===========================================================================
 * Write a job, with the header before the first and the trailer after the last
 */
static int write_job(pz_deflater *state, const pz_job *job, int first) {
    FILE *fout = state->fout;
    pz_totals *totals = &state->totals;

    if (first) {
        pz_header header = state->opts->header;
        if (state->opts->independent && !state->opts->rsyncable && !job->last) {
            header.first_block = (uint32_t)job->in_len;
            header.block_size = state->opts->block_size;
        }
        state->header_size = pz_write_header(fout, &header, state->opts->level);
    }
    pz_index *index = state->opts->index;
    if (index != NULL && pz_add_to_index(index, state->header_size + totals->in, totals->out))
        return pz_error("out of memory");
    fwrite(job->out, 1, job->out_len, fout);
    totals->check = pz_checksum_combine(state->opts->header.format, totals->check, job->check, job->in_len);
    totals->in += job->out_len;
    totals->out += job->in_len;
    if (job->last) {
        pz_write_trailer(fout, &state->opts->header, state->header_size, totals);
        if (index != NULL) {
            index->block_size = state->opts->block_size;
            index->compressed_size = state->header_size + totals->in + 8;
            index->original_size = totals->out;
        }
    }
    return ferror(fout) ? pz_error("write error") : 0;
}

static pz_thread_ret PZ_THREAD_CALL compress_thread(void *arg) {
    pz_deflater *state = arg;
    zng_stream strm;
    uint64_t number;

    if (!init_stream(&strm, state->opts)) {
        pz_error("out of memory");
        pz_ring_fail(&state->ring);
        return 0;
    }
    while (pz_ring_start(&state->ring, &number)) {
        if (compress_job(state, &strm, &state->jobs[number % state->num_jobs], number == 0) != 0)
            pz_ring_fail(&state->ring);
        pz_ring_done(&state->ring, number);
    }
    zng_deflateEnd(&strm);
    return 0;
}

static pz_thread_ret PZ_THREAD_CALL write_thread(void *arg) {
    pz_deflater *state = arg;
    uint64_t number;

    while (pz_ring_wait_done(&state->ring, &number)) {
        if (write_job(state, &state->jobs[number % state->num_jobs], number == 0) != 0) {
            if (!pz_ring_is_finished(&state->ring))
                pz_exit_if_stdin(state->fin);
            pz_ring_fail(&state->ring);
        }
        pz_ring_release(&state->ring);
    }
    return 0;
}

/* ===========================================================================
 * Read all input. A block is only passed on once the next one has been read, because the last block
 * is compressed differently.
 */
static int deflate_threads(pz_deflater *state) {
    pz_ring *ring = &state->ring;
    int32_t max_workers = state->opts->threads;
    int32_t num_workers = 0;
    int last = 0;
    pz_thread writer;
    pz_thread *workers = malloc((size_t)max_workers * sizeof(*workers));

    if (workers == NULL || pz_ring_init(ring, state->num_jobs) != 0) {
        free(workers);
        return pz_error("out of memory");
    }
    int have_writer = pz_thread_create(&writer, write_thread, state) == 0;
    if (!have_writer)
        pz_error("cannot create a thread");
    if (!have_writer || read_job(state, &state->jobs[0], NULL) != 0)
        pz_ring_fail(ring);

    for (uint64_t number = 0; !last && pz_ring_wait_free(ring, number + 1); number++) {
        pz_job *job = &state->jobs[number % state->num_jobs];
        pz_job *next = &state->jobs[(number + 1) % state->num_jobs];
        if (read_job(state, next, job) != 0) {
            pz_ring_fail(ring);
            break;
        }
        last = job->last = next->in_len == 0;
        pz_ring_publish(ring);
        if (num_workers < max_workers && pz_thread_create(&workers[num_workers], compress_thread, state) == 0)
            num_workers++;
        if (num_workers == 0) {
            pz_error("cannot create a thread");
            pz_ring_fail(ring);
        }
    }

    pz_ring_finish(ring);
    while (num_workers > 0)
        pz_thread_join(workers[--num_workers]);
    if (have_writer)
        pz_thread_join(writer);
    int failed = ring->failed;
    pz_ring_destroy(ring);
    free(workers);
    return failed ? -1 : 0;
}

/* ===========================================================================
 * The same work on the calling thread
 */
static int deflate_serial(pz_deflater *state) {
    zng_stream strm;
    int last = 0;

    if (!init_stream(&strm, state->opts))
        return pz_error("out of memory");
    int err = read_job(state, &state->jobs[0], NULL);
    for (uint64_t number = 0; err == 0 && !last; number++) {
        pz_job *job = &state->jobs[number % 2];
        pz_job *next = &state->jobs[(number + 1) % 2];
        err = read_job(state, next, job);
        if (err)
            break;
        last = job->last = next->in_len == 0;
        err = compress_job(state, &strm, job, number == 0);
        if (err == 0)
            err = write_job(state, job, number == 0);
    }
    zng_deflateEnd(&strm);
    return err;
}

int pz_deflate(FILE *fin, FILE *fout, const pz_options *opts) {
    pz_deflater state = {0};
    pz_options fitted = *opts;
    int status;

    state.fin = fin;
    memcpy(state.memory, opts->memory, sizeof(state.memory));
    state.fout = fout;
    if (opts->fit_images) {
        state.start_len = read_input(&state, state.start, sizeof(state.start));
        pz_fit_nifti(state.start, state.start_len, &state.first_block, &fitted.block_size);
        opts = &fitted;
    }
    state.opts = opts;
    state.totals.check = pz_checksum(opts->header.format, NULL, 0);
    state.num_jobs = 2 * (uint64_t)opts->threads;
    state.jobs = calloc((size_t)state.num_jobs, sizeof(*state.jobs));
    if (state.jobs == NULL)
        return pz_error("out of memory");
    /* deflateBound does not count the marker that ends a flushed block. Flushing at every hash hit adds
     * 10 bytes or less to each piece, and pieces have at least 5 bytes. */
    state.out_size = zng_deflateBound(NULL, opts->block_size) + 32;
    if (opts->rsyncable)
        state.out_size += 2 * (size_t)opts->block_size;

    status = opts->threads > 1 ? deflate_threads(&state) : deflate_serial(&state);

    for (uint64_t i = 0; i < state.num_jobs; i++) {
        free(state.jobs[i].history);
        free(state.jobs[i].out);
    }
    free(state.jobs);
    return status;
}
