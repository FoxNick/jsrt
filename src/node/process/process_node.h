#ifndef JSRT_PROCESS_NODE_H
#define JSRT_PROCESS_NODE_H

#include <quickjs.h>
#include <stdbool.h>

// Process nextTick function - queues callback with extra args for execution in event loop
JSValue js_process_next_tick(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Initialize Node.js specific process functions on the process object
void jsrt_process_node_init(JSContext* ctx, JSValue process_obj);

// Execute exactly one queued nextTick callback
void jsrt_process_execute_next_tick(JSContext* ctx);

// Check if the runtime owning `ctx` has pending nextTick callbacks
bool jsrt_process_has_next_tick(JSContext* ctx);

// Cleanup function for nextTick callbacks.
// `rt` is required because the stored JSValues must be released with
// JS_FreeValueRT(rt, ...) using a valid JSRuntime*. Passing NULL (via
// JS_FreeValue(NULL, ...)) would be invalid.
void jsrt_process_node_cleanup(JSRuntime* rt);

// External function declaration for error dumping
extern void js_std_dump_error(JSContext* ctx);
extern void js_std_dump_error_value(JSContext* ctx, JSValueConst exc);

#endif  // JSRT_PROCESS_NODE_H
