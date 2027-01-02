# pingz

Parallel gzip in C11 on the native zlib-ng API (`zng_*`). See README.md for usage.

## Build and test

    cmake -B build && cmake --build build && ctest --test-dir build

`-DZLIBNG_DIR=` uses a local zlib-ng source tree. Tests also compare with `gzip` and `pigz` if installed.

## Layout

- `pingz.c` options, compiled twice: `pingz` is like pigz, and `gingz` (`-DPINGZ_LIKE_GZIP`) like gzip; `pz_file.c` files and metadata; `pz_format.c` gzip, zip and zlib headers, indexes, NIfTI layout
- `pz_deflate.c`, `pz_inflate.c` compression and decompression; `pz_bgzf.c` BGZF, and reading MiGz, mgzip and pgzip; `pz_ring.c` threads and job queue; `pz_lzw.c` `.Z` files
- `pz_library.c`, `pz_stream.c`, `pingz.h` library, built with `-DPINGZ_LIBRARY=STATIC` or `SHARED`; it must not print or exit, and only call callbacks in the thread of the caller
- `pz_port.h` system-specific code
- `wasm/` module for web pages, built with `emcmake cmake`; NiiVue embeds it with `embed.mjs`

## Rules

- Output must not depend on `-p`, or on how a pipe splits the input.
- Markers (`00 00 FF FF`) and what looks like a deflate block can occur in any data. Never accept a segment without a good link.
- Never use `zng_deflateSetDictionary` on a stream after a reset; see `compress_job`.
- Options follow pigz, and so does success or failure, except where pigz loses data or hangs. List different options in README.md.
- `gingz` follows GNU gzip instead. Only `pingz.c` and `pz_file.c` may know the difference. macOS has another `gzip`, so `test/options.cmake` skips the comparison with GNU gzip there.
- Remove an input only after its output has been closed without error.
- Never patch or vendor zlib-ng. No other compression library.
- Run ASan, UBSan and TSan after changing threads or parsing.
- Compare speed with `bench/bench.py` at equal size, not equal level.
- After changing how blocks are joined (`adapt`, `read_segment`), also time files whose blocks change in length or compressibility, and many small members. `bench.py` has none of these.
