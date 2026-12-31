#ifndef __JSRT_RUNTIME_H__
#define __JSRT_RUNTIME_H__

#include <quickjs.h>
#include <stdbool.h>
#include <uv.h>

#include "util/debug.h"
#include "util/list.h"

// Forward declaration for module loader
typedef struct JSRT_ModuleLoader JSRT_ModuleLoader;

// Forward declaration for source map cache
typedef struct JSRT_SourceMapCache JSRT_SourceMapCache;

// Forward declaration for compile cache
typedef struct JSRT_CompileCacheConfig JSRT_CompileCacheConfig;

// Forward declaration for hook registry
typedef struct JSRTHookRegistry JSRTHookRegistry;

typedef struct JSRT_Runtime {
  JSRuntime* rt;
  JSContext* ctx;

  JSValue global;
  JSValue* dispose_values;
  size_t dispose_values_length;
  size_t dispose_values_capacity;

  JSValue* exception_values;
  size_t exception_values_length;
  size_t exception_values_capacity;

  /*
   * Exit code of the process. Set when the 'exit' event is emitted, so the
   * CLI can propagate process.exitCode to the OS exit status (Node does).
   */
  int exit_code;

  uv_loop_t* uv_loop;
  // process.ref()/unref() keep-alive handle, per-runtime (was a global singleton
  // idle handle that busy-spun the loop and broke multi-runtime/worker safety).
  uv_async_t* process_ref_handle;
  bool compact_node_mode;

  // Module loader (new unified system)
  JSRT_ModuleLoader* module_loader;

  // Source map cache (for node:module source map support)
  JSRT_SourceMapCache* source_map_cache;

  // Compilation cache (for node:module bytecode cache)
  JSRT_CompileCacheConfig* compile_cache;

  // Module hook registry (for module.registerHooks())
  JSRTHookRegistry* hook_registry;

  // Per-runtime timer registry (was process-global; broke multi-runtime workers).
  // Points to a JSRT_Timer linked list; opaque here to avoid a header cycle.
  void* timers_head;
  uint64_t next_timer_id;

  // Per-runtime builtin-module cache (was process-global). Opaque pointer to a
  // NodeModuleCache array; one slot per builtin module. Cross-runtime sharing of
  // cached JSValue module objects is invalid (objects belong to their runtime).
  void* node_module_cache;

  // Per-runtime node:process state (was process-global statics in
  // src/node/process/*.c). Opaque pointer to a JSRTProcessState. The process
  // module object, its event listeners, nextTick queue, signal handlers and IPC
  // state all hold JSValues belonging to ONE runtime: sharing them across
  // runtimes (worker_threads creates a runtime per thread) corrupts memory.
  void* process_state;

  // Optional worker failure recovery state. Opaque pointer to
  // JSRT_WorkerRecoveryState, owned by this parent runtime. It contains only
  // C bookkeeping (never JSValues from another runtime).
  void* worker_recovery;

  // True when this runtime is executing a Worker script. Its top-level module
  // rejection is a worker failure, not an ignorable main-runtime warning.
  bool worker_script_mode;
  bool worker_script_failed;

  // Per-runtime DNS resolution cache (net + fetch connect paths). Opaque
  // pointer to a JSRT_DnsCache; C data only, touched from this runtime's
  // loop thread. NULL until first created lazily by the network paths.
  void* dns_cache;

  // Per-runtime vm deferred-context list (vm.c). Opaque pointer to a
  // VmDeferredState: child contexts whose parent proxy was GC'd, freed by a
  // delayed timer. Per-runtime because a child context belongs to one runtime.
  void* vm_deferred_state;

  // Per-runtime net deferred-cleanup list (net_finalizers.c). Opaque pointer to
  // a DeferredCleanup chain: structs whose uv handles closed while this
  // runtime's loop was still running, freed after the loop is closed. Must be
  // per-runtime: a worker runtime tearing down must not free another runtime's
  // connections (the old process-global list did exactly that).
  void* net_deferred_head;

  // Deferred unhandled-rejection park (Node semantics): promises the engine
  // reported as rejected-without-handlers since the last microtask
  // checkpoint. Drained by JSRT_RuntimeFlushRejections in RunTicket;
  // per-runtime because workers run their own loop on another thread.
  void* rejection_park_head;
} JSRT_Runtime;

/* One parked (promise, reason) pair awaiting the microtask checkpoint. */
typedef struct JSRT_RejectionEntry {
  struct JSRT_RejectionEntry* next;
  JSContext* ctx;
  JSValue promise;   // owned reference
  JSValue reason;    // owned reference
} JSRT_RejectionEntry;

