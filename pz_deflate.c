/* pz_deflate.c -- parallel gzip compression
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* The input is cut into blocks that are compressed separately and joined into one gzip member. The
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
#include "pz_port.h"

/* With rsyncable, deflate blocks end where a rolling hash of the last 19 bytes has this value, which is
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
    uint32_t crc;
    int last;
    int done;
} pz_job;

typedef struct pz_ring_s {
    FILE *fin;
    FILE *fout;
    const pz_options *opts;
    pz_job *jobs;           /* job n uses jobs[n % num_jobs] */
    uint64_t num_jobs;
    size_t out_size;
    uint32_t crc;           /* crc and total are only used by the thread that writes */
    uint64_t total;

    pz_mutex mutex;         /* protects everything below, and done in each job */
    pz_cond can_read;
    pz_cond can_compress;
    pz_cond can_write;
    uint64_t published;     /* number of jobs read, started and written so far */
    uint64_t started;
    uint64_t written;
    int finished;           /* no more jobs will be published */
    int failed;
} pz_ring;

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

/* ===========================================================================
 * Fill a job with the next block of input. Buffers are allocated on first use, so that small inputs
 * need little memory.
 */
static int read_job(pz_ring *ring, pz_job *job, const pz_job *previous) {
    uint32_t block_size = ring->opts->block_size;

    if (job->history == NULL) {
        job->history = malloc(PZ_WINDOW_SIZE + (size_t)block_size);
        job->out = malloc(ring->out_size);
        if (job->history == NULL || job->out == NULL)
            return pz_error("out of memory");
        job->in = job->history + PZ_WINDOW_SIZE;
    }
    size_t kept = 0;
    if (previous != NULL) {
        kept = previous->read_len - previous->in_len;
        memcpy(job->in, previous->in + previous->in_len, kept);
        if (!ring->opts->independent) /* a short block is preceded by its own history */
            memcpy(job->history, previous->in + previous->in_len - PZ_WINDOW_SIZE, PZ_WINDOW_SIZE);
    }
    /* Reading a terminal again after its end would wait for more input */
    job->read_len = kept + (feof(ring->fin) ? 0 : fread(job->in + kept, 1, block_size - kept, ring->fin));
    if (ferror(ring->fin))
        return pz_error("read error");
    job->in_len = job->read_len;
    if (ring->opts->rsyncable && job->read_len == block_size)
        job->in_len = last_hit(job->in, job->read_len);
    return 0;
}

