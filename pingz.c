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

#define EXIT_USAGE 64
/* Options without a short form */
#define INDEX 1
#define NO_INDEX 2
#define BGZF 3

const char *pz_input_name;
int pz_verbosity = 1;

static const struct {
    const char *name;
    char letter;
} long_options[] = {
    {"alias", 'A'}, {"ascii", 'a'}, {"best", '9'}, {"bgzf", BGZF}, {"blocksize", 'b'}, {"comment", 'C'},
    {"decompress", 'd'}, {"fast", '1'}, {"first", 'F'}, {"force", 'f'}, {"help", 'h'}, {"huffman", 'H'},
    {"independent", 'i'}, {"index", INDEX}, {"iterations", 'I'}, {"keep", 'k'}, {"license", 'L'}, {"list", 'l'},
    {"maxsplits", 'J'}, {"name", 'N'}, {"no-index", NO_INDEX}, {"no-name", 'n'},
    {"no-time", 'm'}, {"oneblock", 'O'}, {"processes", 'p'}, {"quiet", 'q'}, {"recursive", 'r'}, {"rle", 'U'},
    {"rsyncable", 'R'}, {"silent", 'q'}, {"stdout", 'c'}, {"suffix", 'S'}, {"synchronous", 'Y'}, {"test", 't'},
    {"time", 'M'}, {"to-stdout", 'c'}, {"uncompress", 'd'}, {"verbose", 'v'}, {"version", 'V'}, {"zip", 'K'},
    {"zlib", 'z'},
};

static void show_help(void) {
    printf("Usage: pingz [options] [files ...]\n\n"
           "Compress files in place, adding the suffix .gz, or stdin to stdout. Most options are those of pigz.\n\n"
           "  -0 to -9, --fast, --best : compression level (default 6)\n"
           "  -A, --alias name     : name to store in a zip file for stdin or with -n (default -)\n"
           "  -b, --blocksize n    : block size in KiB (default 1024, or 128 with --no-index).\n"
           "                         By default, blocks in NIfTI images hold whole volumes or slices\n"
           "      --bgzf           : write BGZF, the blocked gzip of bgzip and samtools.\n"
           "                         --index then writes name.gz.gzi\n"
           "  -c, --stdout         : write to standard output, keep files\n"
           "  -C, --comment text   : store a comment in a gzip or zip file\n"
           "  -d, --decompress     : decompress .gz, .zz and .Z files, or the first entry of a .zip file\n"
           "  -f, --force          : overwrite, compress .gz files and links, write to a terminal\n"
           "  -h, --help           : show this help\n"
           "  -H, --huffman        : only use Huffman coding\n"
           "  -i, --independent    : blocks that can be decompressed alone (default)\n"
           "      --no-index       : slightly smaller output that takes longer to decompress in parallel\n"
           "      --index[=file]   : also write an index for indexed_gzip and rapidgzip, by default to name.gzidx\n"
           "  -k, --keep           : keep input files\n"
           "  -K, --zip            : write a zip file with one entry, with the suffix .zip\n"
           "  -l, --list           : list compressed files\n"
           "  -L, --license        : show the license\n"
           "  -m, --no-time        : do not store or restore the modification time\n"
           "  -M, --time           : store or restore the modification time\n"
           "  -n, --no-name        : do not store or restore the name or modification time\n"
           "  -N, --name           : store or restore the name and modification time\n"
           "  -p, --processes n    : number of threads (default: all processors)\n"
           "  -q, --quiet          : no messages, even on error\n"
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
           "-11 is the same as -9. -F, -I, -J and -O have no effect.\n");
}

int pz_error(const char *format, ...) {
    va_list args;

    if (pz_verbosity == 0)
        return -1;
    fputs("pingz: ", stderr);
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

    while ((*arg)[1] >= '0' && (*arg)[1] <= '9' && level < 100)
        level = level * 10 + *++*arg - '0';
    if (level == 10 || level > 11)
        usage_error("only levels 0 to 9 and 11 are allowed", start);
    return level;
}

