/**
 * WASI Constants
 *
 * Standard WASI preview1 constants (errno, filetype, rights, flags).
 * Replaces WAMR's platform_wasi_types.h for engine-independent WASI support.
 *
 * Values from WASI preview1 specification:
 * https://github.com/WebAssembly/WASI/blob/main/phases/snapshot/witx/typenames.witx
 */

#ifndef JSRT_WASI_CONSTANTS_H
#define JSRT_WASI_CONSTANTS_H

#include <stdint.h>

/* --- Errno codes --- */
#define __WASI_ESUCCESS        0
#define __WASI_E2BIG           1
#define __WASI_EACCES          2
#define __WASI_EADDRINUSE      3
#define __WASI_EADDRNOTAVAIL   4
#define __WASI_EAFNOSUPPORT    5
#define __WASI_EAGAIN          6
#define __WASI_EALREADY        7
#define __WASI_EBADF           8
#define __WASI_EBADMSG         9
#define __WASI_EBUSY           10
#define __WASI_ECANCELED       11
#define __WASI_ECHILD          12
#define __WASI_ECONNABORTED    13
#define __WASI_ECONNREFUSED    14
#define __WASI_ECONNRESET      15
#define __WASI_EDEADLK         16
#define __WASI_EDESTADDRREQ    17
#define __WASI_EDOM            18
#define __WASI_EDQUOT          19
#define __WASI_EEXIST          20
#define __WASI_EFAULT          21
#define __WASI_EFBIG           22
#define __WASI_EHOSTUNREACH    23
#define __WASI_EIDRM           24
#define __WASI_EILSEQ          25
#define __WASI_EINPROGRESS     26
#define __WASI_EINTR           27
#define __WASI_EINVAL          28
#define __WASI_EIO             29
#define __WASI_EISCONN         30
#define __WASI_EISDIR          31
#define __WASI_ELOOP           32
#define __WASI_EMFILE          33
#define __WASI_EMLINK          34
#define __WASI_EMSGSIZE        35
#define __WASI_EMULTIHOP       36
#define __WASI_ENAMETOOLONG    37
#define __WASI_ENETDOWN        38
#define __WASI_ENETRESET       39
#define __WASI_ENETUNREACH     40
#define __WASI_ENFILE          41
#define __WASI_ENOBUFS         42
#define __WASI_ENODEV          43
#define __WASI_ENOENT          44
#define __WASI_ENOEXEC         45
#define __WASI_ENOLCK          46
#define __WASI_ENOLINK         47
#define __WASI_ENOMEM          48
#define __WASI_ENOMSG          49
#define __WASI_ENOPROTOOPT     50
#define __WASI_ENOSPC          51
#define __WASI_ENOSYS          52
#define __WASI_ENOTCONN        53
#define __WASI_ENOTDIR         54
#define __WASI_ENOTEMPTY       55
#define __WASI_ENOTRECOVERABLE 56
#define __WASI_ENOTSOCK        57
#define __WASI_ENOTSUP         58
#define __WASI_ENOTTY          59
#define __WASI_ENXIO           60
#define __WASI_EOVERFLOW       61
#define __WASI_EOWNERDEAD      62
#define __WASI_EPERM           63
#define __WASI_EPIPE           64
#define __WASI_EPROTO          65
#define __WASI_EPROTONOSUPPORT 66
#define __WASI_EPROTOTYPE      67
#define __WASI_ERANGE          68
#define __WASI_EROFS           69
#define __WASI_ESPIPE          70
#define __WASI_ESRCH           71
#define __WASI_ESTALE          72
#define __WASI_ETIMEDOUT       73
#define __WASI_ETXTBSY         74
#define __WASI_EXDEV           75
#define __WASI_ENOTCAPABLE     76

/* --- Filetype codes --- */
#define __WASI_FILETYPE_UNKNOWN          0
#define __WASI_FILETYPE_BLOCK_DEVICE     1
#define __WASI_FILETYPE_CHARACTER_DEVICE 2
#define __WASI_FILETYPE_DIRECTORY        3
#define __WASI_FILETYPE_REGULAR_FILE     4
#define __WASI_FILETYPE_SOCKET_DGRAM     5
#define __WASI_FILETYPE_SOCKET_STREAM    6
#define __WASI_FILETYPE_SYMBOLIC_LINK    7

/* --- File descriptor flags --- */
#define __WASI_FDFLAG_APPEND   (1 << 0)
#define __WASI_FDFLAG_DSYNC    (1 << 1)
#define __WASI_FDFLAG_NONBLOCK (1 << 2)
#define __WASI_FDFLAG_RSYNC    (1 << 3)
#define __WASI_FDFLAG_SYNC     (1 << 4)

