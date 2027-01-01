/* pz_wasm.c -- decompress any gzip file from any point between two deflate blocks, for web pages
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

/* The caller copies compressed data to pz_input, and calls pz_inflate until all of it is used. At a boundary
 * between blocks it can keep a point: the offset of the next input, pz_bits, and the data from pz_window.
 * pz_start continues from such a point. These are also the points of a .gzidx file. */

#include <emscripten.h>
#include <zlib-ng.h>

#define BUFFER_SIZE 65536
#define WINDOW_SIZE 32768
#define TRAILER_SIZE 8
#define GZIP_WBITS (MAX_WBITS + 16)

static zng_stream stream;
static uint8_t input[BUFFER_SIZE], output[BUFFER_SIZE], window[WINDOW_SIZE];
static int raw;       /* started within a gzip member, so zlib-ng does not read its trailer */
static uint32_t skip; /* bytes left of such a trailer */
static uint32_t used;
static int bits;

EMSCRIPTEN_KEEPALIVE uint8_t *pz_input(void) { return input; }
EMSCRIPTEN_KEEPALIVE uint8_t *pz_output(void) { return output; }
EMSCRIPTEN_KEEPALIVE uint8_t *pz_window_buffer(void) { return window; }
/* Of the input and output */
EMSCRIPTEN_KEEPALIVE uint32_t pz_buffer_size(void) { return BUFFER_SIZE; }
/* Input used by the last pz_inflate */
EMSCRIPTEN_KEEPALIVE uint32_t pz_used(void) { return used; }
/* Bits of the last byte used that belong to the next block, or -1 if not between blocks */
EMSCRIPTEN_KEEPALIVE int pz_bits(void) { return bits; }

/* Start at a point, with its window of window_len bytes at the end of pz_window_buffer, or if point_bits is
 * negative at a gzip header. last_byte is the one before the point. Returns 0 or an error of zlib-ng. */
EMSCRIPTEN_KEEPALIVE int pz_start(int point_bits, int last_byte, uint32_t window_len) {
    raw = point_bits >= 0;
    skip = 0;
    bits = -1;
    int wbits = raw ? -MAX_WBITS : GZIP_WBITS;
    int err = stream.state ? zng_inflateReset2(&stream, wbits) : zng_inflateInit2(&stream, wbits);
    if (!err && point_bits > 0)
        err = zng_inflatePrime(&stream, point_bits, last_byte >> (8 - point_bits));
    if (!err && window_len)
        err = zng_inflateSetDictionary(&stream, window + WINDOW_SIZE - window_len, window_len);
    return err;
}

/* Decompress len bytes of input to at most room bytes of output. Stops early between blocks. Returns the length of
 * the output, or -1 if the data is damaged or not gzip. */
EMSCRIPTEN_KEEPALIVE int pz_inflate(uint32_t len, uint32_t room) {
    used = skip < len ? skip : len;
    skip -= used;
    bits = -1;
    if (used == len)
        return 0;
    stream.next_in = input + used;
    stream.avail_in = len - used;
    stream.next_out = output;
    stream.avail_out = room;
    int err = zng_inflate(&stream, Z_BLOCK);
    used = len - stream.avail_in;
    if (err == Z_STREAM_END) {
        skip = raw ? TRAILER_SIZE : 0;
        raw = 0;
        if (zng_inflateReset2(&stream, GZIP_WBITS))
            return -1;
    } else if (err != Z_OK && err != Z_BUF_ERROR) {
        return -1;
    } else if ((stream.data_type & 192) == 128) { /* 64: after the last block */
        bits = stream.data_type & 7;
    }
    return (int)(room - stream.avail_out);
}

/* Copy the data that the next block can refer to, to pz_window_buffer. Returns its length. */
EMSCRIPTEN_KEEPALIVE uint32_t pz_window(void) {
    uint32_t len = 0;
    zng_inflateGetDictionary(&stream, window, &len);
    return len;
}
