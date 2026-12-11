/* win32_compat.h
 * Minimal POSIX shims for MinGW/Windows builds of jsrt.
 * Forced-included (-include) only on WIN32. Does not affect other platforms.
 */
#ifndef JSRT_WIN32_COMPAT_H
#define JSRT_WIN32_COMPAT_H

#ifdef _WIN32
#include <stdlib.h>
#include <string.h>
#include <signal.h>
#include <sys/stat.h>

/* setenv(name, value, overwrite): MS CRT has _putenv_s (always overwrites). */
static inline int jsrt_win32_setenv(const char* name, const char* value, int overwrite) {
  if (!overwrite) {
    const char* existing = getenv(name);
    if (existing && *existing) return 0;
  }
  return _putenv_s(name, value);
}
#define setenv jsrt_win32_setenv

/* S_ISSOCK: MS CRT has no socket file type; no socket files on Windows. */
#ifndef S_ISSOCK
#define S_ISSOCK(m) (0)
#endif

/* POSIX signal numbers absent from the MS CRT; used only for the
 * process.signal mapping table, never actually delivered on Windows. */
#ifndef SIGHUP
#define SIGHUP 1
#endif
#ifndef SIGQUIT
#define SIGQUIT 3
#endif
#ifndef SIGTRAP
#define SIGTRAP 5
#endif
#ifndef SIGBUS
#define SIGBUS 7
#endif
#ifndef SIGKILL
#define SIGKILL 9
#endif
#ifndef SIGUSR1
#define SIGUSR1 10
#endif
#ifndef SIGUSR2
#define SIGUSR2 12
#endif
#ifndef SIGPIPE
#define SIGPIPE 13
#endif
#ifndef SIGALRM
#define SIGALRM 14
#endif
#ifndef SIGCHLD
#define SIGCHLD 17
#endif
#ifndef SIGCONT
#define SIGCONT 18
#endif
#ifndef SIGSTOP
#define SIGSTOP 19
#endif
#ifndef SIGTSTP
#define SIGTSTP 20
#endif
#ifndef SIGTTIN
#define SIGTTIN 21
#endif
#ifndef SIGTTOU
#define SIGTTOU 22
#endif
#ifndef SIGURG
#define SIGURG 23
#endif
#ifndef SIGXCPU
#define SIGXCPU 24
#endif
#ifndef SIGXFSZ
#define SIGXFSZ 25
#endif
#ifndef SIGVTALRM
#define SIGVTALRM 26
#endif
#ifndef SIGPROF
#define SIGPROF 27
#endif
#ifndef SIGWINCH
#define SIGWINCH 28
#endif
#ifndef SIGIO
#define SIGIO 29
#endif
#ifndef SIGSYS
#define SIGSYS 31
#endif

/* strndup: POSIX, absent from MinGW CRT. */
static inline char* jsrt_win32_strndup(const char* s, size_t n) {
  size_t len = strnlen(s, n);
  char* p = (char*)malloc(len + 1);
  if (!p) return NULL;
  memcpy(p, s, len);
  p[len] = '\0';
  return p;
}
#define strndup jsrt_win32_strndup

/* strnlen may also be missing on older CRT; provide if absent. */
#ifndef HAVE_STRNLEN
#if defined(__MINGW32__) && !defined(strnlen)
static inline size_t jsrt_win32_strnlen(const char* s, size_t max) {
  size_t i = 0;
  while (i < max && s[i]) i++;
  return i;
}
#define strnlen jsrt_win32_strnlen
#endif
#endif

/* readlink("/proc/self/cwd") fallback: no procfs on Windows, always fail.
 * Call sites use it only as a getcwd() fallback. */
static inline int jsrt_win32_readlink(const char* path, char* buf, size_t bufsiz) {
  (void)path; (void)buf; (void)bufsiz;
  return -1;
}
#define readlink jsrt_win32_readlink

/* clock_gettime: UCRT (llvm-mingw) renamed to clock_gettime64 and older
 * MinGW lacks it entirely. Implement the POSIX clocks via Win32 APIs so the
 * standard name works everywhere. Guarded so a native implementation wins. */
#if !defined(JSRT_WIN32_NATIVE_CLOCK_GETTIME)
#include <time.h>
#include <windows.h>
#ifndef CLOCK_REALTIME
#define CLOCK_REALTIME 0
#endif
#ifndef CLOCK_MONOTONIC
#define CLOCK_MONOTONIC 1
#endif
static inline int jsrt_win32_clock_gettime(int clk, struct timespec* tp) {
  if (!tp) return -1;
  if (clk == CLOCK_REALTIME) {
    FILETIME ft;
    GetSystemTimeAsFileTime(&ft);
    unsigned long long hn = ((unsigned long long)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
    /* FILETIME: 100ns intervals since 1601-01-01; Unix epoch offset 11644473600s. */
    unsigned long long unix_hn = hn - 116444736000000000ULL;
    tp->tv_sec = (long long)(unix_hn / 10000000ULL);
    tp->tv_nsec = (long)((unix_hn % 10000000ULL) * 100);
    return 0;
  }
  /* CLOCK_MONOTONIC and any other id: QueryPerformanceCounter. */
  static LARGE_INTEGER freq = {0};
  static LARGE_INTEGER origin = {0};
  LARGE_INTEGER now;
  if (freq.QuadPart == 0) {
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&origin);
  }
  QueryPerformanceCounter(&now);
  long long ticks = now.QuadPart - origin.QuadPart;
  tp->tv_sec = ticks / freq.QuadPart;
  tp->tv_nsec = (long)(((ticks % freq.QuadPart) * 1000000000LL) / freq.QuadPart);
  return 0;
}
#define clock_gettime jsrt_win32_clock_gettime
#endif

#endif /* _WIN32 */
#endif /* JSRT_WIN32_COMPAT_H */
