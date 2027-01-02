/* pz_file.c -- files, directories and their metadata
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#include <errno.h>
#include <inttypes.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#include <zlib-ng.h>

#include "pz.h"
#include "pz_port.h"

static const char *const pigz_suffixes[] = {".gz", "-gz", ".tgz", ".bgz", ".z", "-z", "_z", ".Z", ".zz", "-zz",
                                            ".zip", ".ZIP", NULL};
static const char *const gzip_suffixes[] = {".gz", "-gz", ".tgz", ".taz", ".z", "-z", "_z", ".Z", NULL};
static char *volatile partial_output;
static char *volatile partial_index;

void pz_remove_partial(void) {
    if (partial_output != NULL)
        unlink(partial_output);
    if (partial_index != NULL)
        unlink(partial_index);
}

void pz_exit_if_stdin(FILE *fin) {
    if (fin != stdin)
        return;
    fflush(stdout);
    pz_remove_partial();
    _exit(1);
}

static char *join(const char *first, size_t first_len, const char *second) {
    size_t second_size = strlen(second) + 1;
    char *result = malloc(first_len + second_size);

    if (result == NULL) {
        pz_error("out of memory");
        exit(1);
    }
    memcpy(result, first, first_len);
    memcpy(result + first_len, second, second_size);
    return result;
}

const char *pz_base_name(const char *path) {
    const char *base = path;

    for (; *path; path++)
        if (IS_SEPARATOR(*path))
            base = path + 1;
    return base;
}

static const char *const *known_suffixes(void) {
    return pz_like_gzip ? gzip_suffixes : pigz_suffixes;
}

/* Return whether name is longer than suffix and ends with it. Like gzip, in upper or lower case. */
static int has_suffix(const char *name, const char *suffix) {
    size_t name_len = strlen(name);
    size_t suffix_len = strlen(suffix);

    if (name_len <= suffix_len)
        return 0;
    name += name_len - suffix_len;
    return (pz_like_gzip ? strcasecmp(name, suffix) : strcmp(name, suffix)) == 0;
}

static const char *find_suffix(const char *name, const char *user_suffix) {
    if (has_suffix(name, user_suffix))
        return user_suffix;
    for (const char *const *suffix = known_suffixes(); *suffix; suffix++)
        if (has_suffix(name, *suffix))
            return *suffix;
    return NULL;
}

/* Return the name of the decompressed file, or path if it has no known suffix, as in a listing. The name in the
 * header comes from an untrusted file, so only its last component is used. */
static char *decompressed_name(const char *path, const pz_settings *settings, const pz_header *header) {
    const char *suffix = find_suffix(path, settings->suffix);
    size_t dir_len = (size_t)(pz_base_name(path) - path);
    int is_tar = suffix != NULL && (strcmp(suffix, ".tgz") == 0 || strcmp(suffix, ".taz") == 0);

    if ((settings->restore & PZ_NAME) && header->name != NULL) {
        const char *base = pz_base_name(header->name);
        if (*base && strcmp(base, ".") != 0 && strcmp(base, "..") != 0)
            return join(path, dir_len, base);
    }
    return join(path, strlen(path) - (suffix ? strlen(suffix) : 0), is_tar ? ".tar" : "");
}

/* ===========================================================================
 * Copy owner, permissions and times as far as allowed. As in pigz, failures are not reported.
 */
static void copy_metadata(int fd, const struct stat *from, uint32_t mtime) {
    if (!S_ISREG(from->st_mode))
        return;
#ifdef _WIN32
    struct __utimbuf64 times = {from->st_atime, mtime ? mtime : from->st_mtime};
    _futime64(fd, &times);
#else
    struct timeval times[2] = {{0}, {0}};
    /* A file that now belongs to someone else must not keep the set-user-ID and similar bits */
    mode_t mode = from->st_mode & (fchown(fd, from->st_uid, from->st_gid) == 0 ? 07777 : 0777);

    fchmod(fd, mode);
    times[0].tv_sec = from->st_atime;
    times[1].tv_sec = mtime ? (time_t)mtime : from->st_mtime;
    futimes(fd, times);
#endif
}

