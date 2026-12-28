#include "process_node.h"
#include "process.h"
#include "process_state.h"
#include <quickjs.h>
#include <stdlib.h>

#ifdef _WIN32
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 1
#endif
#include <psapi.h>
#else
#include <sys/resource.h>
#include <unistd.h>
#endif

// Process nextTick function - non-static so nodejs.c can delegate to it
JSValue js_process_next_tick(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "nextTick requires a function argument");
  }

  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st) {
    return JS_ThrowInternalError(ctx, "process state unavailable");
  }

  // Expand callback array if needed. Before reallocating, compact any consumed
  // prefix (head > 0) to the front so the backing array can be reused without
  // growing unbounded across drain cycles.
  if (st->next_tick_count >= st->next_tick_capacity) {
    if (st->next_tick_head > 0) {
      size_t live = st->next_tick_count - st->next_tick_head;
      if (live > 0) {
        memmove(st->next_ticks, st->next_ticks + st->next_tick_head, live * sizeof(JSRTProcessNextTick));
      }
      st->next_tick_head = 0;
      st->next_tick_count = live;
    }
    if (st->next_tick_count >= st->next_tick_capacity) {
      size_t new_capacity = st->next_tick_capacity == 0 ? 8 : st->next_tick_capacity * 2;
      JSRTProcessNextTick* new_entries = realloc(st->next_ticks, new_capacity * sizeof(JSRTProcessNextTick));
      if (!new_entries) {
        return JS_ThrowOutOfMemory(ctx);
      }
      st->next_ticks = new_entries;
      st->next_tick_capacity = new_capacity;
    }
  }

  // Store the callback and extra arguments
  JSRTProcessNextTick* entry = &st->next_ticks[st->next_tick_count];
  entry->callback = JS_DupValue(ctx, argv[0]);
  entry->argc = argc - 1;
  if (entry->argc > 0) {
    entry->args = malloc(entry->argc * sizeof(JSValue));
    for (int i = 0; i < entry->argc; i++) {
      entry->args[i] = JS_DupValue(ctx, argv[i + 1]);
    }
  } else {
    entry->args = NULL;
  }
  st->next_tick_count++;

  return JS_UNDEFINED;
}

// Check if there are pending nextTick callbacks
bool jsrt_process_has_next_tick(JSContext* ctx) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  return st && st->next_tick_count > st->next_tick_head;
}

// Execute exactly ONE nextTick callback per call.
// Keeping one-per-call preserves the interleaving with the Promise job queue
// driven by JSRT_RuntimeRunTicket (do not batch here: a callback may enqueue
// more nextTicks or free objects referenced by later entries).
void jsrt_process_execute_next_tick(JSContext* ctx) {
  JSRTProcessState* st = jsrt_process_state_get(ctx);
  if (!st || st->next_tick_head >= st->next_tick_count) {
    return;
  }

  // Take the head entry in O(1); no memmove of the remaining entries.
  JSRTProcessNextTick entry = st->next_ticks[st->next_tick_head];
  // Clear the consumed slot so no stale JSValue refs remain in the array.
  st->next_ticks[st->next_tick_head].callback = JS_UNDEFINED;
  st->next_ticks[st->next_tick_head].args = NULL;
  st->next_ticks[st->next_tick_head].argc = 0;
  st->next_tick_head++;

  // Both pointers exhausted: reset to 0 so the backing array is reused.
  if (st->next_tick_head == st->next_tick_count) {
    st->next_tick_head = 0;
    st->next_tick_count = 0;
  }

  // Execute the callback
  JSValue result = JS_Call(ctx, entry.callback, JS_UNDEFINED, entry.argc, entry.args);
  if (JS_IsException(result)) {
    // Node semantics: a throw in process.nextTick is an uncaught exception.
    JSValue e = JS_GetException(ctx);
    bool handled = jsrt_process_emit_uncaught_exception(ctx, e);
    /* 异常已被 JS_GetException 取走，必须用 value 变体打印，
     * 否则 js_std_dump_error(ctx) 会二次取值得到 "[uninitialized]" 占位值。 */
    if (!handled) js_std_dump_error_value(ctx, e);
    JS_FreeValue(ctx, e);
  }
  JS_FreeValue(ctx, result);
  JS_FreeValue(ctx, entry.callback);
  if (entry.args) {
    for (int j = 0; j < entry.argc; j++) {
      JS_FreeValue(ctx, entry.args[j]);
    }
    free(entry.args);
  }
}

