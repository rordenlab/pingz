/* pingz.c -- parallel gzip using zlib-ng
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <signal.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_port.h"

/* This file is compiled for two programs, which share the rest */
#ifdef PINGZ_LIKE_GZIP
#define PROGRAM "gingz"
const int pz_like_gzip = 1;
#else
#define PROGRAM "pingz"
const int pz_like_gzip = 0;
#endif

#define EXIT_USAGE (pz_like_gzip ? 1 : 64)
/* Options without a short form */
#define INDEX 1
#define DEPENDENT 2
#define BGZF 3

const char *pz_input_name;
int pz_verbosity = 1;
static int ascii;

static const struct {
    const char *name;
    char letter;
} long_options[] = {
    {"alias", 'A'}, {"ascii", 'a'}, {"best", '9'}, {"bgzf", BGZF}, {"blocksize", 'b'}, {"comment", 'C'},
    {"decompress", 'd'}, {"dependent", DEPENDENT}, {"fast", '1'}, {"first", 'F'}, {"force", 'f'},
    {"help", 'h'}, {"huffman", 'H'},
    {"independent", 'i'}, {"index", INDEX}, {"iterations", 'I'}, {"keep", 'k'}, {"license", 'L'}, {"list", 'l'},
    {"maxsplits", 'J'}, {"name", 'N'}, {"no-name", 'n'},
    {"no-time", 'm'}, {"oneblock", 'O'}, {"processes", 'p'}, {"quiet", 'q'}, {"recursive", 'r'}, {"rle", 'U'},
    {"rsyncable", 'R'}, {"silent", 'q'}, {"stdout", 'c'}, {"suffix", 'S'}, {"synchronous", 'Y'}, {"test", 't'},
    {"time", 'M'}, {"to-stdout", 'c'}, {"uncompress", 'd'}, {"verbose", 'v'}, {"version", 'V'}, {"zip", 'K'},
    {"zlib", 'z'},
};

static void show_help(void) {
    printf("Usage: %s [options] [files ...]\n\n"
           "Compress files in place, adding the suffix .gz, or stdin to stdout. Most options are those of %s.\n\n"
           "  -0 to -9, --fast, --best : compression level (default 6)\n"
           "  -A, --alias name     : name to store in a zip file for stdin or with -n (default -)\n"
           "  -b, --blocksize n    : block size in KiB (default 1024, 256 with -R, or 128 with --dependent).\n"
           "                         By default, blocks in NIfTI images hold whole volumes or slices\n"
           "      --bgzf           : write BGZF, the blocked gzip of bgzip and samtools\n"
           "  -c, --stdout         : write to standard output, keep files\n"
           "  -C, --comment text   : store a comment in a gzip or zip file\n"
           "  -d, --decompress     : decompress gzip, zlib and .Z data, or the first entry of a zip file\n"
           "  -f, --force          : overwrite, compress .gz files and links, write to a terminal\n"
           "  -h, --help           : show this help\n"
           "  -H, --huffman        : only use Huffman coding\n"
           "  -i, --independent    : blocks that can be decompressed alone (default)\n"
           "      --dependent      : blocks that need the one before: slightly smaller, but slower to decompress\n"
           "      --index[=file]   : also write an index, by default to name.gzidx, or name.gz.gzi with --bgzf\n"
           "  -k, --keep           : keep input files\n"
           "  -K, --zip            : write a zip file with one entry, with the suffix .zip\n"
           "  -l, --list           : list compressed files\n"
           "  -L, --license        : show the license\n"
           "  -m, --no-time        : do not store or restore the modification time\n"
           "  -M, --time           : store or restore the modification time\n"
           "  -n, --no-name        : do not store or restore the name or modification time\n"
           "  -N, --name           : store or restore the name and modification time\n"
           "  -p, --processes n    : number of threads (default: all available processors%s)\n"
           "  -q, --quiet          : %s\n"
           "  -r, --recursive      : process the contents of directories\n"
           "  -R, --rsyncable      : limit how far a change in the input affects the output\n"
           "  -S, --suffix .sss    : use suffix .sss instead of .gz\n"
           "  -t, --test           : check compressed files\n"
           "  -U, --rle            : only use run-length encoding\n"
           "  -v, --verbose        : show more\n"
           "  -V, --version        : show the version\n"
           "  -Y, --synchronous    : write output to permanent storage before removing the input\n"
           "  -z, --zlib           : write a zlib file, with the suffix .zz\n"
           "  --                   : treat all further arguments as files\n\n"
           "%s-F, -I, -J and -O have no effect.\n",
           PROGRAM, pz_like_gzip ? "gzip and pigz" : "pigz", pz_like_gzip ? ", but 1 to compress" : "",
           pz_like_gzip ? "no warnings" : "no messages, even on error",
           pz_like_gzip ? "-a, " : "-11 is the same as -9. ");
}