static int confirm_overwrite(const char *path) {
    if (!isatty(fileno(stdin)) || (pz_verbosity == 0 && !pz_like_gzip))
        return 0;
    fprintf(stderr, "%s exists -- overwrite (y/n)? ", path);
    int answer = getchar();
    for (int next = answer; next != '\n' && next != EOF;)
        next = getchar();
    return answer == 'y' || answer == 'Y';
}

/* ===========================================================================
 * Create a new output file. An existing one is removed instead of truncated, so that a link is replaced
 * and not followed. Returns 0, or as pz_error or pz_warn.
 */
static int create_output(char *path, char *volatile *partial, const struct stat *input, int force, FILE **fout) {
    struct stat existing;

    if (lstat(path, &existing) == 0) {
        if (SAME_FILE(&existing, input))
            return pz_error("skipping: output would replace the input");
        if (!force && !confirm_overwrite(path)) {
            pz_error("skipping: %s exists", path); /* gzip says this even with -q */
            return 2;
        }
        unlink(path);
    }
    *partial = path; /* before the file exists, as a signal can arrive at any time */
    /* Private until it gets the permissions of the input, if that is a file */
    int fd = open(path, PZ_CREATE_FLAGS, S_ISREG(input->st_mode) ? 0600 : 0666);
    *fout = fd < 0 ? NULL : fdopen(fd, "wb");
    if (*fout == NULL) {
        *partial = NULL;
        return pz_error("cannot create %s: %s", path, strerror(errno));
    }
    return 0;
}

/* ===========================================================================
 * Return why input is refused
 */
static const char *describe_format(const pz_source *src, const pz_header *header) {
    const uint8_t *magic = src->next;

    if (src->avail == 0)
        return "empty";
    if (src->avail >= 4 && pz_get_le(magic, 4) == PZ_ZIP_LOCAL)
        return header->format == PZ_ZIP ? "unsupported zip compression method" : "corrupt: damaged zip header";
    return "not in a supported format";
}

static double percent_saved(const pz_totals *totals) {
    return totals->out ? 100 - 100.0 * (double)totals->in / (double)totals->out : 0.0;
}

/* ===========================================================================
 * Print one line of a listing, in the format of pigz
 */
static void print_totals(const char *path, const pz_settings *settings, const pz_header *header,
                         const pz_totals *totals) {
    static const char *const methods[] = {"gzip%2d  ", "zip%3d  ", "zlib%2d  ", "lzw     "}; /* by pz_format */
    static int first = 1;
    const char *name = path == NULL ? "<stdin>" : path;
    const char *suffix = find_suffix(name, settings->suffix);
    int name_len = (int)(strlen(name) - (suffix ? strlen(suffix) : 0));
    char when[16] = "------ -----";
    time_t mtime = (time_t)header->mtime;
    time_t now = time(NULL);
    int no_check = header->format == PZ_LZW || (header->has_descriptor && !settings->test);
    int no_size = !settings->test && (no_check || header->format == PZ_ZLIB);

    if (pz_verbosity == 0)
        return;
    if (header->name != NULL) {
        name = header->name;
        name_len = (int)header->name_len;
    }
    if (first)
        printf("%scompressed   original reduced  name\n",
               pz_verbosity > 1 ? "method    check    timestamp    " : "");
    first = 0;
    if (pz_verbosity > 1) {
        if (mtime) {
            struct tm then = *localtime(&mtime);
            int this_year = localtime(&now)->tm_year == then.tm_year;
            strftime(when, sizeof(when), this_year ? "%b %e %H:%M" : "%b %e  %Y", &then);
        }
        printf(methods[header->format], header->method);
        if (no_check)
            printf("--------  %-12s  ", when);
        else
            printf("%08" PRIx32 "  %-12s  ", totals->check, when);
    }
    printf("%10" PRIu64 " %10" PRIu64, totals->in, totals->out);
    /* The size in the trailer is modulo 2^32, so it can be too small to be true */
    if (no_size || (header->format != PZ_LZW && totals->in > totals->out + (totals->out >> 10) + 12))
        printf("?  unk    ");
    else
        printf(" %6.1f%%  ", percent_saved(totals));
    printf("%.*s\n", name_len, name);
    if (pz_verbosity > 1 && header->comment != NULL)
        printf("%s\n", header->comment);
}

