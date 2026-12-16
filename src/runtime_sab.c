/* runtime_sab.c — SharedArrayBuffer cross-runtime support (borrowed txiki.js)
 *
 * QuickJS-NG serializes SharedArrayBuffer by embedding a pointer to the backing
 * store plus a table of SABs (JSSABTab). For two runtimes to share the same
 * backing memory, the embedder must supply sab_alloc/sab_dup/sab_free callbacks
 * with process-wide, thread-safe refcounting. Without them, SABs are either
 * unusable across runtimes or unsafe (use-after-free when one runtime frees a
 * buffer still referenced by another).
 */
#include "runtime_sab.h"

#include <stdatomic.h>
#include <stdint.h>
#include <stdlib.h>
#include <assert.h>

typedef struct {
  /* 64-bit so buf is 8-byte aligned (required by 64-bit typed arrays). */
  _Atomic(int64_t) ref_count;
  uint8_t buf[0];
} JSRTSABHeader;

static void* jsrt_sab_alloc(void* opaque, size_t size) {
  (void)opaque;
  JSRTSABHeader* sab = (JSRTSABHeader*)malloc(sizeof(*sab) + size);
  if (!sab) return NULL;
  atomic_init(&sab->ref_count, 1);
  return sab->buf;
}

static void jsrt_sab_free(void* opaque, void* ptr) {
  (void)opaque;
  if (!ptr) return;
  JSRTSABHeader* sab = (JSRTSABHeader*)((uint8_t*)ptr - sizeof(JSRTSABHeader));
  int64_t rc = atomic_fetch_sub(&sab->ref_count, 1) - 1;
  assert(rc >= 0);
  if (rc == 0) free(sab);
}

static void jsrt_sab_dup(void* opaque, void* ptr) {
  (void)opaque;
  if (!ptr) return;
  JSRTSABHeader* sab = (JSRTSABHeader*)((uint8_t*)ptr - sizeof(JSRTSABHeader));
  atomic_fetch_add(&sab->ref_count, 1);
}

static const JSSharedArrayBufferFunctions jsrt_sab_funcs = {
    .sab_alloc = jsrt_sab_alloc,
    .sab_free = jsrt_sab_free,
    .sab_dup = jsrt_sab_dup,
    .sab_opaque = NULL,
};

void jsrt_sab_setup(JSRuntime* rt) {
  JS_SetSharedArrayBufferFunctions(rt, &jsrt_sab_funcs);
}

void jsrt_sab_release_ptr(void* ptr) {
  jsrt_sab_free(NULL, ptr);
}

void jsrt_sab_dup_ptr(void* ptr) {
  jsrt_sab_dup(NULL, ptr);
}
