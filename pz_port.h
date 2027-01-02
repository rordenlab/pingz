/* pz_port.h -- operating system differences
 * Copyright (C) 2026 pingz contributors
 * For conditions of distribution and use, see copyright notice in LICENSE.md
 */

#ifndef PZ_PORT_H_
#define PZ_PORT_H_

#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifdef _WIN32
#  define WIN32_LEAN_AND_MEAN
#  include <windows.h>
#  include <io.h>
#  include <process.h>
#  include <sys/utime.h>
#  define SET_BINARY_MODE(file) _setmode(_fileno(file), _O_BINARY)
#  define PZ_CREATE_FLAGS (_O_CREAT | _O_EXCL | _O_WRONLY | _O_BINARY)
#  define open _open
#  define fdopen _fdopen
#  define fileno _fileno
#  define isatty _isatty
#  define unlink _unlink
#  define lstat _stat64
#  define stat _stat64
#  define fstat _fstat64
#  ifndef fseeko /* MinGW has these */
#    define fseeko _fseeki64
#    define ftello _ftelli64
#  endif
#  define pz_sync _commit
#  define strcasecmp _stricmp
#  ifndef S_ISREG
#    define S_ISREG(mode) (((mode) & _S_IFMT) == _S_IFREG)
#    define S_ISDIR(mode) (((mode) & _S_IFMT) == _S_IFDIR)
#    define S_ISFIFO(mode) (((mode) & _S_IFMT) == _S_IFIFO)
#  endif
#  define S_ISLNK(mode) 0
#  define IS_SEPARATOR(character) ((character) == '/' || (character) == '\\' || (character) == ':')
#  define SAME_FILE(a, b) ((void)(a), (void)(b), 0) /* there are no inode numbers */
#  define MTIME_NSEC(info) 0 /* stat only has whole seconds */
#else
#  include <dirent.h>
#  include <pthread.h>
#  ifdef __linux__
#    include <limits.h>
#    include <sched.h> /* the CPU_ macros need _GNU_SOURCE, see CMakeLists.txt */
#    include <stdlib.h>
#    include <string.h>
#  endif
#  include <strings.h>
#  include <sys/time.h>
#  include <unistd.h>
#  define SET_BINARY_MODE(file) ((void)(file))
#  define PZ_CREATE_FLAGS (O_CREAT | O_EXCL | O_WRONLY)
#  define IS_SEPARATOR(character) ((character) == '/')
#  define SAME_FILE(a, b) ((a)->st_dev == (b)->st_dev && (a)->st_ino == (b)->st_ino)
#  ifdef __APPLE__
#    define MTIME_NSEC(info) ((info)->st_mtimespec.tv_nsec)
#  else
#    define MTIME_NSEC(info) ((info)->st_mtim.tv_nsec)
#  endif
#  ifdef F_FULLFSYNC /* on macOS, fsync leaves data in the cache of the drive */
#    define pz_sync(fd) (fcntl(fd, F_FULLFSYNC) == -1 ? fsync(fd) : 0)
#  else
#    define pz_sync fsync
#  endif
#endif

/* Return the number of zero bits below the lowest one, of which there must be one */
#ifdef _MSC_VER
#  include <intrin.h>
static inline int pz_count_zeros(uint64_t word) {
    unsigned long index;
    if (_BitScanForward(&index, (unsigned long)word))
        return (int)index;
    _BitScanForward(&index, (unsigned long)(word >> 32));
    return (int)index + 32;
}
#else
static inline int pz_count_zeros(uint64_t word) { return __builtin_ctzll(word); }
#endif

/* A thread function is declared: static pz_thread_ret PZ_THREAD_CALL name(void *arg), and returns 0.
 * pz_thread_create returns 0 on success. */
#ifdef _WIN32
typedef HANDLE pz_thread;
typedef SRWLOCK pz_mutex;
typedef CONDITION_VARIABLE pz_cond;
typedef unsigned pz_thread_ret;
#define PZ_THREAD_CALL __stdcall

static inline int32_t pz_num_processors(void) { return (int32_t)GetActiveProcessorCount(ALL_PROCESSOR_GROUPS); }
static inline int pz_thread_create(pz_thread *thread, pz_thread_ret (PZ_THREAD_CALL *func)(void *), void *arg) {
    *thread = (HANDLE)_beginthreadex(NULL, 0, func, arg, 0, NULL);
    return *thread == NULL;
}
static inline void pz_thread_join(pz_thread thread) {
    WaitForSingleObject(thread, INFINITE);
    CloseHandle(thread);
}
static inline void pz_mutex_init(pz_mutex *mutex) { InitializeSRWLock(mutex); }
static inline void pz_mutex_destroy(pz_mutex *mutex) { (void)mutex; }
static inline void pz_mutex_lock(pz_mutex *mutex) { AcquireSRWLockExclusive(mutex); }
static inline void pz_mutex_unlock(pz_mutex *mutex) { ReleaseSRWLockExclusive(mutex); }
static inline void pz_cond_init(pz_cond *cond) { InitializeConditionVariable(cond); }
static inline void pz_cond_destroy(pz_cond *cond) { (void)cond; }
static inline void pz_cond_wait(pz_cond *cond, pz_mutex *mutex) { SleepConditionVariableSRW(cond, mutex, INFINITE, 0); }
static inline void pz_cond_signal(pz_cond *cond) { WakeConditionVariable(cond); }
static inline void pz_cond_broadcast(pz_cond *cond) { WakeAllConditionVariable(cond); }
#else
typedef pthread_t pz_thread;
typedef pthread_mutex_t pz_mutex;
typedef pthread_cond_t pz_cond;
typedef void *pz_thread_ret;
#define PZ_THREAD_CALL