static pz_totals listed;
static uint64_t last_overhead; /* of the header and trailer */

/* Print one line of a listing, in the format of gzip. size is that of the compressed file. */
static void list_like_gzip(const char *path, const pz_settings *settings, const pz_header *header, uint64_t size,
                           time_t mtime, const pz_totals *totals) {
    static int first = 1;
    char *name = decompressed_name(path == NULL ? "stdout" : path, settings, header);
    time_t when = header->mtime && (settings->restore & PZ_TIME) ? (time_t)header->mtime : mtime;

    if (first && pz_verbosity > 1)
        printf("method  crc     date  time  ");
    if (first && pz_verbosity > 0)
        printf("%19s %19s  ratio uncompressed_name\n", "compressed", "uncompressed");
    first = 0;
    if (pz_verbosity > 1) {
        struct tm *then = localtime(&when);
        char text[16] = "??? ?? ??:??";
        if (then != NULL)
            strftime(text, sizeof(text), "%b %e %H:%M", then);
        printf("%s %08" PRIx32 " %s ", header->format == PZ_LZW ? "compr" : "defla",
               header->format == PZ_LZW ? UINT32_MAX : totals->check, text);
    }
    printf("%19" PRIu64 " %19" PRIu64 " %5.1f%% %s\n", size, totals->out, percent_saved(totals), name);
    free(name);
    listed.in += size;
    listed.out += totals->out;
    last_overhead = size - totals->in;
}

void pz_list_totals(void) {
    if (listed.out == 0 || pz_verbosity == 0)
        return;
    /* gzip also subtracts only the last one, unless that file has several members */
    pz_totals data = {.in = listed.in - last_overhead, .out = listed.out};
    printf("%*s%19" PRIu64 " %19" PRIu64 " %5.1f%% (totals)\n", pz_verbosity > 1 ? 28 : 0, "", listed.in, listed.out,
           percent_saved(&data));
}

/* Print what -v adds in gzip after a file is done */
static void report_like_gzip(const char *path, const char *output, const pz_settings *settings,
                             const pz_totals *totals) {
    fprintf(stderr, "%s:\t", path == NULL ? "stdin" : path);
    if (settings->test)
        fputs(" OK", stderr);
    else
        fprintf(stderr, "%5.1f%%", percent_saved(totals));
    if (output != NULL)
        fprintf(stderr, " -- %s %s", settings->keep ? "created" : "replaced with", output);
    fputc('\n', stderr);
}

/* ===========================================================================
 * Get sizes from the trailer at the end of the file, without decompressing
 */
static int read_trailer(pz_source *src, const pz_header *header, pz_totals *totals) {
    uint8_t tail[8] = {0};
    size_t trailer_size = header->format == PZ_GZIP ? 8 : header->format == PZ_ZLIB ? 4 : 0;

    for (;;) {
        size_t keep = src->avail < 8 ? src->avail : 8;
        memmove(tail, tail + keep, 8 - keep);
        memcpy(tail + 8 - keep, src->next + src->avail - keep, keep);
        src->avail = 0;
        if (feof(src->in.file))
            break;
        if (fseeko(src->in.file, -8, SEEK_END) == 0) {
            if (fread(tail, 1, 8, src->in.file) != 8)
                return pz_error("read error");
            src->total = (uint64_t)ftello(src->in.file);
            break;
        }
        if (pz_fill(src, 1))
            return -1;
    }
    /* Empty deflate data has 2 bytes */
    if (src->total < header->size + trailer_size + (trailer_size ? 2 : 0))
        return pz_error("skipping: file is too short");
    totals->in = src->total - header->size - trailer_size;
    totals->check = pz_get_check(header->format, trailer_size == 8 ? tail : tail + 4);
    totals->out = trailer_size == 8 ? pz_get_le(tail + 4, 4) : 0;
    return 0;
}

