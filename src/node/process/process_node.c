#include "process_node.h"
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

// Global array to store nextTick callbacks and their arguments
typedef struct {
  JSValue callback;
  JSValue* args;
  int argc;
} NextTickEntry;

static NextTickEntry* next_tick_entries = NULL;
static size_t next_tick_count = 0;
static size_t next_tick_capacity = 0;

// Process nextTick function - non-static so nodejs.c can delegate to it
JSValue js_process_next_tick(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) {
    return JS_ThrowTypeError(ctx, "nextTick requires a function argument");
  }

  // Expand callback array if needed
  if (next_tick_count >= next_tick_capacity) {
    size_t new_capacity = next_tick_capacity == 0 ? 8 : next_tick_capacity * 2;
    NextTickEntry* new_entries = realloc(next_tick_entries, new_capacity * sizeof(NextTickEntry));
    if (!new_entries) {
      return JS_ThrowOutOfMemory(ctx);
    }
    next_tick_entries = new_entries;
    next_tick_capacity = new_capacity;
  }

  // Store the callback and extra arguments
  NextTickEntry* entry = &next_tick_entries[next_tick_count];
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
  next_tick_count++;

  return JS_UNDEFINED;
}

// Check if there are pending nextTick callbacks
bool jsrt_process_has_next_tick(void) {
  return next_tick_count > 0;
}

// Execute all nextTick callbacks
void jsrt_process_execute_next_tick(JSContext* ctx) {
  // Execute only ONE nextTick callback per call.
  // This matches Node.js behavior more closely: nextTick callbacks are executed
  // one at a time, with microtasks drained between each.
  // Running all callbacks in a loop can cause use-after-free if one callback
  // frees an object that another callback references.
  if (next_tick_count == 0) {
    return;
  }

  // Take the first entry
  NextTickEntry entry = next_tick_entries[0];

  // Shift remaining entries
  if (next_tick_count > 1) {
    memmove(next_tick_entries, next_tick_entries + 1, (next_tick_count - 1) * sizeof(NextTickEntry));
  }
  next_tick_count--;

  // Execute the callback
  JSValue result = JS_Call(ctx, entry.callback, JS_UNDEFINED, entry.argc, entry.args);
  if (JS_IsException(result)) {
    js_std_dump_error(ctx);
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
// entries are global (not tied to a specific JSContext), so the runtime-level
// free function is the correct choice here.
void jsrt_process_node_cleanup(JSRuntime* rt) {
  if (next_tick_entries) {
    for (size_t i = 0; i < next_tick_count; i++) {
      JS_FreeValueRT(rt, next_tick_entries[i].callback);
      if (next_tick_entries[i].args) {
        for (int j = 0; j < next_tick_entries[i].argc; j++) {
          JS_FreeValueRT(rt, next_tick_entries[i].args[j]);
        }
        free(next_tick_entries[i].args);
      }
    }
    free(next_tick_entries);
    next_tick_entries = NULL;
    next_tick_count = 0;
    next_tick_capacity = 0;
  }
}