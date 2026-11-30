/*
 * free_guard.c - Android "Pointer tag was truncated" interposer
 *
 * Wraps free() AND realloc(), records the last 128 operations (kind + pointer
 * + size + return addresses) into a static ring buffer. On crash the ring is
 * dumped via write(2) only (async-signal-safe).
 *
 * Guards against a corrupted pointer being passed to free/realloc:
 * on Android 64-bit a valid heap pointer has bits [55:48] == 0. A value whose
 * bits [55:48] are nonzero (e.g. 0x66667b755c2d7d31, whose bytes are ASCII
 * from a JS source string) is DATA misused as a pointer. Such pointers are
 * intercepted (never passed to the allocator), reported immediately with an
 * 3-deep return-address stack and the pointer value's own bytes.
 *
 * ROOT CAUSE these BAD PTRs exposed (fixed in src/node/http/http_parser.c):
 * JSHttpConnection was freed by a double cleanup_connection() call (its raw
 * pointer is registered on both the socket 'data' and 'close' handlers). After
 * free, Scudo reused the chunk for HTTP text (JS regex/source bytes), so the
 * second cleanup freed those ASCII "pointers" (current_header_field/value,
 * url_buffer, body_buffer) and passed an ASCII uv_timer_t* to uv_timer_stop.
 * Fix: a lifecycle magic guards cleanup idempotency and every raw-pointer
 * callback entry. Keep this interposer as a harmless safety net.
 *
 * Built with -Wl,--wrap=free -Wl,--wrap=realloc.
 */
#include <stdint.h>
#include <stddef.h>
#include <unistd.h>

/* The --wrap interposers are only linked on Android (see CMakeLists.txt).
 * On non-Android hosts there is no __real_* symbol, so guard these declarations
 * and the __wrap_* definitions below with __ANDROID__. The dump function stays
 * compiled on all platforms (its ring is simply empty off-Android). */
#if defined(__ANDROID__)
extern void __real_free(void* ptr);
extern void* __real_realloc(void* ptr, size_t size);
#endif

#define FG_N 128
#define FG_DEPTH 3
typedef struct {
  uint8_t  kind;      /* 'F' free, 'R' realloc, 'B' bad pointer intercepted */
  uint8_t  pad[7];
  uintptr_t ptr;
  size_t   size;
  uintptr_t ret[FG_DEPTH];
} fg_rec_t;

static fg_rec_t g_ring[FG_N];
static volatile unsigned int g_seq = 0;
static volatile unsigned int g_bad = 0;

static void fg_puts(const char* s) {
  size_t n = 0;
  while (s[n]) n++;
  (void)write(2, s, n);
}
static void fg_hex(uintptr_t v) {
  char buf[34];
  const char hx[] = "0123456789abcdef";
  int i = 0;
  buf[i++] = '0';
  buf[i++] = 'x';
  int started = 0;
  for (int sh = (int)(sizeof(uintptr_t) * 8) - 4; sh >= 0; sh -= 4) {
    unsigned d = (unsigned)((v >> sh) & 0xf);
    if (d || started || sh == 0) { buf[i++] = hx[d]; started = 1; }
  }
  (void)write(2, buf, (size_t)i);
}
static void fg_uint(unsigned int v) {
  char buf[16];
  int i = 0;
  if (v == 0) buf[i++] = '0';
  else {
    char t[16]; int j = 0;
    while (v > 0) { t[j++] = (char)('0' + v % 10); v /= 10; }
    while (j > 0) buf[i++] = t[--j];
  }
  (void)write(2, buf, (size_t)i);
}
static void fg_byte(unsigned char b) {
  char buf[2];
  const char hx[] = "0123456789abcdef";
  buf[0] = hx[b >> 4];
  buf[1] = hx[b & 0xf];
  (void)write(2, buf, 2);
}

/* Android 64-bit: bits[55:48] of a valid user pointer are always 0. */
static inline int fg_bad_ptr(uintptr_t p) {
  if (!p) return 0;                       /* free(NULL) is fine */
  return (((p >> 48) & 0xffu) != 0);       /* data mistaken for a pointer */
}

static inline void fg_capture_rets(uintptr_t* ret) {
  /* __builtin_return_address with a literal constant arg is required; use a
   * fixed unrolled sequence instead of a loop (GCC/Clang need constants). */
  ret[0] = (uintptr_t)__builtin_return_address(0);
  ret[1] = (uintptr_t)__builtin_return_address(1);
  ret[2] = (uintptr_t)__builtin_return_address(2);
}