JSRT_Runtime* JSRT_RuntimeNew();

void JSRT_RuntimeFree(JSRT_Runtime* rt);

/* Exit code reported by the 'exit' event (0 when never set). */
int JSRT_RuntimeGetExitCode(JSRT_Runtime* rt);

typedef struct {
  JSRT_Runtime* rt;
  bool is_error;
  JSValue value;
  char* error;
  size_t error_length;
} JSRT_EvalResult;

JSRT_EvalResult JSRT_EvalResultDefault();

JSRT_EvalResult JSRT_RuntimeEval(JSRT_Runtime* rt, const char* filename, const char* code, size_t length);

char* JSRT_RuntimeGetExceptionString(JSRT_Runtime* rt, JSValue e);

void JSRT_EvalResultFree(JSRT_EvalResult* result);

JSRT_EvalResult JSRT_RuntimeAwaitEvalResult(JSRT_Runtime* rt, JSRT_EvalResult* result);
bool JSRT_RuntimeRun(JSRT_Runtime* rt);
bool JSRT_RuntimeRunTicket(JSRT_Runtime* rt);

/* Deferred unhandled-rejection bookkeeping (Node.js semantics). The engine's
 * host rejection tracker calls JSRT_RuntimeTrackRejection when a promise
 * rejects without handlers; JSRT_RuntimeRunTicket later re-checks the parked
 * promises at the microtask checkpoint and only reports the ones that are
 * still rejected-and-unhandled, matching V8's maybeUnhandled reporting
 * timing. All list state is per-runtime (workers run concurrently). */
void JSRT_RuntimeTrackRejection(JSRT_Runtime* rt, JSValueConst promise,
                                JSValue reason);
void JSRT_RuntimeFlushRejections(JSRT_Runtime* rt);
void JSRT_RuntimeFreeRejectionList(JSRT_Runtime* rt);

void JSRT_RuntimeAddDisposeValue(JSRT_Runtime* rt, JSValue value);
void JSRT_RuntimeFreeDisposeValues(JSRT_Runtime* rt);

#define JSRT_RuntimeFreeValue(runtime, value)    \
  {                                              \
    /* JSRT_Debug("free value %p", &(value)); */ \
    JS_FreeValueRT((runtime)->rt, value);        \
  }

void JSRT_RuntimeAddExceptionValue(JSRT_Runtime* rt, JSValue e);
void JSRT_RuntimeFreeExceptionValues(JSRT_Runtime* rt);
bool JSRT_RuntimeProcessUnhandledExceptionValues(JSRT_Runtime* rt);

void JSRT_RuntimeSetCompactNodeMode(JSRT_Runtime* rt, bool enabled);
void JSRT_RuntimeSetCompileCacheAllowed(JSRT_Runtime* rt, bool allowed);

/**
 * Set the JS heap limit for this runtime (bytes). 0 disables the limit
 * (engine default). When the limit is reached the engine turns the
 * allocation failure into a catchable JS OutOfMemory error instead of
 * letting the process grow without bound.
 * Note: the engine already enforces a 1 MiB stack limit by default and
 * reports stack overflow as a catchable RangeError, so only the heap needs
 * an explicit budget.
 */
void JSRT_RuntimeSetMemoryLimit(JSRT_Runtime* rt, size_t limit_bytes);

/**
 * Apply the memory limit configured through the environment:
 *   JSRT_MAX_HEAP_MB - heap budget in MiB (0 or unset = unlimited)
 * Returns the applied limit in bytes (0 = unlimited).
 */
size_t JSRT_RuntimeApplyMemoryLimitFromEnv(JSRT_Runtime* rt);

void JSRT_RuntimeGetCompileCacheStats(JSRT_Runtime* rt, uint64_t* hits, uint64_t* misses, uint64_t* writes,
                                      uint64_t* errors, uint64_t* evictions, size_t* current_size, size_t* size_limit);
void JSRT_RuntimeSetModuleHookTrace(JSRT_Runtime* rt, bool enabled);

typedef struct {
  uint8_t* data;
  size_t size;
  char* error;
  JSRuntime* rt;  /* JS_WriteObject 用 js_malloc_rt 分配，释放需匹配的 js_free_rt */
} JSRT_CompileResult;

JSRT_CompileResult JSRT_RuntimeCompileToBytecode(JSRT_Runtime* rt, const char* filename, const char* code,
                                                 size_t length);
void JSRT_CompileResultFree(JSRT_CompileResult* result);

/**
 * Setup Node.js global variables (Buffer, etc.) for compatibility
 */
void JSRT_RuntimeSetupNodeGlobals(JSRT_Runtime* rt);

#endif
