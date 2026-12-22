/**
 * @file process_state.c
 * @brief Allocation and lookup of the per-runtime node:process state.
 */

#include "process_state.h"

#include <stdlib.h>

static JSRTProcessState* state_init(JSRT_Runtime* rt) {
  if (!rt) return NULL;
  if (rt->process_state) return (JSRTProcessState*)rt->process_state;

  JSRTProcessState* st = (JSRTProcessState*)calloc(1, sizeof(JSRTProcessState));
  if (!st) return NULL;

  /* JS_NULL is the "not created yet" marker for module_obj; JS_UNDEFINED is the
   * "no capture callback" marker. JS_IsNull()/JS_IsUndefined() both mean
   * "unset" at every use site. */
  st->module_obj = JS_NULL;
  st->uncaught_capture = JS_UNDEFINED;
  rt->process_state = st;
  return st;
}

JSRTProcessState* jsrt_process_state_get(JSContext* ctx) {
  if (!ctx) return NULL;
  JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
  /* Lazily allocate: a runtime may reach process code before an explicit init
   * (worker runtimes, node:vm child contexts on an existing runtime). */
  return state_init(jsrt_rt);
}

void jsrt_process_state_free(JSContext* ctx) {
  if (!ctx) return;
  JSRT_Runtime* jsrt_rt = (JSRT_Runtime*)JS_GetRuntimeOpaque(JS_GetRuntime(ctx));
  if (!jsrt_rt || !jsrt_rt->process_state) return;

  free(jsrt_rt->process_state);
  jsrt_rt->process_state = NULL;
}
