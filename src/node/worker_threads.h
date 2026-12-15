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

#endif  // JSRT_WORKER_THREADS_H