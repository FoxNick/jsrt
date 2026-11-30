#include "performance.h"

#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <uv.h>

#include "../util/debug.h"

// Some QuickJS versions only ship the JS_PROP_C_W_E convenience macro and not
// the read-only variant. Provide JS_PROP_C_E (configurable + enumerable, i.e.
// JS_PROP_C_W_E with the writable flag dropped) so performance.timeOrigin can
// be declared read-only as required by the High Resolution Time standard.
#ifndef JS_PROP_C_E
#define JS_PROP_C_E (JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE)
#endif

// Monotonic time origin (nanoseconds) captured when the runtime started.
// Used by performance.now() to compute elapsed time since the time origin.
static uint64_t performance_time_origin = 0;

// Unix epoch milliseconds captured when the runtime started.
// Exposed as performance.timeOrigin per the High Resolution Time standard.
static uint64_t performance_time_origin_unix_ms = 0;

// Capture the current wall-clock time as Unix epoch milliseconds using
// clock_gettime(CLOCK_REALTIME). Returns 0 if the clock is unavailable.
static uint64_t jsrt_performance_get_unix_time_ms(void) {
  struct timespec ts;
  if (clock_gettime(CLOCK_REALTIME, &ts) == 0) {
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
  }
  return 0;
}

// Returns the current high-resolution time in milliseconds, relative to the
// performance time origin (same basis as performance.now()). Public so other
// std modules can stamp events/entries consistently.
double JSRT_PerformanceNowMs(void) {
  if (performance_time_origin == 0) {
    return 0.0;
  }
  return (double)(uv_hrtime() - performance_time_origin) / 1000000.0;
}

// performance.now() implementation - returns high resolution time relative to timeOrigin
static JSValue JSRT_PerformanceNow(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return JS_NewFloat64(ctx, JSRT_PerformanceNowMs());
}

// Property getter for performance.timeOrigin.
// Returns the Unix epoch millisecond timestamp captured when the runtime
// started, as required by the High Resolution Time standard.
static JSValue JSRT_PerformanceTimeOrigin(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  (void)argc;
  (void)argv;

  return JS_NewFloat64(ctx, (double)performance_time_origin_unix_ms);
}

// ---------------------------------------------------------------------------
// Performance Timeline API (mark / measure / getEntries / clear* / toJSON)
//
// Entries are stored in a fixed-capacity ring. The runtime assumes a single
// JSContext (the same assumption made by the static time-origin variables
// above), so a process-wide static buffer is sufficient. When the buffer is
// full the oldest entry is evicted, mirroring the spec's behaviour of keeping
// only the most recent entries.
// ---------------------------------------------------------------------------

#define JSRT_PERF_MAX_ENTRIES 1024

typedef struct {
  char* name;         // entry name (mark/measure name)
  char* entry_type;   // "mark" or "measure"
  double start_time;  // ms relative to time origin
  double duration;    // ms (0 for marks)
} JSRT_PerformanceEntry;

static JSRT_PerformanceEntry perf_entries[JSRT_PERF_MAX_ENTRIES];
static size_t perf_entry_count = 0;

static void JSRT_PerformanceEntryFree(JSRT_PerformanceEntry* e) {
  free(e->name);
  free(e->entry_type);
  e->name = NULL;
  e->entry_type = NULL;
}

// Append a new entry. If the buffer is full, the oldest entry is evicted.
static void JSRT_PerformanceAddEntry(const char* name, const char* entry_type,
                                     double start_time, double duration) {
  if (perf_entry_count >= JSRT_PERF_MAX_ENTRIES) {
    // Drop the oldest entry to make room.
    JSRT_PerformanceEntryFree(&perf_entries[0]);
    memmove(&perf_entries[0], &perf_entries[1],
            (perf_entry_count - 1) * sizeof(JSRT_PerformanceEntry));
    perf_entry_count--;
  }
  perf_entries[perf_entry_count].name = strdup(name ? name : "");
  perf_entries[perf_entry_count].entry_type = strdup(entry_type ? entry_type : "");
  perf_entries[perf_entry_count].start_time = start_time;
  perf_entries[perf_entry_count].duration = duration;
  perf_entry_count++;
}