/* --- Open flags --- */
#define __WASI_O_CREAT     (1 << 0)
#define __WASI_O_DIRECTORY (1 << 1)
#define __WASI_O_EXCL      (1 << 2)
#define __WASI_O_TRUNC     (1 << 3)

/* --- Lookup flags --- */
#define __WASI_LOOKUP_SYMLINK_FOLLOW   0
#define __WASI_LOOKUP_SYMLINK_NOFOLLOW 1

/* --- Preopentype --- */
#define __WASI_PREOPENTYPE_DIR 0

/* --- Rights (fdflags) --- */
/* FD rights */
#define __WASI_RIGHT_FD_DATASYNC          (1ULL << 0)
#define __WASI_RIGHT_FD_READ              (1ULL << 1)
#define __WASI_RIGHT_FD_SEEK              (1ULL << 2)
#define __WASI_RIGHT_FD_FDSTAT_SET_FLAGS  (1ULL << 3)
#define __WASI_RIGHT_FD_SYNC              (1ULL << 4)
#define __WASI_RIGHT_FD_TELL              (1ULL << 5)
#define __WASI_RIGHT_FD_WRITE             (1ULL << 6)
#define __WASI_RIGHT_FD_ADVISE            (1ULL << 7)
#define __WASI_RIGHT_FD_ALLOCATE          (1ULL << 8)
#define __WASI_RIGHT_PATH_CREATE_DIRECTORY (1ULL << 9)
#define __WASI_RIGHT_PATH_CREATE_FILE     (1ULL << 10)
#define __WASI_RIGHT_PATH_LINK_SOURCE     (1ULL << 11)
#define __WASI_RIGHT_PATH_LINK_TARGET     (1ULL << 12)
#define __WASI_RIGHT_PATH_OPEN            (1ULL << 13)
#define __WASI_RIGHT_FD_READDIR           (1ULL << 14)
#define __WASI_RIGHT_PATH_READLINK        (1ULL << 15)
#define __WASI_RIGHT_PATH_RENAME_SOURCE   (1ULL << 16)
#define __WASI_RIGHT_PATH_RENAME_TARGET   (1ULL << 17)
#define __WASI_RIGHT_PATH_FILESTAT_GET    (1ULL << 18)
#define __WASI_RIGHT_PATH_FILESTAT_SET_SIZE    (1ULL << 19)
#define __WASI_RIGHT_PATH_FILESTAT_SET_TIMES   (1ULL << 20)
#define __WASI_RIGHT_FD_FILESTAT_GET      (1ULL << 21)
#define __WASI_RIGHT_FD_FILESTAT_SET_SIZE (1ULL << 22)
#define __WASI_RIGHT_FD_FILESTAT_SET_TIMES (1ULL << 23)
#define __WASI_RIGHT_PATH_SYMLINK         (1ULL << 24)
#define __WASI_RIGHT_PATH_UNLINK_FILE     (1ULL << 25)
#define __WASI_RIGHT_PATH_REMOVE_DIRECTORY (1ULL << 26)
#define __WASI_RIGHT_POLL_FD_READWRITE    (1ULL << 27)
#define __WASI_RIGHT_SOCK_SHUTDOWN        (1ULL << 28)

/* --- Clock IDs --- */
#define __WASI_CLOCK_REALTIME           0
#define __WASI_CLOCK_MONOTONIC          1
#define __WASI_CLOCK_PROCESS_CPUTIME_ID 2
#define __WASI_CLOCK_THREAD_CPUTIME_ID  3

/* --- Whence --- */
#define __WASI_WHENCE_SET 0
#define __WASI_WHENCE_CUR 1
#define __WASI_WHENCE_END 2

/* --- Size type --- */
typedef uint32_t __wasi_size_t;
typedef uint64_t __wasi_filesize_t;

/* --- Struct types --- */

/* File descriptor statistics */
typedef struct __wasi_fdstat_t {
  uint8_t  fs_filetype;
  uint16_t fs_flags;
  uint64_t fs_rights_base;
  uint64_t fs_rights_inheriting;
} __wasi_fdstat_t;

/* File statistics */
typedef struct __wasi_filestat_t {
  uint64_t dev;
  uint64_t ino;
  uint8_t  filetype;
  uint64_t nlink;
  uint64_t size;
  uint64_t atim;
  uint64_t mtim;
  uint64_t ctim;
} __wasi_filestat_t;

/* Preopen directory entry */
typedef struct __wasi_prestat_t {
  uint8_t  pr_type;
  uint32_t pr_name_len;
} __wasi_prestat_t;

#endif /* JSRT_WASI_CONSTANTS_H */