int pz_error(const char *format, ...) {
    va_list args;

    if (pz_verbosity == 0 && !pz_like_gzip) /* in gzip, -q only hides warnings */
        return -1;
    fputs(PROGRAM ": ", stderr);
    if (pz_input_name != NULL)
        fprintf(stderr, "%s: ", pz_input_name);
    va_start(args, format);
    vfprintf(stderr, format, args);
    va_end(args);
    fputc('\n', stderr);
    return -1;
}

static void usage_error(const char *problem, const char *detail) {
    pz_error("%s: %s", problem, detail);
    exit(EXIT_USAGE);
}

/* Parse a whole number between min and max */
static int64_t parse_number(const char *text, int64_t min, int64_t max, const char *problem) {
    char *end;
    long long value = strtoll(text, &end, 10);

    if (*text < '0' || *text > '9' || *end != 0 || value < min || value > max)
        usage_error(problem, text);
    return value;
}

static void set_parameter(pz_settings *settings, char letter, const char *text) {
    if (letter == 'b')
        settings->deflate.block_size =
            1024 * (uint32_t)parse_number(text, PZ_MIN_BLOCK / 1024, PZ_MAX_BLOCK / 1024, "invalid block size");
    else if (letter == 'p')
        settings->deflate.threads = (int32_t)parse_number(text, 1, PZ_MAX_THREADS, "invalid number of threads");
    else if (letter == 'C') {
        if (strlen(text) > UINT16_MAX) /* the limit of zip; pz_read_header also has one */
            usage_error("too long", "--comment");
        settings->deflate.header.comment = text;
    } else if (letter == 'A') {
        if (*text == 0 || strlen(text) > UINT16_MAX)
            usage_error("empty or too long", "--alias");
        settings->alias = text;
    } else if (letter == 'S') {
        if (*text == 0 || strpbrk(text, "/\\") != NULL)
            usage_error("invalid suffix", text);
        settings->suffix = text;
    }
}

/* Parse a level that starts at *arg and move *arg to its last digit */
static int32_t parse_level(const char **arg) {
    const char *start = *arg;
    int32_t level = *start - '0';

    /* In gzip, -19 is -1 -9, but -10 is refused */
    while ((*arg)[1] >= '0' && (*arg)[1] <= (pz_like_gzip ? '0' : '9') && level < 100)
        level = level * 10 + *++*arg - '0';
    if (level == 10 || level > 11)
        usage_error("only levels 0 to 9 and 11 are allowed", start);
    return level;
}

static int needs_parameter(char letter) {
    return strchr("AbCIJpS", letter) != NULL;
}

static void set_option(pz_settings *settings, char letter) {
    char option[3] = {'-', letter, 0};

    switch (letter) {
    case 'a': if (!pz_like_gzip) usage_error("invalid option", option); ascii = 1; break;
    case '1': case '9': settings->deflate.level = letter - '0'; break;
    case 'c': settings->to_stdout = 1; break;
    case 'd': settings->decompress = 1; break;
    case 'f': settings->force = 1; break;
    case 'F': case 'O': break; /* zopfli */
    case 'h': show_help(); exit(0);
    case 'H': settings->deflate.strategy = Z_HUFFMAN_ONLY; break;
    case 'i': settings->deflate.independent = 1; break;
    case 'k': settings->keep = 1; break;
    case 'K': settings->deflate.header.format = PZ_ZIP; settings->suffix = ".zip"; break;
    case 'l': settings->list = 1; break;
    case 'L': printf(PROGRAM " %s\nCopyright (C) 2026 pingz contributors\nSubject to the terms of the zlib license.\n"
                     "No warranty is provided or implied.\n", PINGZ_VERSION); exit(0);
    case 'm': case 'T': settings->store &= ~PZ_TIME; settings->restore &= ~PZ_TIME; break;
    case 'M': settings->store |= PZ_TIME; settings->restore |= PZ_TIME; break;
    case 'n': settings->store = settings->restore = 0; break;
    case 'N': settings->store = settings->restore = PZ_NAME | PZ_TIME; break;
    case 'q': pz_verbosity = 0; break;
    case 'r': settings->recurse = 1; break;
    case 'R': settings->deflate.rsyncable = 1; break;
    case 't': settings->decompress = settings->test = 1; break;
    case 'U': settings->deflate.strategy = Z_RLE; break;
    case 'v': pz_verbosity++; break;
    case 'V':
        printf(PROGRAM " %s (zlib-ng %s)\n", PINGZ_VERSION, zlibng_version());
        exit(0);
    case DEPENDENT: settings->deflate.independent = 0; break;
    case INDEX: settings->index = 1; break;
    case BGZF: settings->deflate.bgzf = 1; break;
    case 'Y': settings->sync = 1; break;
    case 'z': settings->deflate.header.format = PZ_ZLIB; settings->suffix = ".zz"; break;
    default: usage_error("invalid option", option);
    }
}

