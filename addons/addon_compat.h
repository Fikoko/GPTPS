/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * addon_compat.h - tiny portable primitives shared by the bundled add-ons, so
 * they build and run on POSIX and Windows from the same source. A mutex, a
 * condition variable with a timed wait, a file-sync, and whether a file exists;
 * everything else in the add-ons is already the public C99 API.
 *
 * NOT the HAL. gptps_hal.h is INTERNAL to the core and deliberately not installed,
 * and an add-on distributed as a binary plugin cannot link core symbols at all - so
 * exporting the HAL to remove this small duplication would create a second public
 * ABI surface beside the one the project has declared permanent. The duplication is
 * the correct trade; do not "clean it up".
 *
 * Include AFTER any _POSIX_C_SOURCE define. Functions are static (header-local).
 */
#ifndef GPTPS_ADDON_COMPAT_H
#define GPTPS_ADDON_COMPAT_H

#include <stdint.h>
#include <stdio.h>

/* a given add-on may use only some of these; mark them so -Wall stays quiet */
#if defined(__GNUC__)
#  define APX_UNUSED __attribute__((unused))
#else
#  define APX_UNUSED
#endif

/* A file offset: 64 bits everywhere. `long` is 32 bits on Windows (and on 32-bit
 * POSIX), so ftell/fseek on a long stop at 2 GiB - past it ftell reports -1, and an
 * offset kept in a long goes stale. Use apx_ftell / apx_fseek / apx_truncate. */
typedef long long apx_off;

/* One uint32_t that a thread reads without the lock its writers hold: a plain read is a
 * data race however harmless a stale value would be. The builtins on GCC and Clang
 * (mingw-w64 included), which are an ordinary load and store on the usual targets; on
 * MSVC the Interlocked full barriers, as src/hal_win.c does (its volatile is not
 * acquire/release on ARM64). */
#if defined(__GNUC__) || defined(__clang__)
#  define APX_LOAD_U32(p)     __atomic_load_n((p), __ATOMIC_ACQUIRE)
#  define APX_STORE_U32(p, v) __atomic_store_n((p), (v), __ATOMIC_RELEASE)
#elif defined(_MSC_VER)
#  include <intrin.h>
#  define APX_LOAD_U32(p)     ((uint32_t)_InterlockedCompareExchange((volatile long *)(p), 0, 0))
#  define APX_STORE_U32(p, v) ((void)_InterlockedExchange((volatile long *)(p), (long)(v)))
#else   /* a compiler with neither: a plain access, the weak guarantee src/hal_posix.c gives there */
#  define APX_LOAD_U32(p)     (*(volatile uint32_t *)(p))
#  define APX_STORE_U32(p, v) ((void)(*(volatile uint32_t *)(p) = (v)))
#endif

#if defined(_WIN32)
#  include <windows.h>
#  include <io.h>
#  include <errno.h>
#  include <sys/types.h>
#  include <sys/stat.h>
typedef CRITICAL_SECTION apx_mutex;
static APX_UNUSED void apx_mutex_init(apx_mutex *m)    { InitializeCriticalSection(m); }
static APX_UNUSED void apx_mutex_lock(apx_mutex *m)    { EnterCriticalSection(m); }
static APX_UNUSED void apx_mutex_unlock(apx_mutex *m)  { LeaveCriticalSection(m); }
static APX_UNUSED void apx_mutex_destroy(apx_mutex *m) { DeleteCriticalSection(m); }
typedef CONDITION_VARIABLE apx_cond;
static APX_UNUSED void apx_cond_init(apx_cond *c)      { InitializeConditionVariable(c); }
static APX_UNUSED void apx_cond_signal(apx_cond *c)    { WakeConditionVariable(c); }
static APX_UNUSED void apx_cond_broadcast(apx_cond *c) { WakeAllConditionVariable(c); }
static APX_UNUSED void apx_cond_destroy(apx_cond *c)   { (void)c; }  /* no destructor on Win32 */
/* Timed wait. Returns 1 if signalled, 0 on timeout. Spurious wakeups are possible
 * on both platforms, so every caller must re-check its predicate in a loop. */
static APX_UNUSED int apx_cond_wait_ms(apx_cond *c, apx_mutex *m, unsigned ms)
{ return SleepConditionVariableCS(c, m, (DWORD)ms) ? 1 : 0; }
static APX_UNUSED int  apx_fsync(FILE *f)              { return _commit(_fileno(f)); }
/* 64-bit file offsets (see apx_off above): long is 32 bits on Windows, so ftell,
 * fseek and _chsize stop at 2 GiB there. */