// Build a JS object representation of an entry: { name, entryType, startTime,
// duration }.
static JSValue JSRT_PerformanceEntryToObject(JSContext* ctx,
                                             const JSRT_PerformanceEntry* e) {
  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj)) {
    return JS_EXCEPTION;
  }
  JS_SetPropertyStr(ctx, obj, "name", JS_NewString(ctx, e->name));
  JS_SetPropertyStr(ctx, obj, "entryType", JS_NewString(ctx, e->entry_type));
  JS_SetPropertyStr(ctx, obj, "startTime", JS_NewFloat64(ctx, e->start_time));
  JS_SetPropertyStr(ctx, obj, "duration", JS_NewFloat64(ctx, e->duration));
  return obj;
}

// Look up a mark entry by name and return its start time. Returns 0 and sets
// *found to false if no matching mark exists.
static double JSRT_PerformanceFindMarkTime(const char* name, bool* found) {
  for (size_t i = 0; i < perf_entry_count; i++) {
    if (strcmp(perf_entries[i].entry_type, "mark") == 0 &&
        strcmp(perf_entries[i].name, name) == 0) {
      *found = true;
      return perf_entries[i].start_time;
    }
  }
  *found = false;
  return 0.0;
}

// Resolve a measure start/end operand. The operand may be:
//   - undefined: returns `default_time` (now() for end, 0 for start)
//   - string:    a mark name to look up
//   - number:    an explicit timestamp
// On failure (unknown mark / non-numeric) throws a TypeError and returns
// false. On success returns true and stores the resolved time in *out.
static bool JSRT_PerformanceResolveTimeOperand(JSContext* ctx, JSValueConst operand,
                                               double default_time, double* out) {
  if (JS_IsUndefined(operand) || JS_IsNull(operand)) {
    *out = default_time;
    return true;
  }
  if (JS_IsString(operand)) {
    const char* mark_name = JS_ToCString(ctx, operand);
    if (!mark_name) {
      return false;
    }
    bool found = false;
    double mark_time = JSRT_PerformanceFindMarkTime(mark_name, &found);
    if (!found) {
      JS_ThrowTypeError(ctx, "Failed to find mark '%s'", mark_name);
      JS_FreeCString(ctx, mark_name);
      return false;
    }
    JS_FreeCString(ctx, mark_name);
    *out = mark_time;
    return true;
  }
  // Try numeric conversion.
  double t;
  if (JS_ToFloat64(ctx, &t, operand) == 0) {
    *out = t;
    return true;
  }
  JS_ThrowTypeError(ctx, "measure start/end must be a mark name or a number");
  return false;
}

// performance.mark(name) - record a mark entry at the current time.
static JSValue JSRT_PerformanceMark(JSContext* ctx, JSValueConst this_val, int argc,
                                    JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0])) {
    return JS_ThrowTypeError(ctx, "performance.mark requires a name");
  }
  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_EXCEPTION;
  }
  double now = JSRT_PerformanceNowMs();
  JSRT_PerformanceAddEntry(name, "mark", now, 0.0);
  JS_FreeCString(ctx, name);
  // The spec returns a PerformanceMark object; we expose the entry via
  // getEntries instead and return undefined for simplicity.
  return JS_UNDEFINED;
}

// performance.measure(name, startMarkOrTime?, endMarkOrTime?) - record a
// measure entry spanning [start, end).
static JSValue JSRT_PerformanceMeasure(JSContext* ctx, JSValueConst this_val, int argc,
                                       JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0])) {
    return JS_ThrowTypeError(ctx, "performance.measure requires a name");
  }
  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_EXCEPTION;
  }

  double now = JSRT_PerformanceNowMs();
  double start_time = 0.0;
  double end_time = now;

  JSValueConst start_arg = (argc >= 2) ? argv[1] : JS_UNDEFINED;
  if (!JSRT_PerformanceResolveTimeOperand(ctx, start_arg, 0.0, &start_time)) {
    JS_FreeCString(ctx, name);
    return JS_EXCEPTION;
  }

  JSValueConst end_arg = (argc >= 3) ? argv[2] : JS_UNDEFINED;
  if (!JSRT_PerformanceResolveTimeOperand(ctx, end_arg, now, &end_time)) {
    JS_FreeCString(ctx, name);
    return JS_EXCEPTION;
  }

  double duration = end_time - start_time;
  JSRT_PerformanceAddEntry(name, "measure", start_time, duration);
  JS_FreeCString(ctx, name);
  return JS_UNDEFINED;
}