/* ===========================================================================
 * Flush an output file or stdout and check for errors: a full disk may only be reported now. If output is
 * not NULL, close it and remove it after an error.
 */
static int finish_output(FILE *fout, const char *output, const struct stat *input, uint32_t mtime, int sync,
                         int status) {
    if (status >= 0 && (ferror(fout) || fflush(fout) != 0 || (sync && output != NULL && pz_sync(fileno(fout)) != 0)))
        status = pz_error("write error: %s", strerror(errno));
    if (output == NULL)
        return status;
    if (status >= 0)
        copy_metadata(fileno(fout), input, mtime);
    if (fclose(fout) != 0 && status >= 0)
        status = pz_error("write error: %s", strerror(errno));
    if (status < 0)
        unlink(output);
    return status;
}

/* Create the index of path, which is open as fout. *name is set to its allocated name. By default, that is
 * where bgzip or pingz_open looks. */
static int create_index(const char *path, FILE *fout, const struct stat *input, const pz_settings *settings,
                        char **name, FILE **findex) {
    struct stat output, existing;

    *name = settings->index_name ? join("", 0, settings->index_name)
                                 : join(path, strlen(path), settings->deflate.bgzf ? ".gzi" : "idx");
    if (fstat(fileno(fout), &output) == 0 && lstat(*name, &existing) == 0 && SAME_FILE(&output, &existing))
        return pz_error("skipping: the index would replace the output");
    return create_output(*name, &partial_index, input, settings->force, findex);
}

/* ===========================================================================
 * Process an open file. path is NULL for stdin.
 */
