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
#include <stdlib.h>
#include <sys/uio.h>
#include <sys/syscall.h>
#include <unistd.h>

/* preadv/pwritev: implement via direct syscall for API 21.
 * __NR_preadv and __NR_pwritev are defined in the NDK's syscall headers
 * for all architectures, even though the libc wrapper functions are
 * only available in API 24+. */
ssize_t preadv(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    return syscall(__NR_preadv, fd, iov, iovcnt, offset);
}

ssize_t pwritev(int fd, const struct iovec* iov, int iovcnt, off_t offset) {
    return syscall(__NR_pwritev, fd, iov, iovcnt, offset);
}
