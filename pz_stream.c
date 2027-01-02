/* pz_stream.c -- pingz_reader and pingz_writer
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* pz_inflate and pz_deflate read all input and write all output, so they run in a thread of their own. When they
 * need input or have output, they leave a buffer in the exchange and wait. The caller's thread serves these
 * requests while it is in a function of the library. So callbacks never run in another thread, and nothing
 * can be stuck in one when the caller closes the stream.
 */

#include <stdlib.h>
#include <string.h>

#include "pingz.h"
#include "pz.h"
#include "pz_port.h"

#define SMALL_OUTPUT 4096       /* joins the parts of a header and trailer */

typedef struct pz_exchange_s {
    pingz_read_fn read;     /* only one is not NULL */
    pingz_write_fn write;
    void *context;
    pz_callbacks input;     /* each is used by one thread at a time */
    pz_callbacks output;
    int threads;
    int level;
    pz_thread thread;
    pz_mutex mutex;         /* protects everything below, except small */
    pz_cond for_caller;     /* there is a request, or the thread has finished */
    pz_cond for_threads;    /* a request has been served */
    uint8_t *in;            /* where the next in_left bytes of input must go */
    size_t in_left;
    const uint8_t *out;     /* output that has not been taken */
    size_t out_left;
    int in_end;             /* there is no more input */
    int failed;             /* a callback failed, or the stream is being closed */
    int finished;
    int result;             /* if finished */
    size_t small_len;       /* only used by the threads */
    uint8_t small[SMALL_OUTPUT];
} pz_exchange;

struct pingz_reader_s {
    pz_exchange exchange;
};

struct pingz_writer_s {
    pz_exchange exchange;
};

/* ===========================================================================
 * For the threads of the library
 */

static size_t request_input(pz_callbacks *callbacks, void *buf, size_t len) {
    pz_exchange *exchange = callbacks->context;

    pz_mutex_lock(&exchange->mutex);
    exchange->in = buf;
    exchange->in_left = len;
    pz_cond_signal(&exchange->for_caller);
    while (exchange->in_left && !exchange->in_end && !exchange->failed)
        pz_cond_wait(&exchange->for_threads, &exchange->mutex);
    len -= exchange->in_left;
    exchange->in_left = 0;
    callbacks->end = exchange->in_end;
    callbacks->failed = exchange->failed;
    pz_mutex_unlock(&exchange->mutex);
    return len;
}

static size_t offer_output(pz_callbacks *callbacks, const void *data, size_t len) {
    pz_exchange *exchange = callbacks->context;

    pz_mutex_lock(&exchange->mutex);
    exchange->out = data;
    exchange->out_left = len;
    pz_cond_signal(&exchange->for_caller);
    while (exchange->out_left && !exchange->failed)
        pz_cond_wait(&exchange->for_threads, &exchange->mutex);
    len -= exchange->out_left;
    exchange->out_left = 0;
    callbacks->failed = exchange->failed;
    pz_mutex_unlock(&exchange->mutex);
    return len;
}

static int flush_small(pz_exchange *exchange) {
    size_t len = exchange->small_len;
    exchange->small_len = 0;
    return offer_output(&exchange->output, exchange->small, len) == len;
}

static size_t join_output(pz_callbacks *callbacks, const void *data, size_t len) {
    pz_exchange *exchange = callbacks->context;

    if (len > SMALL_OUTPUT - exchange->small_len && !flush_small(exchange))
        return 0;
    if (len > SMALL_OUTPUT)
        return offer_output(callbacks, data, len);
    memcpy(exchange->small + exchange->small_len, data, len);
    exchange->small_len += len;
    return len;
}

static pz_thread_ret PZ_THREAD_CALL stream_thread(void *arg) {
    pz_exchange *exchange = arg;
    pz_stream in = {.callbacks = &exchange->input};
    pz_stream out = {.callbacks = &exchange->output};
    int err = exchange->read != NULL ? pz_decompress_all(in, &exchange->output, exchange->threads)
                                     : pz_compress_all(in, out, exchange->level, exchange->threads);

    if (!err && !flush_small(exchange))
        err = PINGZ_IO_ERROR;
    pz_mutex_lock(&exchange->mutex);
    exchange->finished = 1;
    exchange->result = err;
    pz_cond_signal(&exchange->for_caller);
    pz_mutex_unlock(&exchange->mutex);
    return 0;
}

/* ===========================================================================
 * For the thread of the caller
 */

/* Returns NULL if there is no memory or thread */
static pz_exchange *start(pingz_read_fn read, pingz_write_fn write, void *context, int level, int threads) {
    pz_exchange *exchange = calloc(1, sizeof(*exchange));

    if (exchange == NULL)
        return NULL;
    exchange->read = read;
    exchange->write = write;
    exchange->context = context;
    exchange->input.read = request_input;
    exchange->output.write = read != NULL ? offer_output : join_output;
    exchange->input.context = exchange->output.context = exchange;
    exchange->level = level;
    exchange->threads = threads;
    pz_mutex_init(&exchange->mutex);
    pz_cond_init(&exchange->for_caller);
    pz_cond_init(&exchange->for_threads);
    if (pz_thread_create(&exchange->thread, stream_thread, exchange) == 0)
        return exchange;
    pz_cond_destroy(&exchange->for_threads);
    pz_cond_destroy(&exchange->for_caller);
    pz_mutex_destroy(&exchange->mutex);
    free(exchange);
    return NULL;
}

