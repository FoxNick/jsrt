/**
 * @file process_state.h
 * @brief Per-runtime state for the node:process module.
 *
 * Every field here holds JSValues (or objects owning JSValues) that belong to
 * ONE QuickJS runtime. They used to be process-global statics in
 * src/node/process/*.c, which broke as soon as a second runtime existed:
 * worker_threads creates a runtime per thread, so a worker received the parent
 * runtime's process object, event listeners, nextTick queue, signal handlers
 * and IPC state. Using a JSValue across runtimes corrupts memory (the observed
 * symptom: a worker's `process` showed the global object's own properties and
 * had lost nextTick/cwd/pid/emit). Teardown was broken too: freeing any
 * runtime ran the shared cleanup and wiped the other runtime's listeners.
 *
 * Plain C scalars that must stay per-runtime live here too (exit_code): a
 * worker writing process.exitCode changed what the MAIN thread's
 * process.exit() passed to exit(), which is not Node behaviour.
 *
 * NOT here: process.title / process.execPath. Those are PROCESS-wide in Node
 * (setting the title from a worker renames the whole process), so they stay
 * process-global in properties.c behind a mutex.
 *
 * The state is reached through JS_GetRuntimeOpaque(), so child contexts created
 * by node:vm (JS_NewContext on the same runtime) correctly share one state.
 */

#ifndef JSRT_PROCESS_STATE_H
#define JSRT_PROCESS_STATE_H

#include <quickjs.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <uv.h>

#include "../../runtime.h"

/* process.on() listener (events.c) */
typedef struct JSRTProcessListener {
  char* event_name;
  JSValue callback;
  struct JSRTProcessListener* next;
  int removed; /* deferred removal during emit (prevents use-after-free) */
  int in_emit; /* emit iterations currently using this listener */
  int once;    /* process.once(): remove after the first emit */
} JSRTProcessListener;

/* process.nextTick() queue entry (process_node.c) */
typedef struct JSRTProcessNextTick {
  JSValue callback;
  JSValue* args;
  int argc;
} JSRTProcessNextTick;

/* process signal handler (signals.c) */
typedef struct JSRTProcessSignal {
  int signum;
  uv_signal_t* uv_signal;
  JSValue callback;
  JSContext* ctx;
  struct JSRTProcessSignal* next;
} JSRTProcessSignal;

/* IPC state is private to process_ipc.c. */
typedef struct JSRTProcessIPC JSRTProcessIPC;

/* process.exitCode is PER-RUNTIME: every worker gets its own process object,
 * so a worker's exitCode must not change what the main thread's process.exit()
 * uses (R36 made the rest of process state per-runtime; this was missed). */
typedef struct JSRTProcessState {
  /* The process object of THIS runtime (JS_NULL until created). */
  JSValue module_obj;

  /* properties.c */
  int exit_code_set;
  int32_t exit_code;

  /* events.c */
  JSRTProcessListener* listeners;
  int emit_depth;
  int cleanup_pending;
  JSValue uncaught_capture;

  /* process_node.c */
  JSRTProcessNextTick* next_ticks;
  size_t next_tick_head;  /* queue head; O(1) dequeue */
  size_t next_tick_count; /* queue tail; live range is [head, count) */
  size_t next_tick_capacity;

  /* signals.c */
  JSRTProcessSignal* signals;
  size_t signal_count;
  uv_loop_t* signal_loop;

  /* process_ipc.c */
  JSRTProcessIPC* ipc;

  /* advanced.c */
  bool source_maps_enabled;
} JSRTProcessState;

/* State of the runtime owning `ctx`, allocating it on first use.
 * Returns NULL when the runtime is unavailable or allocation fails. */
JSRTProcessState* jsrt_process_state_get(JSContext* ctx);

/* Release the state of the runtime owning `ctx` (after its JSValues were
 * released by the process cleanup functions). */
void jsrt_process_state_free(JSContext* ctx);

#endif  // JSRT_PROCESS_STATE_H
