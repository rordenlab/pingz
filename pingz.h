/* pingz.h -- read and write gzip files and streams, or parts of them, with several threads
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#ifndef PINGZ_H_
#define PINGZ_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __GNUC__
#  define PINGZ_API __attribute__((visibility("default")))
#else
#  define PINGZ_API
#endif

#ifdef __cplusplus
extern "C" {
#endif

#define PINGZ_OK 0
#define PINGZ_IO_ERROR (-1)     /* if the file could not be opened, see errno. Also if a callback failed. */
#define PINGZ_DATA_ERROR (-2)   /* damaged, or not gzip */
#define PINGZ_MEMORY_ERROR (-3)
#define PINGZ_SIZE_ERROR (-4)   /* more data than max_len */

/* Decompress a whole gzip file to memory in one pass, and verify its checksum. Sets data, to be released with
 * pingz_free, and its length. If there is more than max_len, fails without using a larger buffer than
 * that; 0 is no limit. Threads need memory too: a few MiB each, or up to about 25 in files without independent
 * blocks, and 16 in MiGz, mgzip and pgzip files with blocks up to 4 MiB. With threads 0, use available
 * processors. Files with independent blocks, and BGZF, MiGz, mgzip and pgzip files, use several threads, and
 * almost all others if there are at least 3. Joined gzip files are read as one; other data after them is ignored
 * in most cases. Returns PINGZ_OK or an error. */
PINGZ_API int pingz_read_file(const char *path, void **data, size_t *len, size_t max_len, int threads);
PINGZ_API void pingz_free(void *data);

/* To read parts of a file */
typedef struct pingz_file_s pingz_file;

/* Open a gzip file. threads is as above. Returns PINGZ_OK, or an error after setting file to NULL. */
PINGZ_API int pingz_open(pingz_file **file, const char *path, int threads);
/* Read len bytes of the original data, starting at offset. Returns the number of bytes read, which is only
 * less at the end of the data, or an error. Several threads may call this for the same file.
 *
 * In files from pingz with independent blocks, and BGZF, MiGz, mgzip and pgzip files with blocks up to 4 MiB,
 * this only decompresses the blocks it needs. The first call for data after the first block finds the blocks:
 * from the size that each stores, or else with the index that pingz --index wrote to <path>idx, or else by
 * reading the whole compressed file.
 * Files from pingz -R need that index, as their header does not describe the blocks. Each call decompresses
 * again, so read large parts.
 *
 * Any other file is decompressed in order by one thread. That keeps a point to continue from about every 4 MiB,
 * which takes up to 32 MiB of memory, so only the first read of a part of the file is slow.
 *
 * This does not reliably find damage, as checksums are not always verified. A wrong size of a block can even move
 * the data after it. To be sure, use pingz_read_file or pingz_reader. */
PINGZ_API int64_t pingz_read_at(pingz_file *file, void *buf, size_t len, uint64_t offset);
PINGZ_API void pingz_close(pingz_file *file);

/* Write header, followed by data, to a gzip file, as the command pingz -n would. Replaces an existing file.
 * Blocks in NIfTI images hold whole volumes or slices. Cannot write BGZF. The level is 0 to 9. After an
 * error, the file is removed. */
PINGZ_API int pingz_write_file(const char *path, const void *header, size_t header_len, const void *data,
                               size_t len, int level, int threads);

/* To read or write a stream, such as a pipe, a network connection or an object of another language.
 *
 * These functions are only called while the program is in a function for that stream, by the same thread, even
 * if other threads compress. They must return, and not use the stream themselves. Only one thread at a time may
 * use a stream. They return the number of bytes, or a negative number after an error. Reading can return less
 * than len, and 0 only at the end. Writing can also take less than len, but 0 is an error. */
typedef int64_t (*pingz_read_fn)(void *context, void *buf, size_t len);
typedef int64_t (*pingz_write_fn)(void *context, const void *buf, size_t len);

/* Decompress a gzip stream in order. Returns as pingz_open, but reads nothing yet, so the first pingz_reader_read
 * returns the error if the data is not gzip. threads and memory are as for pingz_read_file. With threads 1, one
 * other thread works while the program waits. context is passed to read. This reads ahead, also past the end of
 * the gzip data, so it does not suit a conversation that waits for an answer. */
typedef struct pingz_reader_s pingz_reader;
PINGZ_API int pingz_reader_open(pingz_reader **reader, pingz_read_fn read, void *context, int threads);
/* Returns len, or an error. Less than len, or 0, means that the data ended and all checksums were right, so read
 * until then. len must not be 0. */
PINGZ_API int64_t pingz_reader_read(pingz_reader *reader, void *buf, size_t len);
/* Can be used at any time. Does not call read. */
PINGZ_API void pingz_reader_close(pingz_reader *reader);

/* Compress to a gzip stream. The result is the same as from pingz_write_file, however the data is divided.
 * Returns as pingz_open. level and threads are as for pingz_write_file. */
typedef struct pingz_writer_s pingz_writer;
PINGZ_API int pingz_writer_open(pingz_writer **writer, pingz_write_fn write, void *context, int level, int threads);
/* An error can be that of earlier data */
PINGZ_API int pingz_writer_write(pingz_writer *writer, const void *buf, size_t len);
/* Write everything that is left. The stream is only complete if this returns PINGZ_OK. Writing more after this is an
 * error. */
PINGZ_API int pingz_writer_finish(pingz_writer *writer);
/* Can be used at any time. Does not call write, so without pingz_writer_finish the stream is incomplete. */
PINGZ_API void pingz_writer_close(pingz_writer *writer);

#ifdef __cplusplus
}
#endif

#endif /* PINGZ_H_ */
