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
#define PZ_MARKER_SIZE 9        /* of the marker between independent blocks */
#define PZ_BGZF_SIZE 65536      /* the largest BGZF member, and the most data in it */
#define PZ_BGZF_BLOCK 65280     /* data per member, as in bgzip: even a stored block then fits */

#define PZ_ZIP_LOCAL 0x04034b50
#define PZ_ZIP_CENTRAL 0x02014b50
#define PZ_ZIP_DESCRIPTOR 0x08074b50

struct zng_stream_s;

typedef struct pz_totals_s {
    uint64_t in;            /* compressed data, without headers and trailers */
    uint64_t out;
    uint32_t check;         /* CRC-32, or Adler-32 for zlib */
} pz_totals;

typedef enum { PZ_GZIP, PZ_ZIP, PZ_ZLIB, PZ_LZW } pz_format;

typedef struct pz_header_s {
    const char *name;       /* NULL if absent. Not terminated after reading a zip header. */
    size_t name_len;        /* only set by reading */
    const char *comment;    /* NULL if absent */
    size_t size;            /* bytes used by the header itself */
    uint32_t mtime;         /* 0 if unknown */
    uint32_t first_block;   /* uncompressed block lengths, 0 if not described */
    uint32_t block_size;
    uint32_t member_size;   /* if an extra field has it, or 0. Only set by reading. */
    pz_format format;
    int method;             /* only set by reading: 8 is deflate, 256 is encrypted or above 255 */
    /* Only set by reading a zip header */
    int zip64;              /* lengths after the data have 8 bytes */
    int has_descriptor;     /* the check value and lengths follow the data, and are not in the header */
    pz_totals stored;       /* the lengths are modulo 2^32 */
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
    int bgzf;               /* write BGZF. block_size must be a multiple of PZ_BGZF_BLOCK. */
    int rsyncable;          /* the input's content decides where blocks end */
    pz_header header;       /* name, comment and mtime to store */
    pz_index *index;        /* filled in if not NULL. The caller frees the offsets. */
    pz_totals *totals;      /* filled in if not NULL */
} pz_options;

/* Input and output of the library. The functions return as fread and fwrite. read sets end and failed, and write
 * sets failed or no_memory. */
typedef struct pz_callbacks_s {
    size_t (*read)(struct pz_callbacks_s *callbacks, void *buf, size_t len);
    size_t (*write)(struct pz_callbacks_s *callbacks, const void *data, size_t len);
    void *context;
    int end;
    int failed;
    int no_memory;          /* also set by pz_inflate */
} pz_callbacks;

/* Uses callbacks if file is NULL */
typedef struct pz_stream_s {
    FILE *file;
    pz_callbacks *callbacks;
} pz_stream;

/* A file being decompressed, with the part that has been read but not used */
typedef struct pz_source_s {
    pz_stream in;
    pz_callbacks *output;   /* if not NULL, gets what pz_inflate decompresses, and no_memory */
    uint8_t *buf;
    size_t size;            /* of buf, at least PZ_BUF_SIZE */
    uint8_t *next;
    size_t avail;
    uint64_t total;         /* bytes read */
    pz_format format;       /* of the current member */
    int no_marker;          /* threads are of no use for what is in the buffer, see pz_inflate.c */
    int sized;              /* the header of the last member had its size */
    enum { PZ_NOTHING, PZ_ZEROS, PZ_JUNK, PZ_BYTE } trailing; /* what pz_inflate ignored after the last member */
    struct pz_inflater_s *inflater; /* if not NULL, its threads read the file */
} pz_source;

extern const char *pz_input_name;   /* shown in messages, may be NULL */
extern int pz_verbosity;            /* 0 for -q, 1 by default, 2 for -v */
extern const int pz_like_gzip;      /* behave like gzip, and not pigz */

/* Print a message to stderr. Always returns -1, so callers can return it. */
int pz_error(const char *format, ...);

/* The same, but -q always hides it. Returns 2: as after pz_inflate, a warning, and the input must be kept. */
#define pz_warn(...) (pz_verbosity > 0 ? pz_error(__VA_ARGS__) : 0, 2)

/* As fread, feof, ferror and fwrite */
size_t pz_read(pz_stream in, void *buf, size_t len);
int pz_at_end(pz_stream in);
int pz_has_failed(pz_stream stream);
size_t pz_write(pz_stream out, const void *data, size_t len);
/* Write or read a little-endian number of up to 8 or 4 bytes */
void pz_put_le(pz_stream out, uint64_t value, int bytes);
uint32_t pz_get_le(const uint8_t *src, int bytes);
/* Return whether data after the last member is not just padding with zeros */
int pz_has_data(const uint8_t *data, size_t len);
/* Return the end of the first marker, or NULL */
const uint8_t *pz_find_marker(const uint8_t *data, size_t len);
/* Enlarge a buffer to at least need bytes, and at most max_size if that is enough. Returns 0, or -1 if out of
 * memory. */