// Process memory usage function
static JSValue js_process_memory_usage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue usage = JS_NewObject(ctx);

#ifdef _WIN32
  // Windows implementation
  PROCESS_MEMORY_COUNTERS pmc;
  if (GetProcessMemoryInfo(GetCurrentProcess(), &pmc, sizeof(pmc))) {
    JS_SetPropertyStr(ctx, usage, "rss", JS_NewInt64(ctx, pmc.WorkingSetSize));
    JS_SetPropertyStr(ctx, usage, "heapTotal", JS_NewInt64(ctx, pmc.PagefileUsage));
    JS_SetPropertyStr(ctx, usage, "heapUsed", JS_NewInt64(ctx, pmc.PagefileUsage));
    JS_SetPropertyStr(ctx, usage, "external", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "arrayBuffers", JS_NewInt32(ctx, 0));
  } else {
    // Fallback values
    JS_SetPropertyStr(ctx, usage, "rss", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "heapTotal", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "heapUsed", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "external", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "arrayBuffers", JS_NewInt32(ctx, 0));
  }
#else
  // Unix-like systems implementation
  struct rusage rusage;
  if (getrusage(RUSAGE_SELF, &rusage) == 0) {
    // RSS is in kilobytes on most systems, convert to bytes
    long rss_bytes = rusage.ru_maxrss;
#ifdef __APPLE__
    // macOS reports RSS in bytes
    // No conversion needed
#else
    // Linux reports RSS in kilobytes
    rss_bytes *= 1024;
#endif

    JS_SetPropertyStr(ctx, usage, "rss", JS_NewInt64(ctx, rss_bytes));
    JS_SetPropertyStr(ctx, usage, "heapTotal", JS_NewInt64(ctx, rss_bytes));
    JS_SetPropertyStr(ctx, usage, "heapUsed", JS_NewInt64(ctx, rss_bytes));
    JS_SetPropertyStr(ctx, usage, "external", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "arrayBuffers", JS_NewInt32(ctx, 0));
  } else {
    // Fallback values
    JS_SetPropertyStr(ctx, usage, "rss", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "heapTotal", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "heapUsed", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "external", JS_NewInt32(ctx, 0));
    JS_SetPropertyStr(ctx, usage, "arrayBuffers", JS_NewInt32(ctx, 0));
  }
#endif

  return usage;
}

// Process abort function
static JSValue js_process_abort(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  abort();
  return JS_UNDEFINED;  // Never reached
}

// Initialize Node.js specific process functions
void jsrt_process_node_init(JSContext* ctx, JSValue process_obj) {
  // Add nextTick method
  JS_SetPropertyStr(ctx, process_obj, "nextTick", JS_NewCFunction(ctx, js_process_next_tick, "nextTick", 1));

  // Add memoryUsage method
  JS_SetPropertyStr(ctx, process_obj, "memoryUsage", JS_NewCFunction(ctx, js_process_memory_usage, "memoryUsage", 0));

  // Add abort method
  JS_SetPropertyStr(ctx, process_obj, "abort", JS_NewCFunction(ctx, js_process_abort, "abort", 0));
}

// Cleanup function for nextTick callbacks.
// Uses JS_FreeValueRT(rt, ...) instead of JS_FreeValue(NULL, ...) because the
// stored JSValues must be released against a valid JSRuntime*. The nextTick
// queue belongs to the runtime owning `rt`, so only that runtime's entries are
// released here (the state itself is freed by jsrt_process_state_free).
void jsrt_process_node_cleanup(JSRuntime* rt) {
  JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(rt);
  JSRTProcessState* st = jsrt_rt ? (JSRTProcessState*)jsrt_rt->process_state : NULL;
  if (!st || !st->next_ticks) {
    return;
  }

  // Only the live interval [head, count) may still hold JSValue refs.
  for (size_t i = st->next_tick_head; i < st->next_tick_count; i++) {
    JS_FreeValueRT(rt, st->next_ticks[i].callback);
    if (st->next_ticks[i].args) {
      for (int j = 0; j < st->next_ticks[i].argc; j++) {
        JS_FreeValueRT(rt, st->next_ticks[i].args[j]);
      }
      free(st->next_ticks[i].args);
    }
  }
  free(st->next_ticks);
  st->next_ticks = NULL;
  st->next_tick_head = 0;
  st->next_tick_count = 0;
  st->next_tick_capacity = 0;
}