static int compress_job(const pz_ring *ring, zng_stream *strm, pz_job *job, int first) {
    static const uint8_t empty_block[5] = {0, 0, 0, 0xff, 0xff};
    int independent = ring->opts->independent;

    if (first || independent)
        zng_deflateReset(strm);
    else {
        /* A stream that is reset before deflateSetDictionary can choose matches that depend on its
         * earlier input. A new stream keeps the output independent of which thread runs the job. */
        zng_deflateEnd(strm);
        if (!init_stream(strm, ring->opts))
            return pz_error("out of memory");
        zng_deflateSetDictionary(strm, job->history, PZ_WINDOW_SIZE);
    }
    strm->next_in = job->in;
    strm->next_out = job->out;
    strm->avail_out = (uint32_t)(ring->out_size - sizeof(empty_block));
    size_t left = job->in_len;
    if (ring->opts->rsyncable) {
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
    job->out_len = ring->out_size - sizeof(empty_block) - strm->avail_out;
    if (independent && !job->last) {
        memcpy(job->out + job->out_len, empty_block, sizeof(empty_block));
        job->out_len += sizeof(empty_block);
    }
    job->crc = zng_crc32_z(0, job->in, job->in_len);
    return 0;
}

/* ===========================================================================
 * Write a job, with the gzip header before the first and the trailer after the last
 */
static int write_job(pz_ring *ring, const pz_job *job, int first) {
    FILE *fout = ring->fout;

    if (first) {
        pz_header header = ring->opts->header;
        if (ring->opts->independent && !ring->opts->rsyncable && !job->last) {
            header.first_block = (uint32_t)job->in_len;
            header.block_size = ring->opts->block_size;
        }
        pz_write_header(fout, &header, ring->opts->level);
    }
    fwrite(job->out, 1, job->out_len, fout);
    ring->crc = zng_crc32_combine(ring->crc, job->crc, (z_off64_t)job->in_len);
    ring->total += job->in_len;
    if (job->last) {
        pz_put_le(fout, ring->crc, 4);
        pz_put_le(fout, (uint32_t)ring->total, 4);
    }
    return ferror(fout) ? pz_error("write error") : 0;
}

/* ===========================================================================
 * Stop all threads after an error
 */
static void fail(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->failed = 1;
    pz_cond_broadcast(&ring->can_read);
    pz_cond_broadcast(&ring->can_compress);
    pz_cond_broadcast(&ring->can_write);
    pz_mutex_unlock(&ring->mutex);
}

static pz_thread_ret PZ_THREAD_CALL compress_thread(void *arg) {
    pz_ring *ring = arg;
    zng_stream strm;

    if (!init_stream(&strm, ring->opts)) {
        pz_error("out of memory");
        fail(ring);
        return 0;
    }
    pz_mutex_lock(&ring->mutex);
    for (;;) {
        while (ring->started == ring->published && !ring->finished && !ring->failed)
            pz_cond_wait(&ring->can_compress, &ring->mutex);
        if (ring->started == ring->published || ring->failed)
            break;
        uint64_t number = ring->started++;
        pz_job *job = &ring->jobs[number % ring->num_jobs];
        pz_mutex_unlock(&ring->mutex);
        int err = compress_job(ring, &strm, job, number == 0);
        if (err)
            fail(ring);
        pz_mutex_lock(&ring->mutex);
        job->done = !err;
        if (number == ring->written)
            pz_cond_signal(&ring->can_write);
    }
    pz_mutex_unlock(&ring->mutex);
    zng_deflateEnd(&strm);
    return 0;
}

static pz_thread_ret PZ_THREAD_CALL write_thread(void *arg) {
    pz_ring *ring = arg;
    int last = 0;

    pz_mutex_lock(&ring->mutex);
    while (!last) {
        pz_job *job = &ring->jobs[ring->written % ring->num_jobs];
        while (!job->done && !ring->failed)
            pz_cond_wait(&ring->can_write, &ring->mutex);
        if (ring->failed)
            break;
        pz_mutex_unlock(&ring->mutex);
        int err = write_job(ring, job, ring->written == 0);
        if (err)
            fail(ring);
        pz_mutex_lock(&ring->mutex);
        last = job->last;
        job->done = 0;
        ring->written++;
        pz_cond_signal(&ring->can_read);
    }
    pz_mutex_unlock(&ring->mutex);
    return 0;
}

/* ===========================================================================
 * Wait until job number can be reused for reading. Returns 0 after an error in another thread.
 */
static int wait_for_job(pz_ring *ring, uint64_t number) {
    pz_mutex_lock(&ring->mutex);
    while (number - ring->written >= ring->num_jobs && !ring->failed)
        pz_cond_wait(&ring->can_read, &ring->mutex);
    int ready = !ring->failed;
    pz_mutex_unlock(&ring->mutex);
    return ready;
}

static void publish_job(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->published++;
    pz_cond_signal(&ring->can_compress);
    pz_mutex_unlock(&ring->mutex);
}

/* ===========================================================================
 * Read all input. A block is only passed on once the next one has been read, because the last block
 * is compressed differently.
 */
static int deflate_threads(pz_ring *ring) {
    int32_t max_workers = ring->opts->threads;
    int32_t num_workers = 0;
    pz_thread writer;
    pz_thread *workers = malloc((size_t)max_workers * sizeof(*workers));

    if (workers == NULL)
        return pz_error("out of memory");
    pz_mutex_init(&ring->mutex);
    pz_cond_init(&ring->can_read);
    pz_cond_init(&ring->can_compress);
    pz_cond_init(&ring->can_write);
    int have_writer = pz_thread_create(&writer, write_thread, ring) == 0;
    if (!have_writer || read_job(ring, &ring->jobs[0], NULL) != 0)
        fail(ring);

    for (uint64_t number = 0; wait_for_job(ring, number + 1); number++) {
        pz_job *job = &ring->jobs[number % ring->num_jobs];
        pz_job *next = &ring->jobs[(number + 1) % ring->num_jobs];
        if (read_job(ring, next, job) != 0) {
            fail(ring);
            break;
        }
        job->last = next->in_len == 0;
        publish_job(ring);
        if (num_workers < max_workers && pz_thread_create(&workers[num_workers], compress_thread, ring) == 0)
            num_workers++;
        if (num_workers == 0) {
            fail(ring);
            break;
        }
        if (job->last)
            break;
    }

    pz_mutex_lock(&ring->mutex);
    ring->finished = 1;
    pz_cond_broadcast(&ring->can_compress);
    pz_mutex_unlock(&ring->mutex);
    while (num_workers > 0)
        pz_thread_join(workers[--num_workers]);
    if (have_writer)
        pz_thread_join(writer);
    pz_cond_destroy(&ring->can_write);
    pz_cond_destroy(&ring->can_compress);
    pz_cond_destroy(&ring->can_read);
    pz_mutex_destroy(&ring->mutex);
    free(workers);
    return ring->failed ? -1 : 0;
}

/* ===========================================================================
 * The same work on the calling thread
 */
static int deflate_serial(pz_ring *ring) {
    zng_stream strm;
    int last = 0;

    if (!init_stream(&strm, ring->opts))
        return pz_error("out of memory");
    int err = read_job(ring, &ring->jobs[0], NULL);
    for (uint64_t number = 0; err == 0 && !last; number++) {
        pz_job *job = &ring->jobs[number % 2];
        pz_job *next = &ring->jobs[(number + 1) % 2];
        err = read_job(ring, next, job);
        if (err)
            break;
        last = job->last = next->in_len == 0;
        err = compress_job(ring, &strm, job, number == 0);
        if (err == 0)
            err = write_job(ring, job, number == 0);
    }
    zng_deflateEnd(&strm);
    return err;
}

int pz_deflate(FILE *fin, FILE *fout, const pz_options *opts) {
    pz_ring ring = {0};
    int status;

    ring.fin = fin;
    ring.fout = fout;
    ring.opts = opts;
    ring.num_jobs = 2 * (uint64_t)opts->threads;
    ring.jobs = calloc((size_t)ring.num_jobs, sizeof(*ring.jobs));
    if (ring.jobs == NULL)
        return pz_error("out of memory");
    /* deflateBound does not count the marker that ends a flushed block. Flushing at every hash hit adds
     * 10 bytes or less to each piece, and pieces have at least 5 bytes. */
    ring.out_size = zng_deflateBound(NULL, opts->block_size) + 32;
    if (opts->rsyncable)
        ring.out_size += 2 * (size_t)opts->block_size;

    status = opts->threads > 1 ? deflate_threads(&ring) : deflate_serial(&ring);

    for (uint64_t i = 0; i < ring.num_jobs; i++) {
        free(ring.jobs[i].history);
        free(ring.jobs[i].out);
    }
    free(ring.jobs);
    return status;
}