static APX_UNUSED apx_off apx_ftell(FILE *f)           { return (apx_off)_ftelli64(f); }
static APX_UNUSED int  apx_fseek(FILE *f, apx_off at, int whence) { return _fseeki64(f, (__int64)at, whence); }
static APX_UNUSED int  apx_truncate(FILE *f, apx_off len)
{ return len < 0 ? -1 : (_chsize_s(_fileno(f), (__int64)len) == 0 ? 0 : -1); }
/* Sync by descriptor, for a file another thread may be writing at the same time:
 * _commit holds the CRT's per-descriptor lock for the whole flush, which would stall
 * every write to the file behind it, so this flushes the OS handle directly. */
static APX_UNUSED int  apx_fileno(FILE *f)             { return _fileno(f); }
static APX_UNUSED int  apx_fsync_fd(int fd)
{
    HANDLE h = (HANDLE)_get_osfhandle(fd);
    return (h != INVALID_HANDLE_VALUE && FlushFileBuffers(h)) ? 0 : -1;
}
/* NTFS has no durable directory-entry fsync API exposed here; rename is
 * effectively durable once the file data is committed, so this is a no-op. */
static APX_UNUSED int  apx_dir_fsync(const char *dir)  { (void)dir; return 0; }
/* Whether `path` exists: 1 if it does (with its size and modification time, in
 * seconds), 0 if it does not, -1 if that cannot be told. A file this process may not
 * read still exists. */
static APX_UNUSED int apx_file_info(const char *path, long long *size, long long *mtime)
{
    struct _stat64 st;
    if (_stat64(path, &st) == 0) { *size = (long long)st.st_size; *mtime = (long long)st.st_mtime; return 1; }
    return errno == ENOENT ? 0 : -1;
}
#else
#  include <pthread.h>
#  include <unistd.h>
#  include <fcntl.h>
#  include <time.h>
#  include <errno.h>
#  include <sys/types.h>
#  include <sys/stat.h>
typedef pthread_mutex_t apx_mutex;
static APX_UNUSED void apx_mutex_init(apx_mutex *m)    { pthread_mutex_init(m, NULL); }
static APX_UNUSED void apx_mutex_lock(apx_mutex *m)    { pthread_mutex_lock(m); }
static APX_UNUSED void apx_mutex_unlock(apx_mutex *m)  { pthread_mutex_unlock(m); }
static APX_UNUSED void apx_mutex_destroy(apx_mutex *m) { pthread_mutex_destroy(m); }
typedef pthread_cond_t apx_cond;
/* The clock a timed wait's deadline is on: never the wall clock where that can be
 * helped, because setting that back by an hour would stretch a wait of 50 ms to an hour.
 * Everywhere but macOS the condvar is made on CLOCK_MONOTONIC, so apx_cond_wait_ms is
 * only for a condvar apx_cond_init made. macOS has no pthread_condattr_setclock; its
 * wait is relative (below). A system with no monotonic clock is left the wall clock. */
#if defined(CLOCK_MONOTONIC)
#  define APX_COND_CLOCK CLOCK_MONOTONIC
#else
#  define APX_COND_CLOCK CLOCK_REALTIME
#endif
static APX_UNUSED void apx_cond_init(apx_cond *c)
{
#if defined(CLOCK_MONOTONIC) && !defined(__APPLE__)
    pthread_condattr_t a;
    pthread_condattr_init(&a);
    pthread_condattr_setclock(&a, APX_COND_CLOCK);
    pthread_cond_init(c, &a);
    pthread_condattr_destroy(&a);
#else
    pthread_cond_init(c, NULL);
#endif
}
static APX_UNUSED void apx_cond_signal(apx_cond *c)    { pthread_cond_signal(c); }
static APX_UNUSED void apx_cond_broadcast(apx_cond *c) { pthread_cond_broadcast(c); }
static APX_UNUSED void apx_cond_destroy(apx_cond *c)   { pthread_cond_destroy(c); }
#if defined(__APPLE__) && defined(_POSIX_C_SOURCE) && !defined(_DARWIN_C_SOURCE)
/* hidden by _POSIX_C_SOURCE; in libc all the same */
int pthread_cond_timedwait_relative_np(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *ts);
#endif
/* Timed wait. Returns 1 if signalled, 0 on timeout. Spurious wakeups are possible
 * on both platforms, so every caller must re-check its predicate in a loop. */
