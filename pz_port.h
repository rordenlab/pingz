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

static inline int32_t pz_num_processors(void) { return (int32_t)sysconf(_SC_NPROCESSORS_ONLN); }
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
