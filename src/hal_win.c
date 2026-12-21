/* SPDX-License-Identifier: MIT */
/* Copyright (c) 2026 Fikoko. See LICENSE for the full text. */
/*
 * hal_win.c - GPTPS Hardware Abstraction Layer, Win32 backend.
 *
 * The POSIX counterpart is hal_posix.c; this implements the same gptps_hal.h
 * interface with Win32 primitives so the C99 core runs unchanged on Windows:
 *   threads      _beginthreadex
 *   mutex        CRITICAL_SECTION
 *   condvar      CONDITION_VARIABLE (+ SleepConditionVariableCS for timed waits)
 *   cancel flag  Interlocked* on a LONG (atomics stay confined to the HAL)
 *   clock        GetTickCount64 (monotonic milliseconds)
 *   hwdetect     GetSystemInfo + GlobalMemoryStatusEx
 *   dynload      LoadLibrary / GetProcAddress / FreeLibrary
 *
 * Every handle is opaque + heap-allocated, so the core never embeds a Win32 type.
 */
#if defined(_WIN32)

#include "gptps.h"
#include "gptps_hal.h"

#include <windows.h>
#include <process.h>   /* _beginthreadex */
#include <io.h>        /* _open_osfhandle, _close: gptps_hal_open_private */
#include <fcntl.h>     /* _O_WRONLY, _O_BINARY */
#include <stdlib.h>
#include <string.h>    /* memcpy: gptps_dl_sym */

/* --- hardware detection -------------------------------------------------- */
/* Logical processors in every processor group. GetSystemInfo counts only the caller's
 * group (at most 64), so a 128-processor server read as 64. GetActiveProcessorCount is
 * Windows 7 and later, looked up at run time; before it there are no groups. */
typedef DWORD (WINAPI *hal_win_apc_fn)(WORD);
static unsigned hal_win_cpus(void)
{
    HMODULE k = GetModuleHandleA("kernel32.dll");
    hal_win_apc_fn apc = k ? (hal_win_apc_fn)(void (*)(void))GetProcAddress(k, "GetActiveProcessorCount") : NULL;
    DWORD n = apc ? apc((WORD)0xffffu /* ALL_PROCESSOR_GROUPS */) : 0;
    if (!n) { SYSTEM_INFO si; GetSystemInfo(&si); n = si.dwNumberOfProcessors; }
    return n ? (unsigned)n : 1u;
}

gptps_status gptps_hal_detect(gptps_hwinfo *out)
{
    MEMORYSTATUSEX ms;
    if (!out) return GPTPS_E_INVAL;
    out->cpu_count = hal_win_cpus();
    ms.dwLength = sizeof ms;
    out->ram_bytes = GlobalMemoryStatusEx(&ms) ? (uint64_t)ms.ullTotalPhys : 0;
    out->has_gpu = false; /* best-effort: a GPU add-on is the real detector */
    return GPTPS_OK;
}

/* --- monotonic clock (ms) ------------------------------------------------ */
uint64_t gptps_hal_monotonic_ms(void)
{
    return (uint64_t)GetTickCount64(); /* ms since boot; monotonic, never wraps in practice */
}

/* --- cancel flag (atomic LONG): no longer called by the core; see gptps_hal.h */
struct gptps_flag { volatile LONG v; };

gptps_flag *gptps_flag_create(bool initial)
{
    gptps_flag *f = (gptps_flag *)malloc(sizeof *f);
    if (f) f->v = initial ? 1 : 0;
    return f;
}
void gptps_flag_destroy(gptps_flag *f) { free(f); }
void gptps_flag_set(gptps_flag *f, bool value) { if (f) InterlockedExchange(&f->v, value ? 1 : 0); }
bool gptps_flag_get(const gptps_flag *f)
{
    /* full-barrier atomic read; InterlockedCompareExchange needs a non-const ptr */
    return f && InterlockedCompareExchange((volatile LONG *)&f->v, 0, 0) != 0;
}