static APX_UNUSED int apx_cond_wait_ms(apx_cond *c, apx_mutex *m, unsigned ms)
{
    struct timespec ts;
#if defined(__APPLE__)
    ts.tv_sec  = (time_t)(ms / 1000u);
    ts.tv_nsec = (long)(ms % 1000u) * 1000000L;
    return pthread_cond_timedwait_relative_np(c, m, &ts) == ETIMEDOUT ? 0 : 1;
#else
    clock_gettime(APX_COND_CLOCK, &ts);
    ts.tv_sec  += (time_t)(ms / 1000u);
    ts.tv_nsec += (long)(ms % 1000u) * 1000000L;
    if (ts.tv_nsec >= 1000000000L) { ts.tv_sec += 1; ts.tv_nsec -= 1000000000L; }
    return pthread_cond_timedwait(c, m, &ts) == ETIMEDOUT ? 0 : 1;
#endif
}
/* Sync by descriptor, for a file another thread may be writing at the same time:
 * fsync needs no stdio lock, and the kernel lets writes to the file go on meanwhile.
 * On macOS fsync() hands the data to the drive without flushing the drive's own
 * cache, so a power cut can still take it; F_FULLFSYNC flushes that too, which is
 * what "durable" promises. A file system that refuses it (some network and FUSE
 * mounts) gets fsync, the best it offers. F_FULLFSYNC is a Darwin extension: the
 * includer defines _DARWIN_C_SOURCE beside _POSIX_C_SOURCE, or it is hidden and
 * this quietly falls back to fsync. */
static APX_UNUSED int  apx_fileno(FILE *f)             { return fileno(f); }
static APX_UNUSED int  apx_fsync_fd(int fd)
{
#if defined(__APPLE__) && defined(F_FULLFSYNC)
    if (fcntl(fd, F_FULLFSYNC) == 0) return 0;
#endif
    return fsync(fd);
}
static APX_UNUSED int  apx_fsync(FILE *f)              { return apx_fsync_fd(fileno(f)); }
/* 64-bit file offsets (see apx_off above), through off_t. Where off_t is 32 bits (a
 * 32-bit build without _FILE_OFFSET_BITS=64) an offset it cannot hold is refused:
 * ftello reports -1 (EOVERFLOW) past it, and apx_fseek / apx_truncate fail rather than
 * truncate the value. */
static APX_UNUSED apx_off apx_ftell(FILE *f)           { return (apx_off)ftello(f); }
static APX_UNUSED int  apx_off_fits(apx_off v)         { return (apx_off)(off_t)v == v; }
static APX_UNUSED int  apx_fseek(FILE *f, apx_off at, int whence)
{
    if (!apx_off_fits(at)) { errno = EOVERFLOW; return -1; }
    return fseeko(f, (off_t)at, whence);
}
static APX_UNUSED int  apx_truncate(FILE *f, apx_off len)
{
    if (len < 0 || !apx_off_fits(len)) { errno = EINVAL; return -1; }
    return ftruncate(fileno(f), (off_t)len);
}
/* An errno that says this directory cannot be synced here, rather than that a sync
 * failed: the process may write and search it but not read it, so cannot open it
 * (EACCES, EPERM), or its file system has no fsync for a directory (EINVAL, ENOTSUP,
 * EOPNOTSUPP, EROFS - fsync(2) lists EROFS beside EINVAL for that - or EBADF, EISDIR
 * where a platform reports it so). PostgreSQL and SQLite treat these the same way. */
static APX_UNUSED int apx_cannot_sync(int err)
{
    switch (err) {
    case EACCES: case EPERM: case EINVAL: case EBADF: case EISDIR: case EROFS:
#if defined(ENOTSUP)
    case ENOTSUP:
#endif
#if defined(EOPNOTSUPP) && (!defined(ENOTSUP) || EOPNOTSUPP != ENOTSUP)
    case EOPNOTSUPP:
#endif
        return 1;
    default:
        return 0;
    }
}
/* fsync the directory so a rename of a journal file is durable across a crash
 * (the rename's directory-entry update must itself be flushed). Returns 0 once it
 * is - and when this directory cannot be synced at all (apx_cannot_sync): there it
 * never could be, and the caller carries on as it always has. -1, with errno set,
 * only for a sync that failed: an I/O error. */
static APX_UNUSED int  apx_dir_fsync(const char *dir)
{
    int fd, rc, err;
#ifdef O_DIRECTORY
    fd = open(dir, O_RDONLY | O_DIRECTORY);
#else
    fd = open(dir, O_RDONLY);
#endif
    if (fd < 0) return apx_cannot_sync(errno) ? 0 : -1;
    rc = fsync(fd);
    err = errno;
    close(fd);
    if (rc == 0 || apx_cannot_sync(err)) return 0;
    errno = err;
    return -1;
}
/* Whether `path` exists: 1 if it does (with its size and modification time, in
 * seconds), 0 if it does not, -1 if that cannot be told. A file this process may not
 * read still exists. */
static APX_UNUSED int apx_file_info(const char *path, long long *size, long long *mtime)
{
    struct stat st;
    if (stat(path, &st) == 0) { *size = (long long)st.st_size; *mtime = (long long)st.st_mtime; return 1; }
    return errno == ENOENT ? 0 : -1;
}
#endif

#endif /* GPTPS_ADDON_COMPAT_H */