int pz_grow(uint8_t **buf, size_t *size, size_t need, size_t max_size);
/* Returns 0, or -1 if out of memory */
int pz_add_to_index(pz_index *index, uint64_t compressed, uint64_t original);
/* Write a .gzidx file, as read by indexed_gzip and rapidgzip. The caller checks ferror. */
void pz_write_index(pz_stream out, const pz_index *index);
/* Write a .gzi file, as read by bgzip and samtools */
void pz_write_gzi(pz_stream out, const pz_index *index);
/* The checksum of data, or of two parts of which the second has the given length. That of no data is 1 for
 * zlib, and otherwise 0. */
uint32_t pz_checksum(pz_format format, const uint8_t *data, size_t len);
uint32_t pz_checksum_combine(pz_format format, uint32_t first, uint32_t second, uint64_t second_len);
/* Read the checksum stored after the data */
uint32_t pz_get_check(pz_format format, const uint8_t *src);
/* Write a gzip, zip or zlib header and return its length. A zip header needs a name. The block lengths are only
 * stored in gzip, if they are not 0. The caller checks ferror. */
size_t pz_write_header(pz_stream out, const pz_header *header, int32_t level);
/* Write what follows the compressed data */
void pz_write_trailer(pz_stream out, const pz_header *header, size_t header_size, const pz_totals *totals);
/* Parse the header of any format. Strings point into buf. Returns 0, or -1 if it is damaged or longer than len. */
int pz_read_header(const uint8_t *buf, size_t len, pz_header *header);

/* If data is the start of a NIfTI file, set first_block to the size of its header, and block_size to
 * the size of a whole number of volumes or slices. */
#define PZ_NIFTI_SIZE 540
void pz_fit_nifti(const uint8_t *data, size_t len, uint32_t *first_block, uint32_t *block_size);

/* Compress in to out as one gzip member, zip file or zlib stream. Returns 0, or -1 after reporting an error.
 * The caller flushes and closes out. */
int pz_deflate(pz_stream in, pz_stream out, const pz_options *opts);

/* Read until at least need bytes are available, or the file ends. Enlarges the buffer if need is over half of
 * it. Returns 0, or -1 after an error. */
int pz_fill(pz_source *src, size_t need);
/* Decompress all gzip members, or the first zip entry or zlib stream, to fout, or only check them if fout is
 * NULL. With pass_through, data that is not compressed is copied. Returns as pz_deflate, or 2 after a warning
 * if a zip or zlib file has more data, so that it must be kept. */
int pz_inflate(pz_source *src, FILE *fout, int32_t threads, int pass_through, pz_totals *totals);
/* Write decompressed data with the given checksum to fout and src->output, if they are not NULL. Returns 0,
 * or -1 after an error. */
int pz_write_output(const pz_source *src, pz_totals *totals, FILE *fout, const uint8_t *data, size_t len,
                    uint32_t check);
/* Decompress BGZF, MiGz, mgzip and pgzip members with threads, up to the first whose size is wrong or too large,
 * and add to totals. Returns 0, or -1 after an error. */
int pz_inflate_sized(pz_source *src, FILE *fout, int32_t threads, pz_totals *totals);
/* Compress data to BGZF members, using a raw deflate stream. out needs PZ_BGZF_SIZE bytes for each. Returns
 * their size. */
size_t pz_deflate_bgzf(struct zng_stream_s *strm, const uint8_t *in, size_t len, uint8_t *out);
void pz_write_bgzf_end(pz_stream out);
/* Decompress a .Z file, whose header has been found but not checked. Returns as pz_deflate. */
int pz_unlzw(pz_source *src, FILE *fout, pz_totals *totals);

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
    const char *alias;      /* name in a zip file if there is no other */
} pz_settings;

#define PZ_NAME 1
#define PZ_TIME 2

/* Process a file or directory, or stdin if path is NULL. Returns 0, a negative number after an error, or a
 * positive one after a warning, so that results can be combined with |. */
int pz_process(const char *path, const pz_settings *settings);
/* Print the last line of a listing in the format of gzip */
void pz_list_totals(void);
/* Remove an unfinished output file. Safe to call from a signal handler. */
void pz_remove_partial(void);
/* After an error, exit if fin is stdin. A thread that waits for data from a pipe cannot be stopped. */
void pz_exit_if_stdin(FILE *fin);
/* Return the part of path after the last separator */
const char *pz_base_name(const char *path);

/* For the library: compress to one gzip member as pingz -n does, or decompress a gzip file.
 * Return PINGZ_OK or an error. */
int pz_compress_all(pz_stream in, pz_stream out, int level, int threads);
int pz_decompress_all(pz_stream in, pz_callbacks *output, int threads);

#endif /* PZ_H_ */
