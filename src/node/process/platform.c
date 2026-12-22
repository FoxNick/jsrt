#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <uv.h>
#include "process.h"

#ifdef _WIN32
#include <direct.h>
#include <io.h>
#define PATH_MAX 260
#else
#include <errno.h>
#include <limits.h>
#endif

// Platform-specific implementations

#ifdef _WIN32
// Windows implementation of getppid()
static int jsrt_getppid_win32(void) {
  HANDLE hSnapshot = CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0);
  if (hSnapshot == INVALID_HANDLE_VALUE) {
    return 0;
  }

  PROCESSENTRY32 pe32;
  pe32.dwSize = sizeof(PROCESSENTRY32);
  DWORD currentPID = GetCurrentProcessId();
  DWORD parentPID = 0;

  if (Process32First(hSnapshot, &pe32)) {
    do {
      if (pe32.th32ProcessID == currentPID) {
        parentPID = pe32.th32ParentProcessID;
        break;
      }
    } while (Process32Next(hSnapshot, &pe32));
  }

  CloseHandle(hSnapshot);
  return (int)parentPID;
}

// Windows implementation of gettimeofday()
static int jsrt_gettimeofday_win32(struct timeval* tv, void* tz) {
  if (!tv)
    return -1;

  FILETIME ft;
  GetSystemTimeAsFileTime(&ft);

  unsigned __int64 time = ((unsigned __int64)ft.dwHighDateTime << 32) | ft.dwLowDateTime;
  time /= 10;                    // Convert to microseconds
  time -= 11644473600000000ULL;  // Convert to Unix epoch

  tv->tv_sec = (long)(time / 1000000UL);
  tv->tv_usec = (long)(time % 1000000UL);
  return 0;
}

// Windows implementation of getcwd()
static char* jsrt_getcwd_win32(char* buf, size_t size) {
  if (!buf || size == 0) {
    return NULL;
  }

  char* result = _getcwd(buf, (int)size);
  if (result) {
    // Convert backslashes to forward slashes for consistency
    for (char* p = result; *p; p++) {
      if (*p == '\\') {
        *p = '/';
      }
    }
  }
  return result;
}

// Windows implementation of chdir()
static int jsrt_chdir_win32(const char* path) {
  return _chdir(path);
}

#endif  // _WIN32

// Cross-platform wrapper functions

int jsrt_process_getpid(void) {
#ifdef _WIN32
  return (int)GetCurrentProcessId();
#else
  return getpid();
#endif
}

int jsrt_process_getppid(void) {
#ifdef _WIN32
  return jsrt_getppid_win32();
#else
  return getppid();
#endif
}

int jsrt_process_gettimeofday(struct timeval* tv, void* tz) {
#ifdef _WIN32
  return jsrt_gettimeofday_win32(tv, tz);
#else
  return gettimeofday(tv, tz);
#endif
}

// Cached cwd: getcwd() is a syscall whose cost is platform-dependent (on
// proot/Android it can be ~270us). Node.js caches cwd in-process and refreshes
// it only on chdir(); mirror that.
//
// The cache is PROCESS-wide, not thread-local: chdir() is a process-scope
// syscall, so every thread observes the new directory. A per-thread cache
// returned a stale cwd to any thread that had not called chdir() itself
// (reproduced: a worker chdir'd to /tmp/b while the main thread kept reporting
// /tmp/a). Concurrency: a mutex guards the cache, and a generation counter lets
// a reader detect that a concurrent chdir invalidated its copy.
// Empty string means "not cached" (a valid cwd is never empty).
#define JSRT_CWD_CACHE_SIZE 4096
static char s_cwd_cache[JSRT_CWD_CACHE_SIZE] = "";
static uv_mutex_t s_cwd_mutex;
static uv_once_t s_cwd_mutex_once = UV_ONCE_INIT;
static uint64_t s_cwd_generation = 0; /* bumped by invalidate under the mutex */