/* --- mutex (CRITICAL_SECTION) -------------------------------------------- */
struct gptps_mutex { CRITICAL_SECTION cs; };

gptps_mutex *gptps_mutex_create(void)
{
    gptps_mutex *m = (gptps_mutex *)malloc(sizeof *m);
    if (m) InitializeCriticalSection(&m->cs);
    return m;
}
void gptps_mutex_destroy(gptps_mutex *m) { if (m) { DeleteCriticalSection(&m->cs); free(m); } }
void gptps_mutex_lock(gptps_mutex *m) { EnterCriticalSection(&m->cs); }
void gptps_mutex_unlock(gptps_mutex *m) { LeaveCriticalSection(&m->cs); }

/* --- condition variable -------------------------------------------------- */
struct gptps_cond { CONDITION_VARIABLE cv; };

gptps_cond *gptps_cond_create(void)
{
    gptps_cond *c = (gptps_cond *)malloc(sizeof *c);
    if (c) InitializeConditionVariable(&c->cv);
    return c;
}
void gptps_cond_destroy(gptps_cond *c) { free(c); } /* CONDITION_VARIABLE needs no teardown */
void gptps_cond_wait(gptps_cond *c, gptps_mutex *m) { SleepConditionVariableCS(&c->cv, &m->cs, INFINITE); }
void gptps_cond_timedwait(gptps_cond *c, gptps_mutex *m, uint64_t ms)
{
    DWORD d = (ms > (uint64_t)(INFINITE - 1)) ? (INFINITE - 1) : (DWORD)ms;
    SleepConditionVariableCS(&c->cv, &m->cs, d); /* spurious/timeout wakeups: caller re-checks */
}
void gptps_cond_signal(gptps_cond *c) { WakeConditionVariable(&c->cv); }
void gptps_cond_broadcast(gptps_cond *c) { WakeAllConditionVariable(&c->cv); }

/* --- threads (_beginthreadex) -------------------------------------------- */
struct gptps_thread { HANDLE h; gptps_thread_fn fn; void *arg; };

static unsigned __stdcall win_thread_trampoline(void *p)
{
    gptps_thread *t = (gptps_thread *)p;
    t->fn(t->arg);   /* gptps_thread_fn returns void*; ignored, like pthreads */
    return 0;
}

gptps_thread *gptps_thread_start(gptps_thread_fn fn, void *arg)
{
    gptps_thread *t = (gptps_thread *)malloc(sizeof *t);
    if (!t) return NULL;
    t->fn = fn; t->arg = arg;
    t->h = (HANDLE)_beginthreadex(NULL, 0, win_thread_trampoline, t, 0, NULL);
    if (!t->h) { free(t); return NULL; }
    return t;
}
void gptps_thread_join(gptps_thread *t)
{
    if (!t) return;
    WaitForSingleObject(t->h, INFINITE);
    CloseHandle(t->h);
    free(t);
}

uint64_t gptps_hal_thread_id(void) { return (uint64_t)GetCurrentThreadId(); }

/* GetThreadTimes counts in 100 ns units but advances by clock ticks (about 15.6 ms),
 * which the contract allows: a short body reads 0, a real value. */
const char *gptps_hal_thread_cpu(uint64_t *user_us, uint64_t *sys_us)
{
    FILETIME c, x, k, u;
    ULARGE_INTEGER kk, uu;
    if (!user_us || !sys_us || !GetThreadTimes(GetCurrentThread(), &c, &x, &k, &u)) return NULL;
    kk.LowPart = k.dwLowDateTime; kk.HighPart = k.dwHighDateTime;
    uu.LowPart = u.dwLowDateTime; uu.HighPart = u.dwHighDateTime;
    *user_us = (uint64_t)uu.QuadPart / 10u;
    *sys_us  = (uint64_t)kk.QuadPart / 10u;
    return "win.thread_times";
}

