/* nifti.c -- check the block layout of NIfTI images, and the search for markers
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdio.h>
#include <string.h>

#include "pz.h"

#define MIB (1024 * 1024)

static int failures;

static void put(uint8_t *dest, uint64_t value, int bytes, int big_endian) {
    for (int i = 0; i < bytes; i++)
        dest[big_endian ? bytes - 1 - i : i] = (uint8_t)(value >> (8 * i));
}

/* Check both versions and byte orders. An expected block of 0 means that the image must be refused. */
static void check(const char *name, int bits, double offset, const int64_t dims[8], uint32_t expected_block) {
    for (int version = 1; version <= 2; version++) {
        for (int big_endian = 0; big_endian <= 1; big_endian++) {
            uint8_t data[PZ_NIFTI_SIZE] = {0};
            uint32_t first_block = 0;
            uint32_t block_size = MIB;
            if (version == 1) {
                float float_offset = (float)offset;
                uint32_t offset_bits;
                memcpy(&offset_bits, &float_offset, 4);
                put(data, 348, 4, big_endian);
                put(data + 72, (uint64_t)bits, 2, big_endian);
                put(data + 108, offset_bits, 4, big_endian);
                memcpy(data + 344, "n+1", 4);
            } else {
                put(data, 540, 4, big_endian);
                memcpy(data + 4, "n+2\0\r\n\032\n", 8);
                put(data + 14, (uint64_t)bits, 2, big_endian);
                put(data + 168, (uint64_t)(int64_t)offset, 8, big_endian);
            }
            for (int i = 0; i < 8; i++)
                put(data + (version == 1 ? 40 + 2 * i : 16 + 8 * i), (uint64_t)dims[i], version == 1 ? 2 : 8, big_endian);
            pz_fit_nifti(data, sizeof(data), &first_block, &block_size);
            if (first_block != (expected_block ? offset : 0) || block_size != (expected_block ? expected_block : MIB)) {
                fprintf(stderr, "%s, NIfTI-%d, big endian %d: first block %u, others %u\n", name, version,
                        big_endian, (unsigned)first_block, (unsigned)block_size);
                failures++;
            }
        }
    }
}

/* A missed marker would only make decompression slower */
static void check_markers(void) {
    uint8_t data[400];

    for (size_t start = 0; start + PZ_MARKER_SIZE <= sizeof(data); start++) {
        memset(data, 0xff, sizeof(data));
        memcpy(data + start, "\0\0\377\377\0\0\0\377\377", PZ_MARKER_SIZE);
        if (pz_find_marker(data, sizeof(data)) != data + start + PZ_MARKER_SIZE ||
            pz_find_marker(data, start + PZ_MARKER_SIZE - 1) != NULL) {
            fprintf(stderr, "marker at %u\n", (unsigned)start);
            failures++;
        }
    }
}

int main(void) {
    const int64_t fmri[8] = {4, 64, 64, 36, 200, 0, 0, 0};
    const int64_t large_volumes[8] = {4, 90, 104, 72, 400, 1, 1, 1};
    const int64_t anatomical[8] = {3, 256, 256, 176, 0, 0, 0, 0};
    const int64_t small[8] = {3, 64, 64, 36, 1, 1, 1, 1};
    const int64_t huge_slices[8] = {3, 8000, 8000, 10, 1, 1, 1, 1};
    const int64_t negative[8] = {4, 256, -256, 176, 4, 1, 1, 1};
    const int64_t too_many[8] = {8, 256, 256, 176, 4, 1, 1, 1};
    const int64_t overflow[8] = {7, 32767, 32767, 32767, 32767, 32767, 32767, 32767};

    check("4 volumes per block", 16, 352, fmri, 4 * 64 * 64 * 36 * 2);
    check("1 volume per block", 16, 1024, large_volumes, 90 * 104 * 72 * 2);
    check("8 slices per block", 16, 352, anatomical, 8 * 256 * 256 * 2);
    check("less than a block", 16, 352, small, 0);
    check("huge slices", 16, 352, huge_slices, 0);
    check("negative dimension", 16, 352, negative, 0);
    check("too many dimensions", 16, 352, too_many, 0);
    check("size overflow", 16, 352, overflow, 0);
    check("bitmap", 1, 352, fmri, 0);
    check("data inside the header", 16, 100, fmri, 0);
    check("data beyond the first block", 16, 1200000, fmri, 0);
    check_markers();
    return failures != 0;
}
