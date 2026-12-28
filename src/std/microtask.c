#include "microtask.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdlib.h>

#include "../util/debug.h"

// Microtask callback wrapper function
//
// The callback is passed as the first argument. JS_EnqueueJob internally
// js_dup()s the arguments, and JS_ExecutePendingJob calls JS_FreeValue() on
// each argv[i] after execution, so argv[0] must never be freed here.
//
// The call result is returned verbatim. When the callback throws, QuickJS
// keeps the pending exception in the context and JS_ExecutePendingJob()
// returns -1, which lets JSRT_RuntimeRunTicket() route the error through
// process 'uncaughtException' (Node semantics).
//
// Swallowing the exception here (the previous behaviour) made a throwing
// queueMicrotask callback completely silent: no uncaughtException event, no
// stack trace, and a zero exit code.
static JSValue microtask_job_func(JSContext* ctx, int argc, JSValueConst* argv) {
  if (argc > 0 && JS_IsFunction(ctx, argv[0])) {
    return JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);
  }
  return JS_UNDEFINED;
}

static JSValue js_queue_microtask(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "queueMicrotask requires 1 argument");
  }

  if (!JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "queueMicrotask argument must be a function");
  }

  // JS_EnqueueJob 内部会对 argv[i] 做 js_dup 接管，无需预先 Dup；
  // 直接传 argv[0]，避免多出一份永不释放的引用。
  JSValueConst job_args[] = {argv[0]};
  int result = JS_EnqueueJob(ctx, microtask_job_func, 1, job_args);

  if (result < 0) {
    return JS_ThrowInternalError(ctx, "Failed to enqueue microtask");
  }

  return JS_UNDEFINED;
}

void JSRT_RuntimeSetupStdMicrotask(JSRT_Runtime* rt) {
  JSRT_Debug("JSRT_RuntimeSetupStdMicrotask: initializing queueMicrotask");

  // Add queueMicrotask as global function
  JS_SetPropertyStr(rt->ctx, rt->global, "queueMicrotask",
                    JS_NewCFunction(rt->ctx, js_queue_microtask, "queueMicrotask", 1));

  JSRT_Debug("queueMicrotask setup completed");
}