/* mingw-w64 is GCC: its builtins, on the uint32_t itself. MSVC: Interlocked full
 * barriers, more than acquire/release asks for and right on every Windows target,
 * ARM64 included (where MSVC's volatile is not acquire/release). */
uint32_t gptps_hal_load_acquire_u32(const uint32_t *p)
{
#if defined(__GNUC__)
    return __atomic_load_n(p, __ATOMIC_ACQUIRE);
#else
    return (uint32_t)InterlockedCompareExchange((volatile LONG *)p, 0, 0);
#endif
}
void gptps_hal_store_release_u32(uint32_t *p, uint32_t v)
{
#if defined(__GNUC__)
    __atomic_store_n(p, v, __ATOMIC_RELEASE);
#else
    InterlockedExchange((volatile LONG *)p, (LONG)v);
#endif
}

/* Windows has no fork(), so there is no forked-child hazard to guard against. */
void     gptps_hal_fork_guard_install(void) { }
uint64_t gptps_hal_fork_generation(void) { return 0; }

/* --- paths --------------------------------------------------------------- */
/* A path as UTF-16 for the wide Win32 calls. Paths are UTF-8, as every other GPTPS
 * string is on Windows (argv, work_dir, env) - and a TOML file, where `addons` paths
 * come from, is UTF-8 by definition. One that is not valid UTF-8 is read in the ANSI
 * code page, which is what the ANSI calls used before made of every path, so a host
 * that passes ANSI paths keeps working. NULL when out of memory or unconvertible;
 * free() it. */
static wchar_t *hal_win_wide(const char *s)
{
    UINT cp = CP_UTF8;
    DWORD fl = MB_ERR_INVALID_CHARS;
    int n = MultiByteToWideChar(cp, fl, s, -1, NULL, 0);
    wchar_t *w;
    if (n <= 0) { cp = CP_ACP; fl = 0; n = MultiByteToWideChar(cp, fl, s, -1, NULL, 0); }
    if (n <= 0) return NULL;
    w = (wchar_t *)malloc((size_t)n * sizeof *w);
    if (!w) return NULL;
    if (MultiByteToWideChar(cp, fl, s, -1, w, n) <= 0) { free(w); return NULL; }
    return w;
}

/* --- dynamic loading ----------------------------------------------------- */
gptps_dl *gptps_dl_open(const char *path)
{
    wchar_t *w;
    HMODULE h;
    if (!path) return NULL;
    w = hal_win_wide(path);
    if (!w) return NULL;
    h = LoadLibraryW(w);
    free(w);
    return (gptps_dl *)h;
}
/* GetProcAddress hands back a FARPROC - a FUNCTION pointer - and this seam returns
 * void *, as dlsym does. ISO C defines no conversion between the two (gcc -pedantic:
 * "ISO C forbids conversion of function pointer to object pointer type"), so copy the
 * representation instead of casting: on every Windows ABI the two are the same size
 * (asserted below), so the bytes are the address - exactly what the cast produced. The
 * engine copies them back into its init function pointer the same way. */
typedef char hal_win_farproc_fits_voidp[sizeof(FARPROC) == sizeof(void *) ? 1 : -1];
void *gptps_dl_sym(gptps_dl *h, const char *symbol)
{
    FARPROC f = GetProcAddress((HMODULE)h, symbol);
    void *p = NULL;
    if (f) memcpy(&p, &f, sizeof p);
    return p;
}
void      gptps_dl_close(gptps_dl *h) { if (h) FreeLibrary((HMODULE)h); }
/* The handle IS the HMODULE here - nothing was allocated to wrap it - so keeping
 * the mapping and dropping the bookkeeping is simply doing nothing. */
void      gptps_dl_release(gptps_dl *h) { (void)h; }
/* The system's message for the thread's last error, which a failed LoadLibrary /
 * GetProcAddress just set: a dependent DLL that is missing, a 32/64-bit mismatch,
 * a procedure that was not found. Read before anything else can overwrite it. */
