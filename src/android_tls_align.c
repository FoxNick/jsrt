/*
 * Android ARM64 Bionic (API 29+) rejects executables whose PT_TLS segment
 * has p_align < 64 ("executable's TLS segment is underaligned ... needs to
 * be at least 64 for ARM64 Bionic").
 *
 * The turbo engine itself uses emulated TLS (__emutls_*), but C++ runtime
 * statics (libc++_static / libc++abi / BoringSSL) contribute a real TLS
 * block whose natural alignment is only 16, so lld emits PT_TLS p_align=0x10.
 *
 * This TU is compiled with -fno-emulated-tls and defines a 64-byte-aligned
 * real TLS variable. lld merges it into .tbss and raises PT_TLS p_align to
 * 0x40 natively -- no post-link ELF patching needed. Only this TU is switched
 * to real TLS; the turbo engine's emulated-TLS symbols are untouched, so no
 * ABI conflict. jsrt_real_tls_addr() keeps the .tbss contribution from being
 * discarded by --gc-sections.
 */
#include <stddef.h>

/* "retain" marks the section SHF_GNU_RETAIN so --gc-sections keeps it even
 * though no live code references the variable. */
__thread unsigned char jsrt_real_tls_align[64]
    __attribute__((aligned(64), used, retain));

size_t jsrt_real_tls_addr(void) { return (size_t)jsrt_real_tls_align; }