/* Return the letter of a long option, or 0. Like gzip, *value is what follows =, and a name can be shortened as long
 * as only one option starts with it. */
static char find_long_option(const char *name, const char **value) {
    size_t len = pz_like_gzip ? strcspn(name, "=") : strlen(name);
    char found = 0;
    int several = 0;

    *value = name[len] ? name + len + 1 : NULL;
    for (size_t i = 0; i < sizeof(long_options) / sizeof(long_options[0]); i++) {
        if (strncmp(name, long_options[i].name, len) != 0)
            continue;
        if (long_options[i].name[len] == 0)
            return long_options[i].letter;
        several |= found && found != long_options[i].letter;
        found = long_options[i].letter;
    }
    return pz_like_gzip && !several ? found : 0;
}

/* ===========================================================================
 * Process an argument. *pending is the option that still needs a parameter, or 0. Returns 0 if the
 * argument is a file.
 */
static int parse_argument(pz_settings *settings, const char *arg, char *pending) {
    if (*pending) {
        if (*arg == '-' && !pz_like_gzip)
            usage_error("missing parameter before", arg);
        set_parameter(settings, *pending, arg);
        *pending = 0;
        return 1;
    }
    if (arg[0] != '-' || arg[1] == 0)
        return 0;
    if (strncmp(arg, "--index=", 8) == 0 && arg[8]) {
        settings->index = 1;
        settings->index_name = arg + 8;
        return 1;
    }
    if (arg[1] == '-') {
        const char *value;
        char letter = find_long_option(arg + 2, &value);
        if (letter == 0 || (value != NULL && !needs_parameter(letter)))
            usage_error("invalid option", arg);
        if (value != NULL)
            set_parameter(settings, letter, value);
        else if (needs_parameter(letter))
            *pending = letter;
        else
            set_option(settings, letter);
        return 1;
    }
    while (*++arg) {
        if (*arg >= '0' && *arg <= '9')
            settings->deflate.level = parse_level(&arg);
        else if (needs_parameter(*arg)) {
            /* The parameter can follow directly, as in -p4 */
            if (arg[1])
                set_parameter(settings, *arg, arg + 1);
            else
                *pending = *arg;
            return 1;
        } else
            set_option(settings, *arg);
    }
    return 1;
}

/* Like gzip, only use what affects speed and size, and ignore the rest, which could surprise a script */
static void parse_gzip_environment(pz_settings *settings, const char *arg) {
    const char *value;

    if (arg[0] == '-' && arg[1] == '-') {
        char letter = find_long_option(arg + 2, &value);
        if (letter && value == NULL && strchr("19RY", letter))
            set_option(settings, letter);
    } else if (arg[0] == '-')
        while (*++arg && !needs_parameter(*arg))
            if (*arg >= '1' && *arg <= '9')
                settings->deflate.level = *arg - '0';
}

static void parse_environment(pz_settings *settings, const char *variable) {
    const char *value = getenv(variable);
    char pending = 0;

    if (value == NULL)
        return;
    /* Not freed, because settings may point into it */
    char *copy = malloc(strlen(value) + 1);
    if (copy == NULL)
        usage_error("out of memory", variable);
    strcpy(copy, value);
    for (char *arg = strtok(copy, " \t"); arg != NULL; arg = strtok(NULL, " \t"))
        if (pz_like_gzip)
            parse_gzip_environment(settings, arg);
        else if (!parse_argument(settings, arg, &pending))
            usage_error("cannot provide files in the environment variable", variable);
    if (pending)
        usage_error("missing parameter in the environment variable", variable);
}

static void stop(int signal_number) {
    pz_remove_partial();
    signal(signal_number, SIG_DFL);
    raise(signal_number);
}

