/* pz_bgzf.c -- BGZF, the blocked gzip files of genomics tools such as bgzip, and reading MiGz, mgzip and pgzip
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* A BGZF file is a series of gzip members of at most 64K, before and after compression. An extra field
 * holds the size of the member:
 *
 *     'B' 'C'  2 (uint16)  size - 1 (uint16)
 *
 * The last member is empty. Readers such as htslib expect no other header fields.
 *
 * MiGz and mgzip have a similar field with the size of the deflate data, for members of any size:
 *
 *     'M' 'Z'  4 (uint16)  size (uint32)
 *
 * pgzip for Python has that of the whole member instead:
 *
 *     'I' 'G'  4 (uint16)  size (uint32)
 */

#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_ring.h"

#define HEADER_SIZE 18
#define TRAILER_SIZE 8
/* Small members are joined to jobs with this many compressed and decompressed bytes */
#define JOB_SIZE (512 * 1024)
/* Larger members need too much memory. pz_inflate.c divides them. As deflate compresses by at most 1032, the
 * stored length of a smaller one, which is modulo 2^32, is right. */
#define MAX_MEMBER (UINT32_MAX / 1032)
#define MAX_OUTPUT (4 * 1024 * 1024)

/* ===========================================================================
 * Compression
 */

static void put_le(uint8_t *dest, uint32_t value, int bytes) {
    for (; bytes > 0; bytes--, value >>= 8)
        *dest++ = (uint8_t)value;
}

/* Write a member and return its size. A deflate stream that would be too long is replaced by a stored block. */
static size_t write_member(zng_stream *strm, const uint8_t *in, size_t len, uint8_t *out) {
    static const uint8_t header[HEADER_SIZE] = {0x1f, 0x8b, 8, 4, 0, 0, 0, 0, 0, 0xff, 6, 0, 'B', 'C', 2, 0};
    uint8_t *data = out + HEADER_SIZE;
    size_t data_len;

    zng_deflateReset(strm);
    strm->next_in = in;
    strm->avail_in = (uint32_t)len;
    strm->next_out = data;
    strm->avail_out = PZ_BGZF_SIZE - HEADER_SIZE - TRAILER_SIZE;
    if (zng_deflate(strm, Z_FINISH) == Z_STREAM_END)
        data_len = strm->total_out;
    else {
        data[0] = 1;
        put_le(data + 1, (uint32_t)len, 2);
        put_le(data + 3, ~(uint32_t)len, 2);
        memcpy(data + 5, in, len);
        data_len = len + 5;
    }
    size_t size = HEADER_SIZE + data_len + TRAILER_SIZE;
    memcpy(out, header, HEADER_SIZE);
    put_le(out + 16, (uint32_t)size - 1, 2);
    put_le(data + data_len, pz_checksum(PZ_GZIP, in, len), 4);
    put_le(data + data_len + 4, (uint32_t)len, 4);
    return size;
}

size_t pz_deflate_bgzf(zng_stream *strm, const uint8_t *in, size_t len, uint8_t *out) {
    size_t size = 0;

    for (size_t done = 0; done < len; done += PZ_BGZF_BLOCK)
        size += write_member(strm, in + done, len - done < PZ_BGZF_BLOCK ? len - done : PZ_BGZF_BLOCK, out + size);
    return size;
}

void pz_write_bgzf_end(FILE *fout) {
    static const uint8_t end[28] = {0x1f, 0x8b, 8, 4, 0, 0, 0, 0, 0, 0xff, 6, 0, 'B', 'C', 2, 0, 27, 0, 3};
    fwrite(end, 1, sizeof(end), fout);
}

/* ===========================================================================
 * Decompression. The calling thread groups whole members into jobs.
 */

typedef struct pz_bgzf_job_s {
    uint8_t *in;            /* size bytes, followed by as many for out */
    uint8_t *out;
    size_t size;
    size_t in_len;
    size_t out_len;
    size_t deflate_len;     /* in_len without headers and trailers */
    uint32_t check;
    const char *problem;    /* in the member after out_len, or NULL */
} pz_bgzf_job;

typedef struct pz_bgzf_s {
    pz_ring ring;
    pz_source *src;         /* the writer only uses the output and format */
    FILE *fout;
    pz_totals *totals;
    pz_bgzf_job *jobs;
    int damaged;
} pz_bgzf;

/* If the source starts with a whole member whose header has its size, return that and get the length of its
 * data. To not trust a wrong size, another member or the end of the file must follow. Otherwise, returns 0. */
static size_t find_member(pz_source *src, size_t *out_len) {
    pz_header header;

    if (pz_fill(src, PZ_BGZF_SIZE + 2) || pz_read_header(src->next, src->avail, &header) != 0)
        return 0;
    size_t size = header.member_size;
    if (size < header.size + TRAILER_SIZE || size > MAX_MEMBER || pz_fill(src, size + 2) || size > src->avail)
        return 0;
    if (src->avail > size && (src->avail - size < 2 || pz_get_le(src->next + size, 2) != 0x8b1f))
        return 0;
    *out_len = pz_get_le(src->next + size - 4, 4);
    return *out_len <= MAX_OUTPUT ? size : 0;
}

