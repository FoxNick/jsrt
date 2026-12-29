/* android_glibc_compat.c - glibc compatibility entry points for Android.
 *
 * The prebuilt engine archive (deps/quickjs-turbo/lib/<abi>/libqjs.a) is
 * built against glibc and references the glibc 2.38+ hardened / ISO C23
 * entry points. Android bionic only provides the classic strtol() and
 * printf() forms, so the engine archive cannot be linked as-is.
 *
 * Only the entry points that bionic really lacks are defined here, and
 * they are weak: bionic already exports __snprintf_chk, __vsnprintf_chk
 * and __memcpy_chk, and overriding those (they are part of bionic's
 * fortify machinery) breaks the runtime with a SIGSEGV.
 *
 * This file is linked directly into the jsrt executable (before the
 * archives) so the definitions are visible when the engine archive is
 * scanned on the link line. Inside the static core library they would
 * not be pulled in at that point.
 */
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

__attribute__((weak)) long __isoc23_strtol(const char* s, char** end, int base) {
    return strtol(s, end, base);
}
__attribute__((weak)) long long __isoc23_strtoll(const char* s, char** end, int base) {
    return strtoll(s, end, base);
}
__attribute__((weak)) unsigned long __isoc23_strtoul(const char* s, char** end, int base) {
    return strtoul(s, end, base);
}
__attribute__((weak)) unsigned long long __isoc23_strtoull(const char* s, char** end, int base) {
    return strtoull(s, end, base);
}

__attribute__((weak)) int __printf_chk(int flag, const char* fmt, ...) {
    (void)flag;
    va_list ap;
    va_start(ap, fmt);
    int r = vprintf(fmt, ap);
    va_end(ap);
    return r;
}

__attribute__((weak)) int __fprintf_chk(int flag, FILE* stream, const char* fmt, ...) {
    (void)flag;
    va_list ap;
    va_start(ap, fmt);
    int r = vfprintf(stream, fmt, ap);
    va_end(ap);
    return r;
}

__attribute__((weak)) char* __realpath_chk(const char* path, char* resolved, size_t resolvedlen) {
    (void)resolvedlen;
    return realpath(path, resolved);
}

/* bionic exposes errno as (*__errno()); glibc's __errno_location() has to
 * return that very slot, so forward to the libc accessor instead of
 * taking the address of the macro-expanded lvalue. */
__attribute__((weak)) int* __errno_location(void) {
    return __errno();
}
