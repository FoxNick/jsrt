/**
 * @file worker_threads.h
 * @brief Node.js worker_threads module interface
 */

#ifndef JSRT_WORKER_THREADS_H
#define JSRT_WORKER_THREADS_H

#include "quickjs.h"

// Initialize worker_threads module namespace
JSValue JSRT_InitNodeWorkerThreads(JSContext* ctx);

// Initialize worker_threads as a CommonJS module
int js_node_worker_threads_init(JSContext* ctx, JSModuleDef* m);

// Tear down all live workers at runtime shutdown: signal terminate, join each
// thread, then release WorkerState / uv handles / JS refs. Must be called after
// JS execution has stopped (no callbacks can touch a Worker object anymore).
void jsrt_worker_threads_cleanup(JSContext* ctx);

// Release this runtime's optional worker recovery bookkeeping. Called by the
// runtime teardown before its memory is released; workers are already joined.
void jsrt_worker_recovery_free(JSContext* ctx);

/* Structured-clone transfer hooks (used by src/std/clone.c). Kept here so
 * clone.c does not need to know the MessagePort internals. Both operate on
 * worker_threads' MessagePort objects, recognized by their "_port" property. */
/* Return 1 if `value` is a transferable MessagePort, else 0. */
int jsrt_port_is_transferable(JSContext* ctx, JSValueConst value);
/* Transfer a MessagePort within the SAME runtime (structuredClone semantics):
 * create a fresh wrapper bound to the same underlying port mailbox, detach the
 * original wrapper (its postMessage no-ops), and return the new wrapper (a
 * strong ref the caller owns). Returns JS_EXCEPTION on failure. */
JSValue jsrt_port_transfer_same_thread(JSContext* ctx, JSValueConst port);

#endif  // JSRT_WORKER_THREADS_H