/*
 * android_api21_stubs.c - Stub implementations for Android API 21:
 *   - preadv / pwritev          (added in API 24, used by fs_sync_fd.c
 *                                for scatter/gather I/O; implemented via
 *                                direct syscall for API 21 compatibility)
 *
 * NOTE: getifaddrs/freeifaddrs weak stubs were REMOVED. libuv's
 * src/unix/android-ifaddrs.c already provides a strong, fully functional
 * netlink-based implementation. The weak stub used to return -1 with
 * *ifap=NULL; because it lived in libjsrtcore.a which is scanned before
 * libuv.a at link time, the linker resolved getifaddrs to the weak stub and
 * discarded libuv's real implementation. Result: uv_interface_addresses()
 * always failed, os.networkInterfaces() returned {}, and drpy-node could
 * only print "LAN: Not available" / localhost instead of the real LAN IP.
 */
#include <net/if.h>
#include <stdint.h>
#include <stdlib.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <unistd.h>

/* preadv/pwritev: implement via direct syscall for API 21.
 * __NR_preadv and __NR_pwritev are defined in the NDK's syscall headers
 * for all architectures, even though the libc wrapper functions are
 * only available in API 24+.
 *
 * On 32-bit targets the kernel syscall ABI takes the 64-bit offset as two
 * 32-bit words (low, high); passing a single off_t argument is wrong there.
 * On 64-bit targets a single 64-bit argument is correct. */
ssize_t preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
#if defined(__LP64__) || defined(__aarch64__) || defined(__x86_64__)
    return syscall(__NR_preadv, fd, iov, iovcnt, offset);
#else
    uint32_t lo = (uint32_t)(offset & 0xffffffffULL);
    uint32_t hi = (uint32_t)((uint64_t)offset >> 32);
    return syscall(__NR_preadv, fd, iov, iovcnt, lo, hi);
#endif
}

ssize_t pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
#if defined(__LP64__) || defined(__aarch64__) || defined(__x86_64__)
    return syscall(__NR_pwritev, fd, iov, iovcnt, offset);
#else
    uint32_t lo = (uint32_t)(offset & 0xffffffffULL);
    uint32_t hi = (uint32_t)((uint64_t)offset >> 32);
    return syscall(__NR_pwritev, fd, iov, iovcnt, lo, hi);
#endif
}

/* malloc_trim: glibc-only allocator hint used by quickjs-turbo 0.17 NG
 * (js_shared_source_unlink_and_free / __JS_EvalInternal). Bionic has no
 * malloc_trim. The turbo engine calls it purely as a heap-reclaim hint; a
 * no-op is semantically safe (memory is still freed by free()). Provide a
 * weak stub so the glibc-built prebuilt libqjs.a links cleanly on Android. */
#include <stddef.h>
__attribute__((weak)) int malloc_trim(size_t pad) {
    (void)pad;
    return 0;
}

/* glibc 2.38+ hardened / ISO C23 entry points referenced by the glibc-built
 * prebuilt libqjs.a. Android bionic provides only the classic strtol() and
 * printf() forms, so the engine archive fails to link on Android without
 * these wrappers.
 *
 * The same prebuilt engine archive is used for every Android ABI, so the
 * wrappers are provided for all of them (arm64-v8a included - the arm64
 * build previously relied on an out-of-tree shim object that was injected
 * through CMAKE_EXE_LINKER_FLAGS and therefore was not reproducible).
 *
 * The fortified entry points keep the bounds argument but the plain libc
 * call already enforces the same limit, so the extra argument is only
 * forwarded where bionic actually offers the checked variant. */

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>

/* The glibc compatibility entry points that the prebuilt engine archive
 * references live in src/android_glibc_compat.c, which is linked directly
 * into the executable. See that file for the details. */
