/* pz_lzw.c -- decompress the LZW (.Z) format of Unix compress
 * Copyright (C) 2007-2023 Mark Adler
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 *
 * Altered version of unlzw() in pigz 2.8.
 */

#include <stdlib.h>
#include <string.h>

#include "pz.h"

#define CLEAR 256
#define MAX_BITS 16

typedef struct lzw_state_s {
    uint16_t prefix[1 << MAX_BITS]; /* each code is the string of an earlier code and one more byte */
    uint8_t suffix[1 << MAX_BITS];
    uint8_t match[1 << MAX_BITS];   /* a string, filled from its end */
    uint8_t out[PZ_BUF_SIZE];
} lzw_state;

static int decode(pz_source *src, FILE *fout, lzw_state *state, uint32_t max_bits, int has_clear, pz_totals *totals) {
    uint32_t bits = 9;
    uint32_t end = has_clear ? 255 : 254; /* last code in the table. The first code adds one that is not used. */
    uint32_t previous = 0;
    uint8_t final = 0;      /* first byte of the previous string */
    size_t out_len = 0;

    for (;;) {
        /* Codes come in groups of 8. The rest of a group is unused if the number of bits changes. */
        uint8_t group[MAX_BITS + 2] = {0};
        if (pz_fill(src, bits))
            return -1;
        uint32_t group_len = src->avail < bits ? (uint32_t)src->avail : bits;
        if (group_len == 0)
            break;
        memcpy(group, src->next, group_len);
        src->next += group_len;
        src->avail -= group_len;
        totals->in += group_len;

        uint32_t used = 0;
        uint32_t next_bits = bits;
        while (next_bits == bits && used + bits <= 8 * group_len) {
            const uint8_t *at = group + used / 8;
            uint32_t mask = (1u << bits) - 1;
            uint32_t code = (at[0] | (uint32_t)at[1] << 8 | (uint32_t)at[2] << 16) >> used % 8 & mask;
            used += bits;
            if (code == CLEAR && has_clear) {
                end = 255;
                next_bits = 9;
                break;
            }
            uint8_t *match = state->match + sizeof(state->match);
            uint32_t link = code;
            if (code > 255 && code > end) {
                /* The code that is about to be added: the previous string and its own first byte */
                if (code != end + 1)
                    return pz_error("corrupt: invalid code");
                *--match = final;
                link = previous;
            }
            for (; link > 255; link = state->prefix[link])
                *--match = state->suffix[link];
            *--match = final = (uint8_t)link;
            if (end < mask) {
                end++;
                state->prefix[end] = (uint16_t)previous;
                state->suffix[end] = final;
            }
            previous = code;

            size_t len = (size_t)(state->match + sizeof(state->match) - match);
            if (len > sizeof(state->out) - out_len) {
                if (fout != NULL && fwrite(state->out, 1, out_len, fout) != out_len)
                    return pz_error("write error");
                out_len = 0;
            }
            memcpy(state->out + out_len, match, len);
            out_len += len;
            totals->out += len;
            if (end >= mask && bits < max_bits)
                next_bits = bits + 1;
        }
        if (group_len < bits && 8 * group_len - used >= 8)
            return pz_error("corrupt: unexpected end of file");
        bits = next_bits;
    }
    if (fout != NULL && fwrite(state->out, 1, out_len, fout) != out_len)
        return pz_error("write error");
    return 0;
}

int pz_unlzw(pz_source *src, FILE *fout, pz_totals *totals) {
    uint32_t flags = src->next[2];
    uint32_t max_bits = flags & 0x1f;

    memset(totals, 0, sizeof(*totals));
    if ((flags & 0x60) || max_bits < 9 || max_bits > MAX_BITS)
        return pz_error("corrupt: damaged header");
    src->next += 3;
    src->avail -= 3;
    lzw_state *state = malloc(sizeof(*state));
    if (state == NULL)
        return pz_error("out of memory");
    /* compress uses 10 bits if 9 are asked for */
    int status = decode(src, fout, state, max_bits == 9 ? 10 : max_bits, (flags & 0x80) != 0, totals);
    free(state);
    return status;
}