int main(int argc, char **argv) {
    pz_settings settings = {0};
    char pending = 0;
    int num_files = 0;
    int status = 0;

#ifndef _WIN32
    /* If a standard stream is closed, the next file opened would take its place and receive messages or
     * data. Occupy it with a descriptor on which any use fails. */
    for (int fd = 0; fd <= 2; fd++)
        if (fcntl(fd, F_GETFD) == -1)
            open("/dev/null", fd == 0 ? O_WRONLY : O_RDONLY);
#endif

    settings.deflate.level = 6;
    settings.deflate.independent = 1;
    settings.store = PZ_NAME | PZ_TIME;
    settings.suffix = ".gz";
    settings.alias = "-";
    parse_environment(&settings, "GZIP");
    if (!pz_like_gzip)
        parse_environment(&settings, "PIGZ");

    const char *program = pz_base_name(argc > 0 ? argv[0] : "");
    size_t program_len = strcspn(program, "."); /* without .exe */
    if (strncmp(program, "unp", 3) == 0 || strncmp(program, "gunzip", 6) == 0)
        settings.decompress = 1;
    if (program_len >= 3 && strncmp(program + program_len - 3, "cat", 3) == 0)
        settings.decompress = settings.to_stdout = 1;

    if (argc < 2 && isatty(fileno(settings.decompress ? stdin : stdout))) {
        show_help();
        return 0;
    }
    /* Options apply to all files, wherever they are. Files are moved to the front of argv. */
    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--") == 0 && !pending) {
            while (++i < argc)
                argv[num_files++] = pz_like_gzip && strcmp(argv[i], "-") == 0 ? NULL : argv[i];
        } else if (!parse_argument(&settings, argv[i], &pending))
            argv[num_files++] = strcmp(argv[i], "-") == 0 ? NULL : argv[i]; /* NULL is stdin */
    }
    if (pending)
        usage_error("missing parameter at the end of", "arguments");

    if (ascii) /* converts text on other systems */
        (void)pz_warn("warning: --ascii has no effect");
    pz_options *deflate = &settings.deflate;
    if (settings.list && pz_like_gzip) /* the size at the end of the file can be wrong */
        settings.decompress = settings.test = 1;
    if (deflate->level == 11) {
        if (!settings.decompress && !settings.list)
            pz_error("-11 needs zopfli, using -9");
        deflate->level = 9;
    }
    if (deflate->bgzf && !settings.decompress && !settings.list) {
        if (deflate->block_size || deflate->rsyncable || !deflate->independent || deflate->header.comment != NULL ||
            deflate->header.format != PZ_GZIP)
            usage_error("cannot be combined with -b, -C, -R, --dependent, --zip or --zlib", "--bgzf");
        deflate->block_size = 16 * PZ_BGZF_BLOCK; /* as threads are slow with little work at once */
    }
    if (settings.index && !settings.decompress && !settings.list) {
        int to_stdout = num_files == 0 || settings.to_stdout;
        for (int i = 0; i < num_files; i++)
            to_stdout |= argv[i] == NULL;
        if (!deflate->independent)
            usage_error("cannot be combined with --dependent", "--index");
        if (deflate->header.format != PZ_GZIP)
            usage_error("cannot be combined with --zip or --zlib", "--index");
        if (settings.index_name == NULL && to_stdout)
            usage_error("output to stdout needs --index=file, not", "--index");
        if (settings.index_name != NULL && (num_files > 1 || settings.recurse))
            usage_error("cannot index several files in one", settings.index_name);
    }
    if (deflate->header.format != PZ_GZIP && !settings.decompress && !settings.list) {
        if (settings.to_stdout && (num_files > 1 || settings.recurse)) /* only one could be read */
            usage_error("several files cannot be written to stdout with", "--zip or --zlib");
        if (deflate->header.format == PZ_ZLIB && deflate->header.comment != NULL)
            status = pz_warn("warning: zlib files cannot store a comment");
    }
    if (deflate->block_size == 0) {
        deflate->block_size = (deflate->rsyncable ? 256 : deflate->independent ? 1024 : 128) * 1024;
        deflate->fit_images = deflate->independent && !deflate->rsyncable;
    }
    if (deflate->threads == 0 && pz_like_gzip && !settings.decompress)
        deflate->threads = 1;
    if (deflate->threads == 0) {
        deflate->threads = pz_num_processors();
        if (deflate->threads < 1 || deflate->threads > PZ_MAX_THREADS)
            deflate->threads = 8;
    }

    signal(SIGINT, stop);
    signal(SIGTERM, stop);
#ifdef SIGXFSZ
    signal(SIGXFSZ, stop); /* the limit of ulimit -f */
#endif
#ifdef SIGPIPE
    if (signal(SIGPIPE, stop) == SIG_IGN)
        signal(SIGPIPE, SIG_IGN);
#endif
#ifdef SIGHUP
    if (signal(SIGHUP, stop) == SIG_IGN) /* started by nohup */
        signal(SIGHUP, SIG_IGN);
#endif
    SET_BINARY_MODE(stdin);
    SET_BINARY_MODE(stdout);
    for (int i = 0; i < num_files; i++)
        status |= pz_process(argv[i], &settings);
    if (num_files == 0)
        status |= pz_process(NULL, &settings);
    if (settings.list && pz_like_gzip && num_files > 1)
        pz_list_totals();
    if (fclose(stdout) != 0 && status >= 0)
        status = pz_error("write error");
    return pz_like_gzip && status > 0 ? 2 : status != 0;
}
