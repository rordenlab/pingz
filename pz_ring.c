/* pz_ring.c -- ordered queue between one reader, several workers and one writer
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdlib.h>
#include <string.h>

#include "pz_ring.h"

int pz_ring_init(pz_ring *ring, uint64_t size) {
    memset(ring, 0, sizeof(*ring));
    ring->size = size;
    ring->done = calloc((size_t)size, 1);
    if (ring->done == NULL)
        return -1;
    pz_mutex_init(&ring->mutex);
    pz_cond_init(&ring->can_read);
    pz_cond_init(&ring->can_work);
    pz_cond_init(&ring->can_write);
    pz_cond_init(&ring->can_link);
    return 0;
}

void pz_ring_destroy(pz_ring *ring) {
    pz_cond_destroy(&ring->can_link);
    pz_cond_destroy(&ring->can_write);
    pz_cond_destroy(&ring->can_work);
    pz_cond_destroy(&ring->can_read);
    pz_mutex_destroy(&ring->mutex);
    free(ring->done);
}

void pz_ring_fail(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->failed = 1;
    pz_cond_broadcast(&ring->can_link);
    pz_cond_broadcast(&ring->can_read);
    pz_cond_broadcast(&ring->can_work);
    pz_cond_broadcast(&ring->can_write);
    pz_mutex_unlock(&ring->mutex);
}

static int get_flag(pz_ring *ring, const int *flag) {
    pz_mutex_lock(&ring->mutex);
    int value = *flag;
    pz_mutex_unlock(&ring->mutex);
    return value;
}

int pz_ring_has_failed(pz_ring *ring) {
    return get_flag(ring, &ring->failed);
}

int pz_ring_is_finished(pz_ring *ring) {
    return get_flag(ring, &ring->finished);
}

int pz_ring_wait_free(pz_ring *ring, uint64_t number) {
    pz_mutex_lock(&ring->mutex);
    while (number - ring->released >= ring->size && !ring->failed)
        pz_cond_wait(&ring->can_read, &ring->mutex);
    int ready = !ring->failed;
    pz_mutex_unlock(&ring->mutex);
    return ready;
}

void pz_ring_publish(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->published++;
    pz_cond_signal(&ring->can_work);
    pz_mutex_unlock(&ring->mutex);
}

void pz_ring_finish(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->finished = 1;
    pz_cond_broadcast(&ring->can_work);
    pz_cond_broadcast(&ring->can_write);
    pz_mutex_unlock(&ring->mutex);
}

int pz_ring_start(pz_ring *ring, uint64_t *number) {
    pz_mutex_lock(&ring->mutex);
    while (ring->started == ring->published && !ring->finished && !ring->failed)
        pz_cond_wait(&ring->can_work, &ring->mutex);
    int ready = ring->started != ring->published && !ring->failed;
    if (ready)
        *number = ring->started++;
    pz_mutex_unlock(&ring->mutex);
    return ready;
}

void pz_ring_done(pz_ring *ring, uint64_t number) {
    pz_mutex_lock(&ring->mutex);
    ring->done[number % ring->size] = 1;
    if (number == ring->released)
        pz_cond_signal(&ring->can_write);
    pz_mutex_unlock(&ring->mutex);
}

void pz_ring_link(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->linked++;
    pz_cond_broadcast(&ring->can_link);
    pz_mutex_unlock(&ring->mutex);
}

int pz_ring_wait_link(pz_ring *ring, uint64_t number, int wait) {
    pz_mutex_lock(&ring->mutex);
    while (wait && ring->linked <= number && !ring->failed)
        pz_cond_wait(&ring->can_link, &ring->mutex);
    int ready = ring->linked > number && !ring->failed;
    pz_mutex_unlock(&ring->mutex);
    return ready;
}

int pz_ring_wait_done(pz_ring *ring, uint64_t *number) {
    pz_mutex_lock(&ring->mutex);
    *number = ring->released;
    char *done = &ring->done[*number % ring->size];
    while (!*done && !ring->failed && !(ring->finished && *number == ring->published))
        pz_cond_wait(&ring->can_write, &ring->mutex);
    int ready = *done && !ring->failed;
    pz_mutex_unlock(&ring->mutex);
    return ready;
}

void pz_ring_release(pz_ring *ring) {
    pz_mutex_lock(&ring->mutex);
    ring->done[ring->released % ring->size] = 0;
    ring->released++;
    pz_cond_signal(&ring->can_read);
    pz_mutex_unlock(&ring->mutex);
}