static int process_stream(FILE *fin, const char *path, const struct stat *info, const pz_settings *settings) {
    pz_options opts = settings->deflate;
    pz_source src = {0};
    pz_header header = {0};
    pz_totals totals;
    FILE *fout = settings->test ? NULL : stdout;
    int list_only = settings->list && !settings->test;
    int pass_through = settings->force && settings->to_stdout && settings->decompress && !settings->test;
    char *output = NULL;
    char *name = NULL;
    char *comment = NULL;
    char *index_name = NULL;
    FILE *findex = NULL;
    pz_index index = {0};
    int status = 0;

    if (settings->decompress || settings->list) {
        src.in.file = fin;
        src.buf = src.next = malloc(src.size = PZ_BUF_SIZE);
        if (src.buf == NULL)
            return pz_error("out of memory");
        status = pz_fill(&src, PZ_BUF_SIZE / 2);
        if (status == 0) {
            int found = pz_read_header(src.next, src.avail, &header) == 0;
            int supported = header.method == Z_DEFLATED || header.format == PZ_LZW;
            if (found ? !supported && !list_only : list_only || !pass_through)
                status = pz_error("skipping: %s", describe_format(&src, &header));
        }
        /* The header's strings are in the input buffer, which will be reused */
        header.name = name = header.name ? join(header.name, header.name_len, "") : NULL;
        header.comment = comment = header.comment ? join("", 0, header.comment) : NULL;
        if (status == 0 && list_only) {
            if (header.format == PZ_ZIP)
                totals = header.stored;
            else
                status = read_trailer(&src, &header, &totals);
            if (status == 0)
                print_totals(path, settings, &header, &totals);
        }
        if (status || list_only)
            goto done;
    } else {
        int64_t mtime = S_ISREG(info->st_mode) ? (int64_t)info->st_mtime : 0;
        if ((settings->store & PZ_NAME) && path != NULL)
            opts.header.name = pz_base_name(path);
        else if (opts.header.format == PZ_ZIP)
            opts.header.name = settings->alias;
        if ((settings->store & PZ_TIME) && mtime > 0 && mtime <= UINT32_MAX)
            opts.header.mtime = (uint32_t)mtime;
    }

    if (path != NULL && !settings->to_stdout && !settings->test) {
        output = settings->decompress ? decompressed_name(path, settings, &header)
                                      : join(path, strlen(path), settings->suffix);
        status = create_output(output, &partial_output, info, settings->force, &fout);
        if (status)
            goto done;
    } else if (!settings->decompress && !settings->force && isatty(fileno(stdout))) {
        status = pz_error("compressed data not written to a terminal (use -f to force)");
        goto done;
    }

    if (pz_verbosity > 1 && !settings->list && !pz_like_gzip)
        fprintf(stderr, "%s to %s\n", path ? path : "<stdin>", output ? output : fout ? "<stdout>" : "<none>");
    if (settings->decompress) {
        status = header.format == PZ_LZW
                     ? pz_unlzw(&src, fout, &totals)
                     : pz_inflate(&src, fout, settings->deflate.threads, pass_through, &totals);
        if (pz_like_gzip && status == 0 && src.trailing == PZ_BYTE)
            status = pz_error("corrupt: one more byte after the end");
        else if (status == 0 && src.trailing && (pz_verbosity > 1 || (pz_like_gzip && src.trailing != PZ_ZEROS))) {
            (void)pz_warn("warning: trailing junk was ignored");
            status = 1;
        }
        if (settings->list && status >= 0) {
            if (pz_like_gzip)
                list_like_gzip(path, settings, &header, S_ISREG(info->st_mode) ? (uint64_t)info->st_size : src.total,
                               info->st_mtime, &totals);
            else
                print_totals(path, settings, &header, &totals);
        }
    } else {
        if (settings->index) {
            status = create_index(output, fout, info, settings, &index_name, &findex) ? -1 : 0; /* remove output */
            opts.index = &index;
        }
        opts.totals = &totals;
        if (status == 0)
            status = pz_deflate((pz_stream){.file = fin}, (pz_stream){.file = fout}, &opts);
        if (status == 0 && findex != NULL) {
            (opts.bgzf ? pz_write_gzi : pz_write_index)((pz_stream){.file = findex}, &index);
            if (ferror(findex) || fflush(findex) != 0)
                status = pz_error("write error: %s", strerror(errno));
        }
        if (pz_like_gzip && status == 0 && S_ISREG(info->st_mode) && (settings->store & PZ_TIME) &&
            opts.header.mtime == 0 && opts.header.format == PZ_GZIP && !opts.bgzf) {
            (void)pz_warn("warning: gzip cannot store the modification time");
            status = 1;
        }
    }
    if (fout != NULL)
        status = finish_output(fout, output, info, settings->restore & PZ_TIME ? header.mtime : 0, settings->sync,
                               status);
    if (findex != NULL)
        status = finish_output(findex, index_name, info, 0, settings->sync, status);
    partial_output = partial_index = NULL;
    if (pz_like_gzip && pz_verbosity > 1 && !settings->list && status >= 0)
        report_like_gzip(path, output, settings, &totals);

done:
    free(output);
    free(name);
    free(comment);
    free(index_name);
    free(index.offsets);
    free(src.buf);
    return status;
}

static int process_directory(const char *path, const pz_settings *settings) {
    char **names = NULL;
    size_t count = 0;
    int status = 0;
    size_t path_len = strlen(path);
    char *prefix = join(path, path_len, path_len && IS_SEPARATOR(path[path_len - 1]) ? "" : "/");

    /* Read all names first, because processing them changes the directory */
#ifdef _WIN32
    char *pattern = join(prefix, strlen(prefix), "*");
    struct __finddata64_t entry;
    intptr_t dir = _findfirst64(pattern, &entry);
    free(pattern);
    for (int more = dir != -1; more; more = _findnext64(dir, &entry) == 0) {
        const char *name = entry.name;
#else
    struct dirent *entry;
    DIR *dir = opendir(path);
    while (dir != NULL && (entry = readdir(dir)) != NULL) {
        const char *name = entry->d_name;
#endif
        if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0)
            continue;
        char **grown = realloc(names, (count + 1) * sizeof(*names));
        if (grown == NULL) {
            status = pz_error("out of memory");
            break;
        }
        names = grown;
        names[count++] = join(prefix, strlen(prefix), name);
    }
#ifdef _WIN32
    int opened = dir != -1;
    if (opened)
        _findclose(dir);
#else
    int opened = dir != NULL;
    if (opened)
        closedir(dir);
#endif
    if (!opened)
        status = pz_error("cannot open directory: %s", strerror(errno));
    for (size_t i = 0; i < count; i++) {
        status |= pz_process(names[i], settings);
        free(names[i]);
    }
    free(names);
    free(prefix);
    return status;
}

