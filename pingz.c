/* pingz.c -- parallel gzip using zlib-ng
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <stdarg.h>
#include <string.h>

#include "pz.h"
#include "pz_port.h"

int pz_error(const char *format, ...) {
    va_list args;

    va_start(args, format);
    fputs("pingz: ", stderr);
    vfprintf(stderr, format, args);
    fputc('\n', stderr);
    va_end(args);
    return -1;
}

static void show_help(void) {
    printf("Usage: pingz [-d] [-0 to -9] < input > output\n\n"
           "  -d : decompress\n"
           "  -0 to -9 : compression level\n"
           "  -h : show this help\n"
           "  -V : show the version\n");
}

int main(int argc, char **argv) {
    int32_t level = 6;
    int decompress = 0;
    int status;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "-d") == 0)
            decompress = 1;
        else if (argv[i][0] == '-' && argv[i][1] >= '0' && argv[i][1] <= '9' && argv[i][2] == 0)
            level = argv[i][1] - '0';
        else if (strcmp(argv[i], "-h") == 0) {
            show_help();
            return 0;
        } else if (strcmp(argv[i], "-V") == 0) {
            printf("pingz %s\n", PINGZ_VERSION);
            return 0;
        } else {
            pz_error("unsupported argument: %s", argv[i]);
            return 64;   /* EX_USAGE */
        }
    }

    SET_BINARY_MODE(stdin);
    SET_BINARY_MODE(stdout);

    status = decompress ? pz_inflate(stdin, stdout) : pz_deflate(stdin, stdout, level);
    /* A full disk may only be reported when the last buffer is written */
    if (fclose(stdout) != 0 && status == 0)
        status = pz_error("write error");
    return status ? 1 : 0;
}
