#include "microtask.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdlib.h>

#include "../util/debug.h"

// Microtask callback wrapper function
static JSValue microtask_job_func(JSContext* ctx, int argc, JSValueConst* argv) {
  // 回调作为第一个参数传入。JS_EnqueueJob 内部已 js_dup 参数，且
  // JS_ExecutePendingJob 在执行后会对每个 argv[i] 调用 JS_FreeValue，
  // 因此这里绝不能再 Free argv[0]（否则 double-free）。
  if (argc > 0 && JS_IsFunction(ctx, argv[0])) {
    JSValue result = JS_Call(ctx, argv[0], JS_UNDEFINED, 0, NULL);
    if (JS_IsException(result)) {
      // 消费异常，避免未处理的 rejection 状态泄漏（microtask 不应向外抛）
      JSValue exc = JS_GetException(ctx);
      JS_FreeValue(ctx, exc);
      JSRT_Debug("Microtask threw an exception");
    }
    JS_FreeValue(ctx, result);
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