/* Remove a file that has been replaced by its compressed or decompressed version */
static int remove_input(const char *path, const struct stat *info, int force) {
    struct stat now;

    if (S_ISREG(info->st_mode) && (stat(path, &now) != 0 || now.st_ino != info->st_ino ||
                                   now.st_size != info->st_size || now.st_mtime != info->st_mtime ||
                                   MTIME_NSEC(&now) != MTIME_NSEC(info)))
        return pz_error("not removed because it has changed");
    if (info->st_nlink > 1 && !force)
        return pz_error("not removed because it has other hard links");
    return unlink(path) == 0 ? 0 : pz_error("cannot remove: %s", strerror(errno));
}

int pz_process(const char *path, const pz_settings *settings) {
    struct stat info = {0};
    char *found = NULL;
    int status = 0;

    pz_input_name = path;
    if (path == NULL) {
        if (fstat(fileno(stdin), &info) != 0)
            memset(&info, 0, sizeof(info));
        return process_stream(stdin, NULL, &info, settings);
    }

    int missing = lstat(path, &info) != 0;
    if (missing && errno == ENOENT && (settings->decompress || settings->list)) {
        const char *suffix = settings->suffix;
        for (const char *const *next = known_suffixes(); missing && suffix; suffix = *next++) {
            free(found);
            found = join(path, strlen(path), suffix);
            missing = lstat(found, &info) != 0;
        }
        if (!missing)
            pz_input_name = path = found;
    }
    int is_link = !missing && S_ISLNK(info.st_mode);
    int in_place = !settings->to_stdout && !settings->test && !settings->list;
    /* gzip follows links and reads devices unless it would replace them. pigz only follows links with -c. */
    int replaces = pz_like_gzip ? in_place : !settings->to_stdout;
    /* Like gzip, -q and -r ignore files with the wrong suffix, unless there is a -v */
    int silent = pz_like_gzip && pz_verbosity < (settings->recurse ? 2 : 1);
    if (missing)
        status = pz_error("skipping: %s", strerror(errno));
    else if (is_link && !settings->force && replaces)
        status = pz_error("skipping: is a symbolic link");
    else if (is_link && stat(path, &info) != 0)
        status = pz_error("skipping: %s", strerror(errno));
    else if (S_ISDIR(info.st_mode)) /* a link can lead out of the tree, or back into it */
        status = settings->recurse && !is_link ? process_directory(path, settings)
                                               : pz_warn("skipping: is a directory");
    else if (!S_ISREG(info.st_mode) && (pz_like_gzip ? in_place : !S_ISFIFO(info.st_mode)))
        status = pz_warn("skipping: is a special file or device");
    else if (!settings->decompress && !settings->list && !settings->force &&
             (pz_like_gzip ? in_place && find_suffix(path, settings->suffix) : has_suffix(path, settings->suffix))) {
        if (!silent)
            (void)pz_warn("skipping: ends with %s", find_suffix(path, settings->suffix)); /* the exit status is 0 */
    } else if (settings->decompress && (in_place || (pz_like_gzip && settings->recurse && !settings->to_stdout)) &&
               find_suffix(path, settings->suffix) == NULL) {
        if (!silent)
            status = pz_warn("skipping: does not have a compressed suffix");
    } else if (pz_like_gzip && in_place && info.st_nlink > 1 && !settings->force)
        status = pz_warn("skipping: has other hard links");
    else {
        FILE *fin = fopen(path, "rb");
        if (fin == NULL)
            status = pz_error("cannot open: %s", strerror(errno));
        else {
            status = process_stream(fin, path, &info, settings);
            fclose(fin); /* Windows cannot remove an open file */
            if ((status == 0 || status == 1) && !settings->keep && in_place)
                status |= remove_input(path, &info, settings->force);
        }
    }
    free(found);
    pz_input_name = NULL;
    return status;
}
