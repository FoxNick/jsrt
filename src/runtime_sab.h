#ifndef __JSRT_RUNTIME_SAB_H__
#define __JSRT_RUNTIME_SAB_H__

#include <quickjs.h>

/* Install the process-wide SharedArrayBuffer allocator/dup/free callbacks on a
 * runtime. The backing allocation carries an atomic refcount header so a SAB
 * can be shared across runtimes/threads (workers) safely. Borrowed from
 * txiki.js (saghul/txiki.js) src/vm.c. Call once per runtime at creation. */
void jsrt_sab_setup(JSRuntime* rt);

/* Release one embedder-side SAB reference (pairs with the sab_dup performed
 * when a message carrying this SAB was produced). Used when a queued message
 * is consumed or dropped. ptr is the SAB data pointer (buf). */
void jsrt_sab_release_ptr(void* ptr);

/* Add one embedder-side SAB reference (called when producing a message that
 * carries this SAB; pairs with jsrt_sab_release_ptr when the message is freed). */
void jsrt_sab_dup_ptr(void* ptr);

#endif