#ifdef __linux__
/* mountinfo octal-escapes spaces, tabs, newlines and backslashes in paths. */
static inline void pz_unescape_mount_path(char *path) {
    char *out = path;
    for (const char *in = path; *in; in++) {
        if (*in == '\\' && in[1] && in[2] && in[3]) {
            *out++ = (char)((in[1] - '0') * 64 + (in[2] - '0') * 8 + (in[3] - '0'));
            in += 3;
        } else {
            *out++ = *in;
        }
    }
    *out = '\0';
}

static inline int32_t pz_cgroup_mount_limit(const char *mount, const char *group, int32_t count) {
    char path[PATH_MAX];
    size_t len = strlen(group);
    for (;;) {
        int size = snprintf(path, sizeof(path), "%s%.*s/cpu.max", mount, (int)len, group);
        if (size >= 0 && (size_t)size < sizeof(path)) {
            FILE *file = fopen(path, "r");
            if (file != NULL) {
                long long quota, period;
                if (fscanf(file, "%lld %lld", &quota, &period) == 2 && quota > 0 && period > 0) {
                    long long limit = (quota - 1) / period + 1;
                    if (limit < count)
                        count = (int32_t)limit;
                }
                fclose(file);
            }
        }
        if (len == 0 || count == 1)
            return count;
        do {
            len--;
        } while (group[len] != '/');
    }
}

/* A cgroup mount can expose the entire hierarchy or a subtree. Check the quota
 * at each ancestor visible through a mount that covers the process's group. */
static inline int32_t pz_cgroup_cpu_limit(FILE *groups, FILE *mounts, int32_t count) {
    char *group_line = NULL, *mount_line = NULL;
    size_t group_size = 0, mount_size = 0;
    while (getline(&group_line, &group_size, groups) >= 0) {
        if (strncmp(group_line, "0::/", 4) != 0)
            continue;
        char *group = group_line + 3;
        group[strcspn(group, "\n")] = '\0';
        if (strcmp(group, "/..") == 0 || strncmp(group, "/../", 4) == 0)
            break; /* The process is outside its cgroup namespace root. */
        while (count > 1 && getline(&mount_line, &mount_size, mounts) >= 0) {
            if (strstr(mount_line, " - cgroup2 ") == NULL)
                continue;
            char *fields = mount_line;
            for (int i = 0; i < 3; i++)
                (void)strsep(&fields, " "); /* mount ID, parent ID, major:minor */
            char *root = strsep(&fields, " ");
            char *mount = strsep(&fields, " ");
            if (root == NULL || mount == NULL || *root != '/' || *mount != '/')
                continue;
            pz_unescape_mount_path(root);
            pz_unescape_mount_path(mount);
            size_t len = strcmp(root, "/") == 0 ? 0 : strlen(root);
            if (strncmp(group, root, len) == 0 && (group[len] == '/' || group[len] == '\0')) {
                const char *relative = group + len;
                count = pz_cgroup_mount_limit(mount, strcmp(relative, "/") == 0 ? "" : relative, count);
            }
        }
        break;
    }
    free(mount_line);
    free(group_line);
    return count;
}
#endif

/* On Linux, not all processors that are online may be used: taskset and Slurm set an affinity, and containers
 * can have a quota of processor time. */
static inline int32_t pz_num_processors(void) {
    int32_t count = (int32_t)sysconf(_SC_NPROCESSORS_ONLN);
#ifdef __linux__
    cpu_set_t allowed;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) == 0) {
        int affinity_count = CPU_COUNT(&allowed);
        if (affinity_count < count)
            count = affinity_count;
    }
    if (count > 1) {
        FILE *groups = fopen("/proc/self/cgroup", "r");
        FILE *mounts = fopen("/proc/self/mountinfo", "r");
        if (groups != NULL && mounts != NULL)
            count = pz_cgroup_cpu_limit(groups, mounts, count);
        else
            count = pz_cgroup_mount_limit("/sys/fs/cgroup", "", count);
        if (mounts != NULL)
            fclose(mounts);
        if (groups != NULL)
            fclose(groups);
    }
#endif
    return count;
}
static inline int pz_thread_create(pz_thread *thread, pz_thread_ret (*func)(void *), void *arg) {
    return pthread_create(thread, NULL, func, arg);
}
static inline void pz_thread_join(pz_thread thread) { pthread_join(thread, NULL); }
static inline void pz_mutex_init(pz_mutex *mutex) { pthread_mutex_init(mutex, NULL); }
static inline void pz_mutex_destroy(pz_mutex *mutex) { pthread_mutex_destroy(mutex); }
static inline void pz_mutex_lock(pz_mutex *mutex) { pthread_mutex_lock(mutex); }
static inline void pz_mutex_unlock(pz_mutex *mutex) { pthread_mutex_unlock(mutex); }
static inline void pz_cond_init(pz_cond *cond) { pthread_cond_init(cond, NULL); }
static inline void pz_cond_destroy(pz_cond *cond) { pthread_cond_destroy(cond); }
static inline void pz_cond_wait(pz_cond *cond, pz_mutex *mutex) { pthread_cond_wait(cond, mutex); }
static inline void pz_cond_signal(pz_cond *cond) { pthread_cond_signal(cond); }
static inline void pz_cond_broadcast(pz_cond *cond) { pthread_cond_broadcast(cond); }
#endif

#endif /* PZ_PORT_H_ */
