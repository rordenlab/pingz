/* pingz.h -- read parts of gzip files, and write them, with several threads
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
#define PINGZ_IO_ERROR (-1)     /* if the file could not be opened, see errno */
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
 * In BGZF files, and files from pingz with independent blocks, this only decompresses the blocks it needs. The
 * first call for data after the first block finds the blocks: in BGZF from the size that each stores, and
 * otherwise with the index that pingz --index wrote to <path>idx, or else by reading the whole compressed file.
 * Files from pingz -R need that index, as their header does not describe the blocks. The checksum is not
 * verified. Each call decompresses again, so read large parts.
 *
 * Any other file is decompressed in order by one thread, from the start if offset is before the end of the
 * previous call. */
PINGZ_API int64_t pingz_read_at(pingz_file *file, void *buf, size_t len, uint64_t offset);
PINGZ_API void pingz_close(pingz_file *file);

/* Write header, followed by data, to a gzip file, as the command pingz -n would. Replaces an existing file.
 * Blocks in NIfTI images hold whole volumes or slices. Cannot write BGZF. The level is 0 to 9. After an
 * error, the file is removed. */
PINGZ_API int pingz_write(const char *path, const void *header, size_t header_len, const void *data, size_t len,
                          int level, int threads);

#ifdef __cplusplus
}
#endif

#endif /* PINGZ_H_ */