static int read_members(void *arg, uint64_t number) {
    pz_bgzf *state = arg;
    pz_source *src = state->src;
    pz_bgzf_job *job = &state->jobs[number % state->ring.size];
    size_t total_out = 0;
    size_t size, out_len;

    job->in_len = 0;
    while ((size = find_member(src, &out_len)) != 0) {
        size_t need = size > out_len ? size : out_len;
        if (job->in_len == 0 && need > job->size) {
            free(job->in);
            job->size = need > JOB_SIZE ? need : JOB_SIZE;
            job->in = malloc(2 * job->size);
            if (job->in == NULL)
                return pz_error("out of memory");
            job->out = job->in + job->size;
        }
        if (job->in_len + size > job->size || total_out + out_len > job->size)
            break;
        memcpy(job->in + job->in_len, src->next, size);
        job->in_len += size;
        total_out += out_len;
        src->next += size;
        src->avail -= size;
    }
    return ferror(src->file) ? -1 : job->in_len != 0;
}

/* The stored sizes are not used here. If a wrong one skipped members, they are in the same job, and only
 * fail if there is no space for them. */
static void inflate_job(zng_stream *strm, pz_bgzf_job *job) {
    const uint8_t *next = job->in;
    const uint8_t *end = next + job->in_len;
    pz_header header;

    job->out_len = job->deflate_len = 0;
    job->check = 0;
    job->problem = NULL;
    while (next < end) {
        uint8_t *out = job->out + job->out_len;
        if (pz_read_header(next, (size_t)(end - next), &header) != 0 || header.format != PZ_GZIP) {
            job->problem = "damaged or unsupported header";
            return;
        }
        zng_inflateReset(strm);
        strm->next_in = next + header.size;
        strm->avail_in = (uint32_t)(end - strm->next_in);
        strm->next_out = out;
        strm->avail_out = (uint32_t)(job->size - job->out_len);
        int32_t err = zng_inflate(strm, Z_FINISH);
        size_t out_len = strm->total_out;
        uint32_t check = pz_checksum(PZ_GZIP, out, out_len);
        if (err != Z_STREAM_END || strm->avail_in < TRAILER_SIZE)
            job->problem = strm->msg ? strm->msg : "incorrect block size";
        else if (check != pz_get_le(strm->next_in, 4))
            job->problem = "incorrect data check";
        else if (out_len != pz_get_le(strm->next_in + 4, 4))
            job->problem = "incorrect length check";
        if (job->problem != NULL)
            return;
        job->check = pz_checksum_combine(PZ_GZIP, job->check, check, out_len);
        job->out_len += out_len;
        job->deflate_len += strm->total_in;
        next = strm->next_in + TRAILER_SIZE;
    }
}

static pz_thread_ret PZ_THREAD_CALL inflate_thread(void *arg) {
    pz_bgzf *state = arg;
    zng_stream strm = {0};
    uint64_t number;

    if (zng_inflateInit2(&strm, -MAX_WBITS) != Z_OK) {
        pz_error("out of memory");
        pz_ring_fail(&state->ring);
        return 0;
    }
    while (pz_ring_start(&state->ring, &number)) {
        inflate_job(&strm, &state->jobs[number % state->ring.size]);
        pz_ring_done(&state->ring, number);
    }
    zng_inflateEnd(&strm);
    return 0;
}

static int write_members(void *arg, uint64_t number) {
    pz_bgzf *state = arg;
    const pz_bgzf_job *job = &state->jobs[number % state->ring.size];

    if (pz_write_output(state->src, state->totals, state->fout, job->out, job->out_len, job->check))
        return -1;
    state->totals->in += job->deflate_len;
    if (job->problem == NULL)
        return 0;
    state->damaged = 1;
    return pz_error("corrupt: %s", job->problem);
}

int pz_inflate_sized(pz_source *src, FILE *fout, int32_t threads, pz_totals *totals) {
    pz_bgzf state = {.src = src, .fout = fout, .totals = totals};
    pz_tasks tasks = {&state.ring, &state, src->file, read_members, inflate_thread, write_members};
    uint64_t num_jobs = 2 * (uint64_t)threads;

    state.jobs = calloc((size_t)num_jobs, sizeof(*state.jobs));
    int status = state.jobs == NULL ? pz_error("out of memory") : pz_ring_run(&tasks, num_jobs, threads);
    for (uint64_t i = 0; state.jobs != NULL && i < num_jobs; i++)
        free(state.jobs[i].in);
    free(state.jobs);
    if (status != 0 && !state.damaged && src->output != NULL) /* any other failure sets too_small */
        src->output->no_memory = !ferror(src->file);
    return status;
}