// performance.getEntries() - return all entries as a fresh array.
static JSValue JSRT_PerformanceGetEntries(JSContext* ctx, JSValueConst this_val, int argc,
                                          JSValueConst* argv) {
  (void)this_val;
  (void)argc;
  (void)argv;
  JSValue arr = JS_NewArray(ctx);
  if (JS_IsException(arr)) {
    return JS_EXCEPTION;
  }
  for (size_t i = 0; i < perf_entry_count; i++) {
    JSValue entry = JSRT_PerformanceEntryToObject(ctx, &perf_entries[i]);
    if (JS_IsException(entry)) {
      JS_FreeValue(ctx, arr);
      return JS_EXCEPTION;
    }
    JS_SetPropertyUint32(ctx, arr, (uint32_t)i, entry);
  }
  return arr;
}

// performance.getEntriesByName(name, type?) - entries matching name (and
// optionally type).
static JSValue JSRT_PerformanceGetEntriesByName(JSContext* ctx, JSValueConst this_val,
                                                 int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0])) {
    return JS_ThrowTypeError(ctx, "getEntriesByName requires a name");
  }
  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_EXCEPTION;
  }
  const char* type_filter = NULL;
  if (argc >= 2 && JS_IsString(argv[1])) {
    type_filter = JS_ToCString(ctx, argv[1]);
  }

  JSValue arr = JS_NewArray(ctx);
  if (JS_IsException(arr)) {
    JS_FreeCString(ctx, name);
    if (type_filter) JS_FreeCString(ctx, type_filter);
    return JS_EXCEPTION;
  }
  uint32_t idx = 0;
  for (size_t i = 0; i < perf_entry_count; i++) {
    if (strcmp(perf_entries[i].name, name) != 0) {
      continue;
    }
    if (type_filter && strcmp(perf_entries[i].entry_type, type_filter) != 0) {
      continue;
    }
    JSValue entry = JSRT_PerformanceEntryToObject(ctx, &perf_entries[i]);
    if (JS_IsException(entry)) {
      JS_FreeValue(ctx, arr);
      JS_FreeCString(ctx, name);
      if (type_filter) JS_FreeCString(ctx, type_filter);
      return JS_EXCEPTION;
    }
    JS_SetPropertyUint32(ctx, arr, idx++, entry);
  }
  JS_FreeCString(ctx, name);
  if (type_filter) JS_FreeCString(ctx, type_filter);
  return arr;
}

// performance.getEntriesByType(type) - entries matching the given type
// ("mark" or "measure").
static JSValue JSRT_PerformanceGetEntriesByType(JSContext* ctx, JSValueConst this_val,
                                                int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0])) {
    return JS_ThrowTypeError(ctx, "getEntriesByType requires a type");
  }
  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) {
    return JS_EXCEPTION;
  }

  JSValue arr = JS_NewArray(ctx);
  if (JS_IsException(arr)) {
    JS_FreeCString(ctx, type);
    return JS_EXCEPTION;
  }
  uint32_t idx = 0;
  for (size_t i = 0; i < perf_entry_count; i++) {
    if (strcmp(perf_entries[i].entry_type, type) != 0) {
      continue;
    }
    JSValue entry = JSRT_PerformanceEntryToObject(ctx, &perf_entries[i]);
    if (JS_IsException(entry)) {
      JS_FreeValue(ctx, arr);
      JS_FreeCString(ctx, type);
      return JS_EXCEPTION;
    }
    JS_SetPropertyUint32(ctx, arr, idx++, entry);
  }
  JS_FreeCString(ctx, type);
  return arr;
}

// Internal helper: remove entries matching `entry_type` and (if non-NULL)
// `name`. Compacts the buffer in place.
static void JSRT_PerformanceClearEntries(const char* entry_type, const char* name) {
  size_t write = 0;
  for (size_t i = 0; i < perf_entry_count; i++) {
    bool match = (strcmp(perf_entries[i].entry_type, entry_type) == 0);
    if (match && name) {
      match = (strcmp(perf_entries[i].name, name) == 0);
    }
    if (match) {
      JSRT_PerformanceEntryFree(&perf_entries[i]);
    } else {
      if (write != i) {
        perf_entries[write] = perf_entries[i];
      }
      write++;
    }
  }
  perf_entry_count = write;
}

