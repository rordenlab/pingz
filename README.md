<img src="logo.svg" alt="pingz" width="184">

`pingz` (pigz + zlib-ng) compresses and decompresses gzip files, zip files with one entry, and zlib files, using the available processor cores. It also decompresses `.Z` files. It accepts all options of [pigz][pigz], and any gzip tool can read its `.gz` files.

## Rationale

- **Fast compression.** `pigz` splits a file into blocks and compresses them in parallel. `pingz` does the same, using the native API of [zlib-ng][zlib-ng].
- **Parallel decompression.** In ordinary gzip files each block depends on the one before it, so most tools decompress with one thread. With 3 or more threads, `pingz` searches such files for blocks, and decompresses them before it knows the data they refer to. This needs more memory: about 55 MB with 4 threads, and 120 MB with 14, or up to twice that for data that compresses very well. By default, `pingz` writes independent blocks, which threads decompress much faster and with less memory. This makes files about 0.2% larger; `--dependent` avoids that, but those files decompress more slowly.
- **Random access.** `--index` writes a small index, so that [indexed_gzip][indexed_gzip] and [rapidgzip][rapidgzip] can read any part of a file without decompressing what precedes it.
- **Genomics files.** `--bgzf` writes BGZF, the blocked gzip of [bgzip][htslib] and samtools. `pingz` also decompresses BGZF files in parallel; those with another suffix, such as `.bam`, need `-dc`.
- **Files from [MiGz][migz], [mgzip][mgzip] and [pgzip for Python][pgzip-python].** These store the compressed size of each block, so 2 threads are enough to decompress them in parallel. From the first block over 4 MiB, files are decompressed like ordinary gzip files. This includes most from `mgzip` and `pgzip`, as their default is 100 MB.
- **Brain images.** In [NIfTI][nifti] images over 1 MiB, blocks start at volumes or slices, so a reader with an index decompresses little more than the volume it needs.
- **Like `pigz` or like `gzip`.** A second program, [`gingz`](#gingz), does the same with the options and defaults of `gzip`.
- **Program and library.** `pingz` is a command-line program, and also a [library](#library) for C and C++ that other projects can embed. It reads any part of a file, and compresses or decompresses memory and streams, without starting another program.

## Compiling

You need CMake 3.20 or later and a C11 compiler. CMake normally uses an installed zlib-ng 2.4 or later, or downloads 2.4.0-rc2 with Git.

```bash
cmake -B build
cmake --build build --config Release
ctest --test-dir build -C Release
cmake --install build
```

This installs `pingz` and [`gingz`](#gingz), which behaves like `gzip`.

To use your own copy of the zlib-ng source, add `-DZLIBNG_DIR=/path/to/zlib-ng` to the first command. This also works without internet access, as on many cluster nodes.

On Linux, use `cmake -B build-static -DCMAKE_EXE_LINKER_FLAGS=-static -DCMAKE_DISABLE_FIND_PACKAGE_zlib-ng=ON` to build standalone executables. This builds zlib-ng from source. You can also supply the source with `-DZLIBNG_DIR`. Some distributions require a static C library package, such as `glibc-static`.

`pingz` is developed on macOS, and also tested on Linux and Windows.

## Usage

Like `gzip` and `pigz`, `pingz` replaces each input file unless you use `-k` or `-c`.

```bash
pingz scan.nii                    # compress to scan.nii.gz
pingz -d scan.nii.gz              # decompress to scan.nii
pingz -k -9 -p 4 scan.nii         # keep the input, compress more, use 4 threads
pingz -kf --index scan.nii        # overwrite, also write scan.nii.gzidx
pingz --bgzf --index genome.fa    # BGZF, also write genome.fa.gz.gzi for bgzip and samtools
pingz -K scan.nii                 # compress to scan.nii.zip, a zip file
pingz -d old.tar.Z                # decompress a file from Unix compress
tar cf - folder | pingz > folder.tar.gz
pingz -dc folder.tar.gz | tar xf -
```

`pingz --help` lists all options. These differ from `pigz`:

| Option | `pingz` |
|--------|---------|
| `-i`, `--independent` | Default, and accepted for compatibility with `pigz`. Each block can be decompressed alone |
| `--dependent` | New: each block needs the one before it, as `pigz` writes by default. Files are about 0.2% smaller, but decompress more slowly |
| `--bgzf` | New: write BGZF, in independent blocks of 64 KiB. Files are about 4% larger. Stores no name or time, and cannot be combined with `-b`, `-C`, `-R`, `-K`, `-z` or `--dependent` |
| `--index[=file]` | New: also write an index to a separate file: `.gzidx` for `indexed_gzip` and `rapidgzip`, or with `--bgzf` a `.gzi` for `bgzip` and samtools. Cannot be combined with `--dependent`, `-K` or `-z` |
| `-b` | Default is 1024 KiB, 256 with `-R`, or 128 with `--dependent`. Independent blocks over 8192 KiB are decompressed by one thread. Setting it, `-R`, `--dependent` or `--bgzf` turns off the NIfTI layout |
| `-R`, `--rsyncable` | The content decides where blocks end, so a small change usually affects one or two blocks. `-b` is the largest size, and about two thirds of it the average; at 32, blocks stay fixed. Files are about 1.3% larger than without `-R`, or no larger with `--dependent`, and compression is about as fast. `pigz` marks smaller pieces, which takes more time |
| `-p` | Also applies to `-d`. Defaults to the available CPUs, taking CPU affinity (for example, from `taskset` or Slurm) and visible cgroup v2 CPU quotas into account on Linux |
| `-Kc`, `-zc` | Only one file, as no program could read all of the output |
| `-d` | Keeps a gzip file followed by `.Z` or `pack` data, a stored zip entry or a damaged member, a BGZF, MiGz, mgzip or Python pgzip file followed by anything else than gzip data or zeros, a zlib file followed by any data, and a zip entry followed by unexpected data. `pigz` ignores what follows and removes the file |
| `-ltv` | Shows no zip comments, and one total for a file with several gzip members |
| `-11` | Same as `-9`, as there is no zopfli. `-F`, `-I`, `-J` and `-O` have no effect |

To use an index in Python:

```python
import indexed_gzip
image = indexed_gzip.IndexedGzipFile("scan.nii.gz", index_file="scan.nii.gzidx")
```

[dcm2niix][dcm2niix] looks for a program named `pigz`, so a link with that name, placed first in `PATH`, makes it use `pingz`. Use its option `-z o` for blocks that hold whole volumes or slices, as `-z y` sets its own block size.

### gingz

`gingz` is `pingz` for scripts that expect `gzip`. Both are built from the same source, make the same files and accept the same options, but `gingz` behaves like GNU gzip:

| | `pingz` | `gingz` |
|-|---------|---------|
| Threads | All available for everything | One to compress, unless you use `-p`. All available to decompress |
| Exit status | 1 after an error or a warning, 64 for wrong options | 1 after an error or for wrong options, 2 after a warning |
| Long options | In full, as in `--suffix .x` | Also `--suffix=.x`, and shortened, as in `--decomp` |
| Options from the environment | Any, in `GZIP` and `PIGZ` | Only `-1` to `-9`, `--fast`, `--best`, `--rsyncable` and `--synchronous`, in `GZIP` |
| Data after the end that is not gzip | Ignored, or a warning with `-v` | A warning, or an error if it is a single byte. In both, an error in BGZF, MiGz, mgzip and Python pgzip files, and if it is `.Z` or `pack` data or a stored zip entry. A deflated zip entry is decompressed too |
| `-q` | Hides all messages | Hides warnings, except that the output exists |
| `-19`, `-11` | Refused, and the same as `-9` | The last digit counts: `-9` and `-1` |
| `-a`, `--ascii` | Refused | Ignored, with a warning |
| Times before 1970 or after 2106 | Not stored | Not stored, with a warning, except in BGZF, which never has a time |
| `-v` | Shows the names of input and output | Also shows how much smaller the file became |
| Known suffixes | Those of `gzip` except `.taz`, and `.bgz`, `.zip` and `.zz` | Those of `gzip`, in upper or lower case, and that of `-S`, `-K` or `-z` |
| Files that already have one | Skipped if it is the one to add | Skipped for any, unless you use `-f` or `-c` |
| Links and devices | Links only with `-c` or `-f`, no devices | Also links with `-t` and `-l`, and devices with `-c`, `-t` and `-l` |
| `-l` | Reads the size at the end of the file, which is modulo 4 GiB | Decompresses the file to find the size, and prints totals for several files |
| Files with other hard links | Compressed, but not removed | Skipped, unless you use `-f` |
| `-` after `--` | A file with that name | Standard input |

Links to `gingz` named `gunzip` and `zcat` decompress. Some differences from GNU gzip remain: compressed files are not the same byte for byte, error messages have other words, `-b` is the block size, so `-b 9` is refused, `-H` only uses Huffman coding, and files in the old `pack` format cannot be read.

## Library

`cmake -B build -DPINGZ_LIBRARY=STATIC` (or `SHARED`) also builds `libpingz`, for C and C++. With CMake, use `add_subdirectory` and link with the target `libpingz`. On Linux, `SHARED` builds a private zlib-ng from the pinned source or from `ZLIBNG_DIR`, so programs can use their own zlib-ng alongside it. Other builds reuse a parent project's `zlib-ng::zlib` target when available. In that case, leave `ZLIBNG_DIR` empty and configure the parent to provide zlib-ng 2.4 or later with `ZLIB_COMPAT=OFF`. Without CMake, a static `libpingz` must be linked with zlib-ng too (`-lpingz -lz-ng`); if CMake downloaded that, it is in `build/_deps/zlib-ng-build`. This reads five volumes from the middle of a 4D image:

```c
#include <pingz.h>

pingz_file *file;
if (pingz_open(&file, "fmri.nii.gz", 0) == PINGZ_OK) {  /* 0: use available processors */
    pingz_read_at(file, &header, sizeof(header), 0);    /* then find volume_size */
    pingz_read_at(file, volumes, 5 * volume_size, (uint64_t)header.vox_offset + 50 * volume_size);
    pingz_close(file);
}
```

`pingz_read_file` decompresses any gzip file to memory in one call, without knowing its length, and verifies the checksum:

```c
void *data;
size_t length;
size_t max_length = (size_t)4 << 30;  /* fail with PINGZ_SIZE_ERROR above 4 GiB; 0: no limit */
if (pingz_read_file("any.gz", &data, &length, max_length, 0) == PINGZ_OK) {
    /* use data */
    pingz_free(data);
}
```

`pingz_read_at` returns the number of bytes read, or a negative error. In files from `pingz` with independent blocks, and BGZF, MiGz, `mgzip` and Python `pgzip` files with blocks up to 4 MiB, it only decompresses the blocks it needs. The first read beyond the header finds these blocks with the index from `--index`, or else by reading the compressed file once. Files made with `-R` need the index for this. BGZF, MiGz, `mgzip` and `pgzip` files need no index, as each block stores its size. All other files are decompressed with one thread, from the start the first time. Later reads continue from a point at most about 4 MiB before the data, or more in very large files; `pingz_read_file` can use several threads. `pingz_read_at` can miss damage, as it does not always verify checksums; `pingz_read_file` and `pingz_reader` do.

`pingz_write_file` compresses a header and an image from memory to a file. It cannot write BGZF.

For pipes, network connections, or data that does not fit in memory, `pingz_reader` and `pingz_writer` get and pass on compressed data with a function of yours:

```c
int64_t read_file(void *context, void *buf, size_t len) {
    FILE *file = (FILE *)context;
    size_t count = fread(buf, 1, len, file);
    return ferror(file) ? -1 : (int64_t)count;
}

pingz_reader *reader;
int64_t count = pingz_reader_open(&reader, read_file, stdin, 0);
if (count == PINGZ_OK) {
    while ((count = pingz_reader_read(reader, buf, sizeof(buf))) > 0)
        use(buf, count);
    pingz_reader_close(reader);
}
/* count is 0 if everything was right, including the checksum */
```

`pingz_writer_write` takes data of any length, and `pingz_writer_finish` writes the rest. Then call `pingz_writer_close`, also after an error. Your function is only called by the thread that uses the stream, so it can also be in R or Python. See [pingz.h](pingz.h).

## WebAssembly

Browsers decompress gzip with `DecompressionStream`, which can only start at the beginning of a file. With [Emscripten][emscripten], this builds a module of 47 KB (19 KB compressed) that can start between any two blocks:

```bash
emcmake cmake -B build-wasm
cmake --build build-wasm
ctest --test-dir build-wasm
```

`build-wasm/wasm/pingz.wasm` has no imports and uses no threads, so it works on any web server. It only decompresses. While reading any gzip file it can keep points to start from again, like those in the indexes of `--index` and `indexed_gzip`. With HTTP range requests, a page then downloads only the part it needs. [pz_wasm.c](wasm/pz_wasm.c) describes the functions, [test.mjs](wasm/test.mjs) shows their use, and `node wasm/embed.mjs build-wasm/wasm/pingz.wasm` prints the module as a TypeScript file.

## Comparison with other tools

| Tool | Language | Parallel compression | Parallel decompression | Random access |
|------|----------|----------------------|------------------------|---------------|
| `pingz` | C | Yes | Files from `pingz` and MiGz, BGZF, and `mgzip` and Python `pgzip` with blocks up to 4 MiB; almost any other gzip, zip or zlib file with 3 or more threads | With the library, or an index for other tools |
| [pigz][pigz] | C | Yes | No | No |
| [gzip-ng][gzip-ng] | C | Yes, with `-p` or `-b` | Files with independent blocks, BGZF, MiGz and `mgzip` | No |
| [pgz][pgz] | Rust | Yes | Cannot decompress | No |
| [pgzip][pgzip] | Go library | Yes | No, but reads ahead | No |
| [rapidgzip][rapidgzip] | C++, Python | Yes, as BGZF | Almost any gzip file | Yes |
| [indexed_gzip][indexed_gzip] | Python library | No | No | Yes |
| [bgzip][htslib] | C | Yes, as BGZF | BGZF | BGZF |
| [libdeflate][libdeflate] | C | No | No | No |

Choose `rapidgzip` for random access to files from other tools. With one thread, `libdeflate` decompresses fastest and makes the smallest files at level 6, but it needs the whole file in memory. If you do not need gzip files, [zstd][zstd] is faster and compresses better.

### Speed

These plots compare tools with 1 to 4 threads on an Apple M4 Pro, using the [Silesia corpus][silesia] (212 MB). `pigz` uses the zlib of macOS, and `bgzip` uses libdeflate. Tools without an option for threads have one point.

![Compression speed by number of threads](bench/encode.png)

Level 6 differs between tools, so compare the sizes too. `rapidgzip` and `pgzip` are slightly faster here but make larger files: with 4 threads, `pingz -4` makes files of the same size as `pgzip` at level 6, at 758 MB/s instead of 614.

All tools decompress the same three files: one from `pingz -6`, with independent blocks that can be indexed, one from `pingz --bgzf -6`, and one from `gzip -6`. `pgz` is missing, as it cannot decompress.

![Speed of decompressing an indexed gzip file by number of threads](bench/decode-indexed.png)

Of these tools, only `pingz` and `rapidgzip` decompress this file with several threads.

![Speed of decompressing a BGZF file by number of threads](bench/decode-bgzip.png)

BGZF also lets `bgzip` use several threads, and it is about as fast as `pingz`.

![Speed of decompressing an ordinary gzip file by number of threads](bench/decode.png)

Files from `gzip` have no independent blocks, so this takes more work. Only `pingz` and `rapidgzip` gain much from more threads: with 4, they reach 2149 and 1548 MB/s. `pingz` needs at least 3, as it decompresses most of the data twice.

To repeat this, put the programs in `bench/exe` and run `python3 bench/bench_threads.py`, which needs matplotlib and replaces these plots. Its table `TOOLS` has the file names it accepts, and their arguments. `pgzip` and `indexed_gzip` are libraries, so they need a small program.

The tables below use all 14 threads. Times are the fastest of several runs, writing to `/dev/null`.

Compressing the Silesia corpus:

| Level | `pingz` | `pigz` 2.8 (Apple zlib) | `pigz` built with zlib-ng |
|-------|---------|--------|---------------------------|
| `-1` | 0.06 s, 79.5 MB | 0.14 s, 77.2 MB | 0.06 s, 79.2 MB |
| `-6` | 0.14 s, 69.1 MB | 0.39 s, 68.2 MB | 0.15 s, 68.9 MB |
| `-9` | 0.31 s, 67.8 MB | 1.16 s, 67.7 MB | 0.33 s, 67.6 MB |

The faster compression comes from zlib-ng. Its `-1` is faster than that of zlib, but compresses less.

Decompressing five copies of it (1.06 GB):

| File made by | `pingz` | `pigz` | `rapidgzip` |
|--------------|---------|--------|-------------|
| `pingz` | 0.08 s | 1.15 s | 0.21 s |
| `pigz` | 0.17 s | 1.16 s | 0.25 s |
| `gzip` | 0.17 s | 1.14 s | 0.25 s |

BGZF, also from the Silesia corpus:

| | `pingz` | `bgzip` (libdeflate) | `rapidgzip` |
|--------------|---------|--------|-------------|
| Compress at level 6 | 0.12 s, 71.8 MB | 0.15 s, 69.9 MB | 0.12 s, 71.8 MB |
| Decompress a file from `pingz` | 0.02 s | 0.03 s | 0.04 s |

To repeat the compression tests of ordinary gzip, run `python3 bench/bench.py build/pingz`. It downloads the corpus and skips tools that are not installed. Add other builds of `pigz` with `--pigz "name=/path"`.

## License

[zlib license](LICENSE.md), as used by zlib-ng.

## Links

- [pigz][pigz]: the parallel gzip whose options `pingz` follows
- [zlib-ng][zlib-ng]: the compression library
- [gzip-ng][gzip-ng]: a replacement for `gzip` that can use several threads, from the zlib-ng project. The ideas to end blocks by content for `-R`, and to join small blocks when decompressing, come from it
- [rapidgzip][rapidgzip]: parallel decompression and random access for almost any gzip file
- [indexed_gzip][indexed_gzip]: random access to gzip files in Python
- [pgzip][pgzip]: parallel gzip for Go
- [pgz][pgz]: parallel gzip in Rust
- [htslib][htslib]: `bgzip` and the library for genomics files that defines BGZF
- [MiGz][migz]: parallel gzip for Java, which stores the compressed size of each block
- [mgzip][mgzip]: parallel gzip for Python, which stores the size of each block in the same way as MiGz
- [pgzip for Python][pgzip-python]: a fork of mgzip, which stores the size of each whole member. Not related to the `pgzip` for Go
- [libdeflate][libdeflate]: very fast gzip compression and decompression with one thread
- [zstd][zstd]: a newer compression format
- [dcm2niix][dcm2niix]: converts DICOM images to NIfTI
- [NIfTI][nifti]: the brain image format
- [Silesia corpus][silesia]: the benchmark data
- [RFC 1952][rfc1952]: the gzip format
- Kerbiriou and Chikhi (2019), [Parallel decompression of gzip-compressed files and random access to DNA sequences][kerbiriou] ([free preprint][kerbiriou-arxiv]): decompressing blocks before the data they refer to is known

[pigz]: https://github.com/madler/pigz
[zlib-ng]: https://github.com/zlib-ng/zlib-ng
[gzip-ng]: https://github.com/zlib-ng/gzip-ng
[rapidgzip]: https://github.com/mxmlnkn/rapidgzip
[indexed_gzip]: https://github.com/pauldmccarthy/indexed_gzip
[pgzip]: https://github.com/klauspost/pgzip
[pgz]: https://github.com/vorner/pgz
[htslib]: https://github.com/samtools/htslib
[migz]: https://github.com/linkedin/migz
[mgzip]: https://github.com/vinlyx/mgzip
[pgzip-python]: https://github.com/pgzip/pgzip
[libdeflate]: https://github.com/ebiggers/libdeflate
[zstd]: https://github.com/facebook/zstd
[dcm2niix]: https://github.com/rordenlab/dcm2niix
[emscripten]: https://emscripten.org/
[nifti]: https://nifti.nimh.nih.gov/
[silesia]: https://mattmahoney.net/dc/silesia.html
[rfc1952]: https://www.rfc-editor.org/rfc/rfc1952
[kerbiriou]: https://ieeexplore.ieee.org/document/8778385
[kerbiriou-arxiv]: https://arxiv.org/abs/1905.07224