size_t gptps_dl_error(char *buf, size_t cap)
{
    DWORD err = GetLastError();
    char sys[256];
    DWORD n;
    size_t i = 0;
    const char *p;
    char num[16];
    int k = 0;
    if (!buf || !cap) return 0;
    buf[0] = 0;
    if (!err) return 0;
    n = FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, NULL, err,
                       0, sys, (DWORD)sizeof sys, NULL);
    while (n && (sys[n - 1] == '\r' || sys[n - 1] == '\n' || sys[n - 1] == ' ' || sys[n - 1] == '.')) --n;
    sys[n < sizeof sys ? n : sizeof sys - 1] = 0;
    for (p = n ? sys : "Windows error"; *p && i + 1 < cap; ++p) buf[i++] = *p;
    for (p = " (error "; *p && i + 1 < cap; ++p) buf[i++] = *p;
    do { num[k++] = (char)('0' + err % 10u); err /= 10u; } while (err && k < (int)sizeof num);
    while (k > 0 && i + 1 < cap) buf[i++] = num[--k];
    if (i + 1 < cap) buf[i++] = ')';
    buf[i] = 0;
    return i;
}

/* Atomic AND durable: the new file's data goes to the disk (FlushFileBuffers) before
 * it takes the old one's name, and the rename itself is written through - otherwise a
 * power loss soon after a save could leave the config empty or zero-filled under its
 * name, every setting lost rather than only the last change. A file system that
 * cannot flush (some network redirectors answer ERROR_INVALID_FUNCTION) gets the
 * rename alone, as before; any other flush failure is the disk's, and the old file is
 * kept. Paths are UTF-8 (hal_win_wide). */
gptps_status gptps_hal_atomic_replace(const char *tmp_path, const char *final_path)
{
    wchar_t *wt, *wf;
    gptps_status st = GPTPS_E_IO;
    HANDLE h;
    if (!tmp_path || !final_path) return GPTPS_E_INVAL;
    wt = hal_win_wide(tmp_path);
    wf = hal_win_wide(final_path);
    if (!wt || !wf) { free(wt); free(wf); return GPTPS_E_NOMEM; }
    h = CreateFileW(wt, GENERIC_WRITE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL,
                    OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h != INVALID_HANDLE_VALUE) {
        BOOL flushed = FlushFileBuffers(h);
        DWORD e = flushed ? 0 : GetLastError();
        CloseHandle(h);
        if ((flushed || e == ERROR_INVALID_FUNCTION || e == ERROR_NOT_SUPPORTED) &&
            MoveFileExW(wt, wf, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
            st = GPTPS_OK;
    }
    free(wt); free(wf);
    return st;
}

/* A new file inherits its directory's ACL, as the target did; opened with no
 * sharing, so no other handle - anyone's - can be had on it until it is closed. */
FILE *gptps_hal_open_private(const char *path)
{
    HANDLE h;
    int fd;
    FILE *f;
    wchar_t *w;
    if (!path || !(w = hal_win_wide(path))) return NULL;   /* UTF-8, else ANSI: as atomic_replace */
    if (!DeleteFileW(w) && GetLastError() != ERROR_FILE_NOT_FOUND) { free(w); return NULL; }
    h = CreateFileW(w, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    if (h == INVALID_HANDLE_VALUE) { free(w); return NULL; }
    fd = _open_osfhandle((intptr_t)h, _O_WRONLY | _O_BINARY);
    if (fd < 0) { CloseHandle(h); DeleteFileW(w); free(w); return NULL; }
    f = _fdopen(fd, "wb");
    if (!f) { _close(fd); DeleteFileW(w); }
    free(w);
    return f;
}

#else
/* The Win32 backend compiles to nothing on POSIX (hal_posix.c is used). ISO C forbids an empty
 * translation unit (-pedantic), so one file-scope typedef keeps this one non-empty: a
 * typedef has no linkage and emits no code or symbol. */
typedef int gptps_hal_win_not_this_platform;
#endif /* _WIN32 */