// performance.clearMarks(name?) - clear mark entries (all or matching name).
static JSValue JSRT_PerformanceClearMarks(JSContext* ctx, JSValueConst this_val, int argc,
                                          JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
    JSRT_PerformanceClearEntries("mark", NULL);
  } else {
    const char* name = JS_ToCString(ctx, argv[0]);
    if (!name) {
      return JS_EXCEPTION;
    }
    JSRT_PerformanceClearEntries("mark", name);
    JS_FreeCString(ctx, name);
  }
  return JS_UNDEFINED;
}

// performance.clearMeasures(name?) - clear measure entries (all or matching).
static JSValue JSRT_PerformanceClearMeasures(JSContext* ctx, JSValueConst this_val, int argc,
                                             JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
    JSRT_PerformanceClearEntries("measure", NULL);
  } else {
    const char* name = JS_ToCString(ctx, argv[0]);
    if (!name) {
      return JS_EXCEPTION;
    }
    JSRT_PerformanceClearEntries("measure", name);
    JS_FreeCString(ctx, name);
  }
  return JS_UNDEFINED;
}

// performance.toJSON() - return { timeOrigin }.
static JSValue JSRT_PerformanceToJSON(JSContext* ctx, JSValueConst this_val, int argc,
                                      JSValueConst* argv) {
  (void)this_val;
  (void)argc;
  (void)argv;
  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj)) {
    return JS_EXCEPTION;
  }
  JS_SetPropertyStr(ctx, obj, "timeOrigin",
                    JS_NewFloat64(ctx, (double)performance_time_origin_unix_ms));
  return obj;
}

// Setup Performance API
void JSRT_RuntimeSetupStdPerformance(JSRT_Runtime* rt) {
  // Set the time origins when the runtime is initialized. Both the monotonic
  // origin (for now()) and the Unix epoch timestamp (for timeOrigin) are
  // captured here, close together in time.
  if (performance_time_origin == 0) {
    performance_time_origin = uv_hrtime();
    performance_time_origin_unix_ms = jsrt_performance_get_unix_time_ms();
  }

  // Create the performance object
  JSValue performance_obj = JS_NewObject(rt->ctx);

  // Add performance.now() method
  JS_SetPropertyStr(rt->ctx, performance_obj, "now", JS_NewCFunction(rt->ctx, JSRT_PerformanceNow, "now", 0));

  // Add performance.timeOrigin property (read-only: JS_PROP_C_E drops the W flag
  // so the property is configurable + enumerable but not writable).
  JSValue time_origin_val = JSRT_PerformanceTimeOrigin(rt->ctx, JS_UNDEFINED, 0, NULL);
  JS_DefinePropertyValueStr(rt->ctx, performance_obj, "timeOrigin", time_origin_val, JS_PROP_C_E);

  // Performance Timeline API (mark / measure / getEntries / clear* / toJSON).
  JS_SetPropertyStr(rt->ctx, performance_obj, "mark",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceMark, "mark", 1));
  JS_SetPropertyStr(rt->ctx, performance_obj, "measure",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceMeasure, "measure", 3));
  JS_SetPropertyStr(rt->ctx, performance_obj, "getEntries",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceGetEntries, "getEntries", 0));
  JS_SetPropertyStr(rt->ctx, performance_obj, "getEntriesByName",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceGetEntriesByName, "getEntriesByName", 2));
  JS_SetPropertyStr(rt->ctx, performance_obj, "getEntriesByType",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceGetEntriesByType, "getEntriesByType", 1));
  JS_SetPropertyStr(rt->ctx, performance_obj, "clearMarks",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceClearMarks, "clearMarks", 1));
  JS_SetPropertyStr(rt->ctx, performance_obj, "clearMeasures",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceClearMeasures, "clearMeasures", 1));
  JS_SetPropertyStr(rt->ctx, performance_obj, "toJSON",
                    JS_NewCFunction(rt->ctx, JSRT_PerformanceToJSON, "toJSON", 0));

  // Add the performance object to global scope
  JS_SetPropertyStr(rt->ctx, rt->global, "performance", performance_obj);
}