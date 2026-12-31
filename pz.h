/* pz.h -- shared declarations for pingz
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#ifndef PZ_H_
#define PZ_H_

#include <stddef.h>
#include <stdint.h>
#include <stdio.h>

#define PZ_BUF_SIZE (256 * 1024)
#define PZ_WINDOW_SIZE 32768
#define PZ_MIN_BLOCK PZ_WINDOW_SIZE
#define PZ_MAX_BLOCK (1024 * 1024 * 1024)
#define PZ_MAX_THREADS 1024

typedef struct pz_header_s {
    const char *name;       /* NULL if absent */
    const char *comment;    /* NULL if absent */
    uint32_t mtime;         /* 0 if unknown */
    uint32_t first_block;   /* uncompressed block lengths, 0 if not described. Only block_size is read. */
    uint32_t block_size;
    size_t size;            /* bytes used by the header itself */
} pz_header;

/* Where each block starts. The offsets are pairs: in the compressed file, and in the original data. */
typedef struct pz_index_s {
    uint64_t *offsets;
    size_t num_blocks;
    size_t max_blocks;
    uint32_t block_size;
    uint64_t compressed_size;
    uint64_t original_size;
} pz_index;

typedef struct pz_options_s {
    int32_t level;
    int32_t strategy;
    int32_t threads;
    uint32_t block_size;    /* uncompressed bytes per block */
    int independent;        /* blocks can be decompressed alone */
    int fit_images;         /* adjust the block size to volumes or slices if the input is NIfTI */
    int rsyncable;          /* the input's content decides where blocks end */
    pz_header header;       /* name, comment and mtime to store */
    pz_index *index;        /* filled in if not NULL. The caller frees the offsets. */
} pz_options;

/* A file being decompressed, with the part that has been read but not used */
typedef struct pz_source_s {
    FILE *file;
    uint8_t *buf;           /* at least PZ_BUF_SIZE bytes */
    uint8_t *next;
    size_t avail;
    uint64_t total;         /* bytes read from file */
    int no_marker;          /* the buffer has been searched for markers, see pz_inflate.c */
    struct pz_inflater_s *inflater; /* if not NULL, its threads read the file */
} pz_source;

typedef struct pz_totals_s {
    uint64_t in;            /* deflate data, without headers and trailers */
    uint64_t out;
    uint32_t crc;
} pz_totals;

extern const char *pz_input_name;   /* shown in messages, may be NULL */
extern int pz_verbosity;            /* 0 for -q, 1 by default, 2 for -v */

/* Print a message to stderr. Always returns -1, so callers can return it. */
int pz_error(const char *format, ...);

/* Write or read a little-endian number of up to 8 or 4 bytes */
void pz_put_le(FILE *fout, uint64_t value, int bytes);
uint32_t pz_get_le(const uint8_t *src, int bytes);
/* Write a .gzidx file, as read by indexed_gzip and rapidgzip. The caller checks ferror. */
void pz_write_index(FILE *fout, const pz_index *index);
/* Write a gzip header and return its length. The block lengths are only stored if they are not 0. The
 * caller checks ferror. */
size_t pz_write_header(FILE *fout, const pz_header *header, int32_t level);
/* Parse a gzip header. Strings point into buf. Returns 0, or -1 if it is damaged or longer than len. */
int pz_read_header(const uint8_t *buf, size_t len, pz_header *header);

/* If data is the start of a NIfTI file, set first_block to the size of its header, change block_size to
 * the size of a whole number of volumes or slices. */
#define PZ_NIFTI_SIZE 540
void pz_fit_nifti(const uint8_t *data, size_t len, uint32_t *first_block, uint32_t *block_size);

/* Compress fin to fout as one gzip member. Returns 0, or -1 after reporting an error.
 * The caller flushes and closes fout. */
int pz_deflate(FILE *fin, FILE *fout, const pz_options *opts);

/* Read until at least need bytes are available, or the file ends. need is at most PZ_BUF_SIZE / 2.
 * Returns 0, or -1 after an error. */
int pz_fill(pz_source *src, size_t need);
/* Decompress all gzip members to fout, or only check them if fout is NULL. With pass_through, data that
 * is not compressed is copied. Returns as pz_deflate, or 1 after a warning. */
int pz_inflate(pz_source *src, FILE *fout, int32_t threads, int pass_through, pz_totals *totals);

typedef struct pz_settings_s {
    pz_options deflate;
    int decompress;
    int test;
    int list;
    int to_stdout;
    int force;
    int keep;
    int recurse;
    int index;              /* also write a .gzidx file when compressing */
    const char *index_name; /* NULL to use the name of the input */
    int sync;               /* flush output to the storage device */
    int store;              /* PZ_NAME and PZ_TIME to save in the header when compressing */
    int restore;            /* PZ_NAME and PZ_TIME to use from the header when decompressing */
    const char *suffix;
} pz_settings;

#define PZ_NAME 1
#define PZ_TIME 2

/* Process a file or directory, or stdin if path is NULL. Returns 0, or 1 if anything was reported. */
int pz_process(const char *path, const pz_settings *settings);
/* Remove an unfinished output file. Safe to call from a signal handler. */
void pz_remove_partial(void);
/* After an error, exit if fin is stdin. A thread that waits for data from a pipe cannot be stopped. */
void pz_exit_if_stdin(FILE *fin);
/* Return the part of path after the last separator */
const char *pz_base_name(const char *path);

#endif /* PZ_H_ */
