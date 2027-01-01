/* pz_ring.h -- ordered queue between one reader, several workers and one writer
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#ifndef PZ_RING_H_
#define PZ_RING_H_

#include <stdio.h>

#include "pz_port.h"

/* Jobs are numbered from 0. At most size of them are in use at once, so the caller can keep job n in
 * element n % size of an array. */
typedef struct pz_ring_s {
    pz_mutex mutex;         /* protects everything below */
    pz_cond can_read;
    pz_cond can_work;
    pz_cond can_write;
    pz_cond can_link;
    char *done;             /* for each element, whether a worker has finished it */
    uint64_t size;
    uint64_t published;     /* number of jobs read, started and released so far */
    uint64_t started;
    uint64_t released;
    uint64_t linked;        /* number of jobs that know what they need from the job before them */
    int finished;           /* no more jobs will be published */
    int failed;
} pz_ring;

/* Returns 0, or -1 if out of memory */
int pz_ring_init(pz_ring *ring, uint64_t size);
void pz_ring_destroy(pz_ring *ring);
/* Stop all threads after an error, or when the remaining jobs are not needed */
void pz_ring_fail(pz_ring *ring);

int pz_ring_has_failed(pz_ring *ring);
/* Return whether the reader has finished */
int pz_ring_is_finished(pz_ring *ring);

/* Reader: wait until a job's element is free. Returns 0 if the ring has failed. */
int pz_ring_wait_free(pz_ring *ring, uint64_t number);
void pz_ring_publish(pz_ring *ring);
void pz_ring_finish(pz_ring *ring);

/* Worker: get the next job. Returns 0 if there are no more. */
int pz_ring_start(pz_ring *ring, uint64_t *number);
void pz_ring_done(pz_ring *ring, uint64_t number);

/* Pass data from each job to the next, in order. pz_ring_wait_link returns 0 if the data for a job is not
 * there: with wait, only if the ring has failed. */
void pz_ring_link(pz_ring *ring);
int pz_ring_wait_link(pz_ring *ring, uint64_t number, int wait);

/* Writer: wait for the next job in order. Returns 0 if there are no more. */
int pz_ring_wait_done(pz_ring *ring, uint64_t *number);
void pz_ring_release(pz_ring *ring);

/* What the threads of pz_ring_run do. All functions get state, and report their own errors. */
typedef struct pz_tasks_s {
    pz_ring *ring;          /* not initialized */
    void *state;
    FILE *fin;              /* what read waits for, or NULL */
    /* Returns 1, 0 if there are no more jobs, or -1 after an error. Element number + 1 is free too. */
    int (*read)(void *state, uint64_t number);
    pz_thread_ret (PZ_THREAD_CALL *work)(void *state); /* loops over pz_ring_start and pz_ring_done */
    int (*write)(void *state, uint64_t number); /* returns 0, or -1 after an error */
} pz_tasks;

/* Read on the calling thread, work on up to max_workers threads, and write on another. Returns 0, or -1 after
 * an error. */
int pz_ring_run(pz_tasks *tasks, uint64_t size, int32_t max_workers);

#endif /* PZ_RING_H_ */