static void cwd_mutex_init(void) {
  uv_mutex_init(&s_cwd_mutex);
}

static void cwd_lock(void) {
  uv_once(&s_cwd_mutex_once, cwd_mutex_init);
  uv_mutex_lock(&s_cwd_mutex);
}

static void cwd_unlock(void) {
  uv_mutex_unlock(&s_cwd_mutex);
}

void jsrt_process_invalidate_cwd_cache(void) {
  cwd_lock();
  s_cwd_cache[0] = '\0';
  s_cwd_generation++;
  cwd_unlock();
}

// Copy the cached cwd into `buf` when valid. Returns 1 on a cache hit.
static int cwd_cache_read(char* buf, size_t size, uint64_t* generation_out) {
  int hit = 0;
  cwd_lock();
  if (s_cwd_cache[0] != '\0') {
    size_t len = strlen(s_cwd_cache);
    if (len + 1 <= size) {
      memcpy(buf, s_cwd_cache, len + 1);
      hit = 1;
    }
  }
  if (generation_out) *generation_out = s_cwd_generation;
  cwd_unlock();
  return hit;
}

// Store `result` in the cache unless a concurrent chdir invalidated it while
// getcwd() was running.
static void cwd_cache_write(const char* result, uint64_t generation) {
  if (!result || result[0] == '\0') return;
  size_t len = strlen(result);
  if (len >= sizeof(s_cwd_cache)) return;
  cwd_lock();
  if (s_cwd_generation == generation) {
    memcpy(s_cwd_cache, result, len + 1);
  }
  cwd_unlock();
}

char* jsrt_process_getcwd(char* buf, size_t size) {
  uint64_t generation = 0;
  if (cwd_cache_read(buf, size, &generation)) {
    return buf;
  }
#ifdef _WIN32
  char* result = jsrt_getcwd_win32(buf, (int)size);
#else
  char* result = getcwd(buf, size);
  if (result == NULL) {
    // Android sandbox: getcwd() may fail with ENOENT when the current
    // directory has been deleted or is inaccessible. Fall back to /proc/self/cwd.
    ssize_t len = readlink("/proc/self/cwd", buf, size - 1);
    if (len > 0) {
      buf[len] = '\0';
      result = buf;
    }
    // Final fallback: return empty string instead of NULL to avoid crashes
    else if (size > 0) {
      buf[0] = '\0';
      return buf;
    }
  }
#endif
  cwd_cache_write(result, generation);
  return result;
}

int jsrt_process_chdir(const char* path) {
#ifdef _WIN32
  int result = jsrt_chdir_win32(path);
#else
  int result = chdir(path);
#endif
  if (result == 0) {
    jsrt_process_invalidate_cwd_cache();  // invalidate cached cwd on chdir
  }
  return result;
}

const char* jsrt_process_platform(void) {
#ifdef _WIN32
  return "win32";
#elif defined(__APPLE__)
  return "darwin";
#elif defined(__linux__)
  return "linux";
#elif defined(__FreeBSD__)
  return "freebsd";
#elif defined(__OpenBSD__)
  return "openbsd";
#elif defined(__NetBSD__)
  return "netbsd";
#elif defined(__sun)
  return "sunos";
#else
  return "unknown";
#endif
}

const char* jsrt_process_arch(void) {
#if defined(__x86_64__) || defined(_M_X64)
  return "x64";
#elif defined(__i386__) || defined(_M_IX86)
  return "ia32";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__arm__) || defined(_M_ARM)
  return "arm";
#elif defined(__mips__)
  return "mips";
#elif defined(__mips64__)
  return "mips64";
#elif defined(__powerpc64__)
  return "ppc64";
#elif defined(__powerpc__)
  return "ppc";
#elif defined(__s390x__)
  return "s390x";
#elif defined(__s390__)
  return "s390";
#else
  return "unknown";
#endif
}

void jsrt_process_init_platform(void) {
  // Platform-specific initialization if needed
  // Currently no initialization required
}