static void set_option(pz_settings *settings, char letter) {
    char option[3] = {'-', letter, 0};

    switch (letter) {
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
    case 'L': printf("pingz %s\nCopyright (C) 2026 pingz contributors\nSubject to the terms of the zlib license.\n"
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
        printf("pingz %s\n", PINGZ_VERSION);
        if (pz_verbosity > 1)
            printf("zlib-ng %s\n", zlibng_version());
        exit(0);
    case NO_INDEX: settings->deflate.independent = 0; break;
    case INDEX: settings->index = 1; break;
    case BGZF: settings->deflate.bgzf = 1; break;
    case 'Y': settings->sync = 1; break;
    case 'z': settings->deflate.header.format = PZ_ZLIB; settings->suffix = ".zz"; break;
    default: usage_error("invalid option", option);
    }
}

/* ===========================================================================
 * Process an argument. *pending is the option that still needs a parameter, or 0. Returns 0 if the
 * argument is a file.
 */
static int parse_argument(pz_settings *settings, const char *arg, char *pending) {
    if (*pending) {
        if (*arg == '-')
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
        size_t count = sizeof(long_options) / sizeof(long_options[0]);
        for (size_t i = 0; i < count; i++) {
            if (strcmp(arg + 2, long_options[i].name) != 0)
                continue;
            char letter = long_options[i].letter;
            if (strchr("AbCIJpS", letter) != NULL)
                *pending = letter;
            else
                set_option(settings, letter);
            return 1;
        }
        usage_error("invalid option", arg);
    }
    while (*++arg) {
        if (*arg >= '0' && *arg <= '9')
            settings->deflate.level = parse_level(&arg);
        else if (strchr("AbCIJpS", *arg) != NULL) {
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
        if (!parse_argument(settings, arg, &pending))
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
                argv[num_files++] = argv[i];
        } else if (!parse_argument(&settings, argv[i], &pending))
            argv[num_files++] = strcmp(argv[i], "-") == 0 ? NULL : argv[i]; /* NULL is stdin */
    }
    if (pending)
        usage_error("missing parameter at the end of", "arguments");

    pz_options *deflate = &settings.deflate;
    if (deflate->level == 11) {
        if (!settings.decompress && !settings.list)
            pz_error("-11 needs zopfli, using -9");
        deflate->level = 9;
    }
    if (deflate->bgzf && !settings.decompress && !settings.list) {
        if (deflate->block_size || deflate->rsyncable || !deflate->independent || deflate->header.comment != NULL ||
            deflate->header.format != PZ_GZIP)
            usage_error("cannot be combined with -b, -C, -R, --no-index, --zip or --zlib", "--bgzf");
        deflate->block_size = 16 * PZ_BGZF_BLOCK; /* as threads are slow with little work at once */
    }
    if (settings.index && !settings.decompress && !settings.list) {
        int to_stdout = num_files == 0 || settings.to_stdout;
        for (int i = 0; i < num_files; i++)
            to_stdout |= argv[i] == NULL;
        if (!deflate->independent)
            usage_error("cannot be combined with --no-index", "--index");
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
        if (deflate->header.format == PZ_ZLIB && deflate->header.comment != NULL) {
            pz_error("warning: zlib files cannot store a comment");
            status = 1;
        }
    }
    if (deflate->block_size == 0) {
        deflate->block_size = (deflate->independent ? 1024 : 128) * 1024;
        deflate->fit_images = deflate->independent && !deflate->rsyncable;
    }
    if (deflate->threads == 0) {
        deflate->threads = pz_num_processors();
        if (deflate->threads < 1 || deflate->threads > PZ_MAX_THREADS)
            deflate->threads = 8;
    }

    signal(SIGINT, stop);
    signal(SIGTERM, stop);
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
    if (fclose(stdout) != 0 && status == 0) {
        pz_error("write error");
        status = 1;
    }
    return status;
}