static void stop(pz_exchange *exchange) {
    if (exchange == NULL)
        return;
    pz_mutex_lock(&exchange->mutex);
    exchange->failed = 1;
    pz_cond_broadcast(&exchange->for_threads);
    pz_mutex_unlock(&exchange->mutex);
    pz_thread_join(exchange->thread);
    pz_cond_destroy(&exchange->for_threads);
    pz_cond_destroy(&exchange->for_caller);
    pz_mutex_destroy(&exchange->mutex);
    free(exchange);
}

int pingz_reader_open(pingz_reader **reader, pingz_read_fn read, void *context, int threads) {
    *reader = (pingz_reader *)start(read, NULL, context, 0, threads);
    return *reader != NULL ? PINGZ_OK : PINGZ_MEMORY_ERROR;
}

/* Call read without the mutex, so that other threads can continue */
static void serve_input(pz_exchange *exchange) {
    uint8_t *in = exchange->in;
    size_t len = exchange->in_left;

    pz_mutex_unlock(&exchange->mutex);
    int64_t got = exchange->read(exchange->context, in, len);
    pz_mutex_lock(&exchange->mutex);
    if (got < 0 || (uint64_t)got > len)
        exchange->failed = 1;
    else {
        exchange->in_end = got == 0;
        exchange->in += got;
        exchange->in_left -= (size_t)got;
    }
    if (exchange->in_left == 0 || exchange->in_end || exchange->failed)
        pz_cond_broadcast(&exchange->for_threads);
}

int64_t pingz_reader_read(pingz_reader *reader, void *buf, size_t len) {
    pz_exchange *exchange = &reader->exchange;
    size_t done = 0;
    int err = PINGZ_OK;

    pz_mutex_lock(&exchange->mutex);
    while (done < len) {
        int wants_input = exchange->in_left && !exchange->in_end && !exchange->failed;
        /* With several threads, first let them read ahead */
        if (wants_input && (exchange->threads != 1 || exchange->out_left == 0))
            serve_input(exchange);
        else if (exchange->out_left && !exchange->failed) {
            size_t count = len - done < exchange->out_left ? len - done : exchange->out_left;
            memcpy((uint8_t *)buf + done, exchange->out, count);
            done += count;
            exchange->out += count;
            exchange->out_left -= count;
            if (exchange->out_left == 0)
                pz_cond_broadcast(&exchange->for_threads);
        } else if (exchange->finished) {
            err = exchange->result;
            break;
        } else
            pz_cond_wait(&exchange->for_caller, &exchange->mutex);
    }
    pz_mutex_unlock(&exchange->mutex);
    return err ? err : (int64_t)done;
}

void pingz_reader_close(pingz_reader *reader) {
    stop((pz_exchange *)reader);
}

int pingz_writer_open(pingz_writer **writer, pingz_write_fn write, void *context, int level, int threads) {
    *writer = (pingz_writer *)start(NULL, write, context, level, threads);
    return *writer != NULL ? PINGZ_OK : PINGZ_MEMORY_ERROR;
}

/* Serve requests until all of data is used, or if it is NULL, until the thread has finished */
static int serve_writer(pz_exchange *exchange, const uint8_t *data, size_t len) {
    int err = PINGZ_OK;

    pz_mutex_lock(&exchange->mutex);
    if (data == NULL) {
        exchange->in_end = 1;
        pz_cond_broadcast(&exchange->for_threads);
    }
    while (data == NULL || len > 0) {
        if (exchange->out_left && !exchange->failed) {
            const uint8_t *out = exchange->out;
            size_t count = exchange->out_left;
            pz_mutex_unlock(&exchange->mutex);
            int64_t written = exchange->write(exchange->context, out, count);
            pz_mutex_lock(&exchange->mutex);
            if (written > 0 && (uint64_t)written <= count) {
                exchange->out += written;
                exchange->out_left -= (size_t)written;
            } else
                exchange->failed = 1;
            pz_cond_broadcast(&exchange->for_threads);
        } else if (exchange->finished) {
            err = data != NULL && !exchange->result ? PINGZ_IO_ERROR : exchange->result; /* data after the end */
            break;
        } else if (exchange->in_left && data != NULL && !exchange->failed) {
            size_t count = len < exchange->in_left ? len : exchange->in_left;
            memcpy(exchange->in, data, count);
            data += count;
            len -= count;
            exchange->in += count;
            exchange->in_left -= count;
            if (exchange->in_left == 0)
                pz_cond_broadcast(&exchange->for_threads);
        } else
            pz_cond_wait(&exchange->for_caller, &exchange->mutex);
    }
    pz_mutex_unlock(&exchange->mutex);
    return err;
}

int pingz_writer_write(pingz_writer *writer, const void *buf, size_t len) {
    return len ? serve_writer(&writer->exchange, buf, len) : PINGZ_OK;
}

int pingz_writer_finish(pingz_writer *writer) {
    return serve_writer(&writer->exchange, NULL, 0);
}

void pingz_writer_close(pingz_writer *writer) {
    stop((pz_exchange *)writer);
}