static inline void fg_record(uint8_t kind, void* ptr, size_t size,
                             const uintptr_t* ret) {
  unsigned int seq = __atomic_add_fetch(&g_seq, 1, __ATOMIC_RELAXED);
  fg_rec_t* r = &g_ring[seq % FG_N];
  r->kind = kind;
  r->ptr  = (uintptr_t)ptr;
  r->size = size;
  for (int i = 0; i < FG_DEPTH; i++) r->ret[i] = ret[i];
}

/* Print full context for a bad pointer, immediately (before any abort).
 *
 * IMPORTANT: never dereference `p`. A bad pointer here is literally JS source
 * bytes misused as an address (e.g. 0x667b755c2d7d31 == "1}-\\u{f"), so
 * reading *(char*)p is itself a guaranteed SIGSEGV. The misused DATA is the
 * pointer VALUE's own bytes, which we can print safely from the stack slot.
 */
static void fg_report_bad(char op, uintptr_t p, const uintptr_t* ret) {
  unsigned int c = __atomic_add_fetch(&g_bad, 1, __ATOMIC_RELAXED);
  if (c > 8) return;                      /* avoid log flooding */
  fg_puts("\n[free_guard] === INTERCEPTED BAD PTR in ");
  fg_puts(op == 'R' ? "realloc" : "free");
  fg_puts(" ===\n  ptr="); fg_hex(p);
  /* stack FIRST: this is the key to locating the caller, print it before any
   * other verbose section so logcat truncation cannot lose it. */
  fg_puts("\n  stack(3 deep):\n");
  for (int i = 0; i < FG_DEPTH; i++) {
    fg_puts("    #"); fg_uint((unsigned int)i); fg_puts(" "); fg_hex(ret[i]);
    fg_puts("\n");
  }
  /* The pointer VALUE itself is the misused ASCII data. Print p's own bytes
   * (a stack local) -- SAFE, no memory access through the bad address. */
  fg_puts("  data-as-ptr bytes (of p itself, safe):");
  {
    const unsigned char* b = (const unsigned char*)&p;
    for (int i = 0; i < (int)sizeof(uintptr_t); i++) { fg_puts(" "); fg_byte(b[i]); }
    fg_puts("  |");
    for (int i = 0; i < (int)sizeof(uintptr_t); i++) {
      unsigned char ch = b[i];
      char one[2] = { (ch >= 32 && ch < 127) ? (char)ch : '.', 0 };
      fg_puts(one);
    }
    fg_puts("|\n");
  }
  fg_puts("[free_guard] === END BAD PTR ===\n");
}

#if defined(__ANDROID__)
void __wrap_free(void* ptr) {
  uintptr_t p = (uintptr_t)ptr;
  uintptr_t ret[FG_DEPTH];
  fg_capture_rets(ret);
  if (fg_bad_ptr(p)) {
    fg_record('B', ptr, 0, ret);
    fg_report_bad('F', p, ret);
    return;                               /* never free a data pointer */
  }
  fg_record('F', ptr, 0, ret);
  __real_free(ptr);
}

void* __wrap_realloc(void* ptr, size_t size) {
  uintptr_t p = (uintptr_t)ptr;
  uintptr_t ret[FG_DEPTH];
  fg_capture_rets(ret);
  if (fg_bad_ptr(p)) {
    fg_record('B', ptr, size, ret);
    fg_report_bad('R', p, ret);
    return __real_realloc(NULL, size);    /* fresh block instead of bogus realloc */
  }
  fg_record('R', ptr, size, ret);
  return __real_realloc(ptr, size);
}
#endif /* __ANDROID__ */

void jsrt_free_guard_dump(void) {
  unsigned int seq = __atomic_load_n(&g_seq, __ATOMIC_RELAXED);
  unsigned int n = seq < FG_N ? seq : FG_N;
  unsigned int start = seq - n;
  fg_puts("\n=== LAST ALLOC OPS (F=free R=realloc B=BAD intercepted) ===\n");
  for (unsigned int k = 0; k < n; k++) {
    fg_rec_t* r = &g_ring[(start + k) % FG_N];
    fg_puts("  ");
    fg_puts(r->kind == 'R' ? "realloc#" : (r->kind == 'B' ? "BADPTR #" : "free   #"));
    fg_uint(start + k);
    fg_puts(" ptr="); fg_hex(r->ptr);
    fg_puts(" size="); fg_hex(r->size);
    fg_puts(" ret0="); fg_hex(r->ret[0]);
    fg_puts(" ret1="); fg_hex(r->ret[1]);
    fg_puts("\n");
  }
  fg_puts("=== END LAST ALLOC OPS ===\n");
}
