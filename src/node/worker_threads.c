/**
 * @file worker_threads.c
 * @brief Real Node.js worker_threads via libuv threads + isolated JSRuntimes.
 *
 * Each Worker runs its script in a separate OS thread with its own
 * JSRT_Runtime (independent QuickJS runtime + libuv loop). Messages are
 * transferred using QuickJS structured-clone serialization (JS_WriteObject2 /
 * JS_ReadObject2 with reference preservation) through a mutex-protected queue
 * and delivered on the receiving side via uv_async_t (so callbacks run on that
 * side's event loop thread). This preserves Buffer/ArrayBuffer/TypedArray,
 * Date, RegExp, Map/Set, circular references, etc. — matching Node's
 * structuredClone semantics rather than lossy JSON.
 *
 * Borrowed from txiki.js (saghul/txiki.js): its MessagePort uses the same
 * serialize-in-sender / deserialize-in-receiver pattern; the serialized buffer
 * is copied to malloc-owned memory because it belongs to the sender runtime
 * and may be freed on the receiver thread.
 */

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdatomic.h>
#include <uv.h>

#include "worker_threads.h"
#include "../runtime.h"
#include "../util/debug.h"

static uintptr_t ptr_from_js(JSContext* ctx, JSValue v) {
  return (uintptr_t)jsrt_js_to_ptr(ctx, v);
}
#define ptr_to_js(ctx, p) jsrt_ptr_to_js((ctx), (void*)(uintptr_t)(p))

/* Forward decls for cross-thread MessagePort transfer. PortState is the shared
 * mailbox+delivery unit; its async handle / ctx / wrapper are the "binding" that
 * migrates to the receiving thread when the port is transferred (txiki.js
 * splits these into mailbox vs port; here we migrate them in place under lock). */
typedef struct PortState PortState;
static uintptr_t* collect_transfer_ports(JSContext* ctx, JSValueConst transfer,
                                          PortState* target, size_t* n);
/* Adopt transferred ports on the RECEIVING thread: rebuild each as a fresh port
 * wrapper bound to this thread's loop/ctx. Returns a JS array (caller frees). */
static JSValue adopt_transferred_ports(JSContext* ctx, uintptr_t* ids, size_t n);
/* Port async callback (drains the mailbox) — defined in the MessageChannel
 * section; referenced by adopt_transferred_ports above. */
static void messageport_async_cb(uv_async_t* handle);

/* ---- message queue (structured-clone byte buffers, malloc-owned) ---- */
#include "../runtime_sab.h"

typedef struct MessageNode {
  uint8_t* bytes;
  size_t len;
  void** sabs;         /* SAB data pointers this message holds a ref to */
  size_t nsabs;
  uintptr_t* ports;    /* transferred MessagePort PortState pointers */
  size_t nports;
  struct MessageNode* next;
} MessageNode;

typedef struct {
  MessageNode* head;
  MessageNode* tail;
  uv_mutex_t mutex;
} MsgQueue;

/* Takes ownership of bytes, sabs (already dup'd) and ports (handle id array). */
static void msgq_push(MsgQueue* q, uint8_t* bytes, size_t len, void** sabs, size_t nsabs,
                      uintptr_t* ports, size_t nports) {
  MessageNode* n = (MessageNode*)malloc(sizeof(MessageNode));
  if (!n) {
    free(bytes);
    for (size_t i = 0; i < nsabs; i++) jsrt_sab_release_ptr(sabs[i]);
    free(sabs); free(ports);
    return;
  }
  n->bytes = bytes; n->len = len; n->sabs = sabs; n->nsabs = nsabs;
  n->ports = ports; n->nports = nports; n->next = NULL;
  uv_mutex_lock(&q->mutex);
  if (q->tail) q->tail->next = n; else q->head = n;
  q->tail = n;
  uv_mutex_unlock(&q->mutex);
}

static MessageNode* msgq_pop(MsgQueue* q) {
  uv_mutex_lock(&q->mutex);
  MessageNode* n = q->head;
  if (n) { q->head = n->next; if (!q->head) q->tail = NULL; }
  uv_mutex_unlock(&q->mutex);
  return n;
}

static void msgq_node_free(MessageNode* n) {
  if (!n) return;
  free(n->bytes);
  for (size_t i = 0; i < n->nsabs; i++) jsrt_sab_release_ptr(n->sabs[i]);
  free(n->sabs);
  free(n->ports);
  free(n);
}

static void msgq_clear(MsgQueue* q) {
  MessageNode* n;
  while ((n = msgq_pop(q))) msgq_node_free(n);
}

/* ---- worker state ---- */
typedef struct WorkerState {
  uv_thread_t thread;
  JSContext* parent_ctx;       /* main-thread context (for JS calls) */
  JSValue worker_obj;          /* pin: strong ref to Worker JS object, released on exit */
  bool exit_emitted;           /* guard against duplicate 'exit' events */
  uv_async_t* parent_async;    /* on parent loop; data = this */
  MsgQueue to_parent;          /* worker -> parent messages */
  MsgQueue to_worker;          /* parent -> worker messages */
  uv_async_t worker_async;     /* on worker loop; data = this */
  uv_loop_t* worker_loop;      /* set by worker thread */
  JSContext* worker_ctx;       /* worker thread's QuickJS context */
  JSRT_Runtime* full_rt;       /* full Node runtime (NULL if bare fallback) */
  JSValue worker_port;         /* worker thread's parentPort object */
  atomic_bool worker_async_ready;  /* worker-side uv_async initialized (cross-thread) */
  uint64_t thread_id;          /* logical Node-style thread id */
  char* script;                /* worker script source */
  bool started;
  atomic_bool terminating;   /* set by parent on terminate(), read by worker interrupt handler */
  atomic_bool finished;      /* set by worker on exit, read by parent async cb */
  struct WorkerState* next;
} WorkerState;

static WorkerState* g_workers = NULL;
static uv_mutex_t g_workers_mutex;
static int g_workers_mutex_ready = 0;
static uint64_t g_next_thread_id = 1;

/* Finalized WorkerStates whose JS wrapper has been GC'd. Their thread/runtime
 * teardown is deferred to shutdown (see jsrt_worker_threads_cleanup) to avoid
 * cross-runtime teardown races; only JS-side resources are freed in the GC
 * finalizer. */
static WorkerState* g_reap_list = NULL;

/* Worker wrapper JS class (per-runtime class id via __thread compat layer). */
__thread JSClassID js_worker_class_id = 0;

/* Serializes full-runtime create/teardown across threads. */
static uv_mutex_t g_rt_init_mutex;
static int g_rt_init_mutex_ready = 0;

static void workers_mutex_init(void) {
  if (!g_workers_mutex_ready) { uv_mutex_init(&g_workers_mutex); g_workers_mutex_ready = 1; }
}

static void worker_state_register(WorkerState* ws) {
  workers_mutex_init();
  uv_mutex_lock(&g_workers_mutex);
  ws->next = g_workers; g_workers = ws;
  uv_mutex_unlock(&g_workers_mutex);
}

static void worker_state_unregister(WorkerState* ws) {
  workers_mutex_init();
  uv_mutex_lock(&g_workers_mutex);
  WorkerState** pp = &g_workers;
  while (*pp) { if (*pp == ws) { *pp = ws->next; break; } pp = &(*pp)->next; }
  uv_mutex_unlock(&g_workers_mutex);
}

/* Move a WorkerState from the live list to the deferred-reap list. */
static void worker_state_to_reap(WorkerState* ws) {
  workers_mutex_init();
  uv_mutex_lock(&g_workers_mutex);
  /* unlink from g_workers */
  WorkerState** pp = &g_workers;
  while (*pp && *pp != ws) pp = &(*pp)->next;
  if (*pp == ws) *pp = ws->next;
  /* link into g_reap_list */
  ws->next = g_reap_list;
  g_reap_list = ws;
  uv_mutex_unlock(&g_workers_mutex);
}

/* GC finalizer for the Worker JS wrapper. It runs on the JS thread during GC.
 * It must NOT join threads or tear down a second QuickJS runtime (that races
 * with the parent's JS and caused SIGABRT). It only releases JS-side resources
 * and hands the native thread/runtime off to the shutdown reap list. */
static void worker_finalizer(JSRuntime* rt, JSValue val) {
  (void)rt;
  WorkerState* ws = (WorkerState*)JS_GetOpaque(val, js_worker_class_id);
  if (!ws) return;
  JS_SetOpaque(val, NULL);  /* prevent re-entry */

  /* wrapper being finalized implies it was unpinned (worker finished and the
   * user dropped their reference), so no 'message'/'exit' listener can fire. */
  worker_state_to_reap(ws);

  /* The pin was already released in parent_async_cb before this finalizer
   * could run (that is what made the wrapper collectable). Just clear any
   * leftover; all native resources (queues/script/thread/runtime/parent_async)
   * are released at shutdown after JS has stopped, to avoid double-free and
   * cross-runtime teardown races. */
  if (!JS_IsUndefined(ws->worker_obj)) {
    JS_FreeValue(ws->parent_ctx, ws->worker_obj);
    ws->worker_obj = JS_UNDEFINED;
  }
}

static JSClassDef worker_class = {
    "Worker",
    .finalizer = worker_finalizer,
};

/* ---- structured-clone serialization (borrowed from txiki.js) ----
 * JS_WriteObject2/ReadObject2 with JS_WRITE_OBJ_REFERENCE preserves object
 * identity (circular graphs, repeated references) and all QuickJS-native types
 * (ArrayBuffer/TypedArray, Date, RegExp, Map/Set, Error). Functions are not
 * clonable (Node structuredClone also rejects them).
 *
 * Cross-thread memory discipline: the serialized buffer is allocated by the
 * sender's runtime (js_malloc) and must be freed on the SENDER thread. Since a
 * message may be freed on the receiver thread, we copy the bytes into plain
 * malloc-owned memory before enqueueing — exactly the pattern txiki.js uses
 * for its channel messages. */
static uint8_t* value_to_bytes(JSContext* ctx, JSValue v, size_t* out_len,
                               void*** out_sabs, size_t* out_nsabs) {
  size_t len = 0;
  *out_sabs = NULL; *out_nsabs = 0;
  /* REFERENCE preserves object identity/circular graphs; SAB enables sharing
   * SharedArrayBuffer backing stores across runtimes (refcounted in runtime_sab.c). */
  int flags = JS_WRITE_OBJ_REFERENCE | JS_WRITE_OBJ_SAB;
  JSSABTab sab_tab = {NULL, 0};
  uint8_t* buf = JS_WriteObject2(ctx, &len, v, flags, &sab_tab);
  if (!buf) {
    JS_GetException(ctx); *out_len = 0;
    if (sab_tab.tab) js_free(ctx, sab_tab.tab);
    return NULL;
  }
  /* Copy serialized bytes into malloc-owned memory (sender runtime's js_free
   * must happen on the sender thread; the message may be freed on receiver). */
  uint8_t* copy = (uint8_t*)malloc(len ? len : 1);
  if (copy && len) memcpy(copy, buf, len);
  js_free(ctx, buf);

  /* Copy the SAB pointer list into malloc memory and dup each so the buffers
   * outlive this function; the message holds one ref per SAB until consumed. */
  if (sab_tab.len > 0) {
    void** sabs = (void**)malloc(sab_tab.len * sizeof(void*));
    if (sabs) {
      for (size_t i = 0; i < sab_tab.len; i++) sabs[i] = sab_tab.tab[i];
      /* jsrt_sab_setup registered sab_dup; call it via a synthesized ref:
       * the engine's writer does NOT dup for us, so produce-time dup is ours. */
      for (size_t i = 0; i < sab_tab.len; i++) jsrt_sab_dup_ptr(sabs[i]);
      *out_sabs = sabs; *out_nsabs = sab_tab.len;
    }
  }
  if (sab_tab.tab) js_free(ctx, sab_tab.tab);
  if (!copy) { *out_len = 0; return NULL; }
  *out_len = len;
  return copy;
}

static JSValue bytes_to_value(JSContext* ctx, const uint8_t* bytes, size_t len) {
  JSSABTab sab_tab = {NULL, 0};
  JSValue r = JS_ReadObject2(ctx, bytes, len, JS_READ_OBJ_REFERENCE | JS_READ_OBJ_SAB, &sab_tab);
  /* ReadObject2 sab_dup'd each restored SAB into the receiver runtime; the tab
   * is just the pointer list allocated by the engine — free the list itself. */
  if (sab_tab.tab) js_free(ctx, sab_tab.tab);
  if (JS_IsException(r)) { JS_GetException(ctx); return JS_UNDEFINED; }
  return r;
}

/* ---- transfer list handling (Node postMessage(value, transferList)) ----
 * Node's transfer list detaches the listed ArrayBuffers from the sender after
 * cloning. Since JS_WriteObject2 already copies the bytes into the serialized
 * blob, semantic transfer is achieved by detaching the originals AFTER a
 * successful serialization. Borrowing txiki.js structured-clone.js's atomicity:
 * validate the WHOLE list first (all ArrayBuffers), then detach all at once —
 * never a partial detach. On any invalid entry throw DataCloneError and clone
 * nothing. Returns 0 on success, -1 with a pending exception on error. */
/* An item is a valid transferable if it is an ArrayBuffer or a MessagePort
 * (recognized by its "_port" hidden property). */
static int is_transferable_item(JSContext* ctx, JSValueConst item) {
  if (JS_IsArrayBuffer(item)) return 1;
  JSValue pv = JS_GetPropertyStr(ctx, item, "_port");
  int is_port = !JS_IsUndefined(pv);
  JS_FreeValue(ctx, pv);
  return is_port;
}

static int transfer_validate(JSContext* ctx, JSValueConst transfer) {
  if (JS_IsUndefined(transfer) || JS_IsNull(transfer)) return 0;
  if (!JS_IsArray(ctx, transfer)) {
    JS_FreeValue(ctx, JS_ThrowTypeError(ctx, "postMessage transferList must be an array"));
    return -1;
  }
  JSValue len_v = JS_GetPropertyStr(ctx, transfer, "length");
  uint32_t n = 0;
  JS_ToUint32(ctx, &n, len_v);
  JS_FreeValue(ctx, len_v);
  for (uint32_t i = 0; i < n; i++) {
    JSValue item = JS_GetPropertyUint32(ctx, transfer, i);
    if (!is_transferable_item(ctx, item)) {
      JS_FreeValue(ctx, item);
      JS_FreeValue(ctx, JS_ThrowTypeError(ctx, "postMessage transferList item must be an ArrayBuffer or MessagePort"));
      return -1;
    }
    JS_FreeValue(ctx, item);
  }
  return 0;
}

static void transfer_detach(JSContext* ctx, JSValueConst transfer) {
  if (JS_IsUndefined(transfer) || JS_IsNull(transfer) || !JS_IsArray(ctx, transfer)) return;
  JSValue len_v = JS_GetPropertyStr(ctx, transfer, "length");
  uint32_t n = 0;
  JS_ToUint32(ctx, &n, len_v);
  JS_FreeValue(ctx, len_v);
  for (uint32_t i = 0; i < n; i++) {
    JSValue item = JS_GetPropertyUint32(ctx, transfer, i);
    if (JS_IsArrayBuffer(item)) JS_DetachArrayBuffer(ctx, item);
    JS_FreeValue(ctx, item);
  }
}

/* Serialize argv[0] with optional transfer list in argv[1]. Validates transfer
 * first (no detach on invalid), serializes, then detaches all transferred
 * buffers. Takes ownership semantics of value_to_bytes. Returns malloc buffer
 * or NULL with pending exception. */
static uint8_t* postmessage_serialize(JSContext* ctx, int argc, JSValueConst* argv, size_t* out_len,
                                      void*** out_sabs, size_t* out_nsabs) {
  JSValueConst transfer = (argc >= 2) ? argv[1] : JS_UNDEFINED;
  if (transfer_validate(ctx, transfer) < 0) { *out_len = 0; return NULL; }
  uint8_t* bytes = value_to_bytes(ctx, argv[0], out_len, out_sabs, out_nsabs);
  if (!bytes) return NULL;
  /* Detach only after a successful clone (atomic: all-or-nothing). */
  transfer_detach(ctx, transfer);
  return bytes;
}

/* ---- parent-side async callback: deliver worker->parent messages ---- */
static void parent_async_cb(uv_async_t* handle) {
  WorkerState* ws = (WorkerState*)handle->data;
  JSContext* ctx = ws->parent_ctx;
  MessageNode* node;
  while ((node = msgq_pop(&ws->to_parent))) {
    // Invoke listeners registered via Worker.on('message', fn) directly from
    // the _listeners map (Worker has no generic emit method).
    JSValue listeners = JS_GetPropertyStr(ctx, ws->worker_obj, "_listeners");
    JSValue arr = JS_GetPropertyStr(ctx, listeners, "message");
    if (JS_IsArray(ctx, arr)) {
      JSValue len = JS_GetPropertyStr(ctx, arr, "length");
      int32_t n = 0; JS_ToInt32(ctx, &n, len); JS_FreeValue(ctx, len);
      JSValue msg = bytes_to_value(ctx, node->bytes, node->len);
      /* Adopt transferred ports on the parent thread (its loop/ctx). */
      JSValue ports_arr = adopt_transferred_ports(ctx, node->ports, node->nports);
      for (int32_t i = 0; i < n; i++) {
        JSValue fn = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
        if (JS_IsFunction(ctx, fn)) {
          JSValue args[2] = {msg, ports_arr};
          JSValue ret = JS_Call(ctx, fn, ws->worker_obj, 2, args);
          JS_FreeValue(ctx, ret);
        }
        JS_FreeValue(ctx, fn);
      }
      JS_FreeValue(ctx, ports_arr);
      JS_FreeValue(ctx, msg);
    }
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, listeners);
    msgq_node_free(node);
  }
  if (atomic_load(&ws->finished) && !ws->exit_emitted) {
    ws->exit_emitted = true;  /* emit 'exit' exactly once */
    /* NOTE: we do NOT join / free the worker runtime here. This callback runs
     * inside parent JS execution; joining a thread or tearing down a second
     * QuickJS runtime here races with the parent's JS and caused intermittent
     * SIGABRT. All worker runtimes are reaped at shutdown in
     * jsrt_worker_threads_cleanup(), after JS has stopped. */
    JSValue listeners = JS_GetPropertyStr(ctx, ws->worker_obj, "_listeners");
    JSValue arr = JS_GetPropertyStr(ctx, listeners, "exit");
    if (JS_IsArray(ctx, arr)) {
      JSValue len = JS_GetPropertyStr(ctx, arr, "length");
      int32_t n = 0; JS_ToInt32(ctx, &n, len); JS_FreeValue(ctx, len);
      JSValue code = JS_NewInt32(ctx, 0);
      for (int32_t i = 0; i < n; i++) {
        JSValue fn = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
        if (JS_IsFunction(ctx, fn)) {
          JSValue ret = JS_Call(ctx, fn, ws->worker_obj, 1, &code);
          JS_FreeValue(ctx, ret);
        }
        JS_FreeValue(ctx, fn);
      }
      JS_FreeValue(ctx, code);
    }
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, listeners);

    /* Unpin the wrapper now that all messages + 'exit' have been delivered.
     * If the user has dropped their Worker reference, this drops it to zero
     * and the class finalizer runs (it only frees JS-side resources and moves
     * the native thread/runtime to the shutdown reap list — no cross-runtime
     * teardown here). Hold a temp ref across the drop in case a finalizer or
     * nested callback touches ws. */
    if (!JS_IsUndefined(ws->worker_obj)) {
      JSValue obj = ws->worker_obj;
      ws->worker_obj = JS_UNDEFINED;   /* clear BEFORE freeing (txiki pattern) */
      JS_FreeValue(ctx, obj);
    }
  }
}

/* ---- worker-thread parentPort.postMessage implementation ---- */
static JSValue worker_parentPort_postMessage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  WorkerState* ws = (WorkerState*)JS_GetOpaque(this_val, 0); /* set via class id below */
  if (!ws && argc >= 0) {
    /* fallback: state stored as hidden property */
    JSValue p = JS_GetPropertyStr(ctx, this_val, "_ws");
    if (!JS_IsUndefined(p)) { ws = (WorkerState*)(uintptr_t)ptr_from_js(ctx, p); JS_FreeValue(ctx, p); }
  }
  if (!ws || argc < 1) return JS_UNDEFINED;
  size_t len = 0; void** sabs = NULL; size_t nsabs = 0;
  uint8_t* bytes = postmessage_serialize(ctx, argc, argv, &len, &sabs, &nsabs);
  if (!bytes) return JS_EXCEPTION;  /* DataCloneError / TypeError pending */
  size_t nports = 0;
  uintptr_t* ports = collect_transfer_ports(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED, NULL, &nports);
  msgq_push(&ws->to_parent, bytes, len, sabs, nsabs, ports, nports);
  uv_async_send(ws->parent_async);
  return JS_UNDEFINED;
}

/* Minimal console.log for worker scripts (writes to stderr line). */
/* EventEmitter.on/emit over the _events map, usable inside a worker. */
static JSValue worker_port_on(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2 || !JS_IsFunction(ctx, argv[1])) return JS_UNDEFINED;
  const char* ev = JS_ToCString(ctx, argv[0]);
  if (!ev) return JS_UNDEFINED;
  JSValue events = JS_GetPropertyStr(ctx, this_val, "_events");
  JSValue arr = JS_GetPropertyStr(ctx, events, ev);
  if (!JS_IsArray(ctx, arr)) { arr = JS_NewArray(ctx); JS_SetPropertyStr(ctx, events, ev, JS_DupValue(ctx, arr)); }
  JSValue len = JS_GetPropertyStr(ctx, arr, "length");
  int32_t n = 0; JS_ToInt32(ctx, &n, len); JS_FreeValue(ctx, len);
  JS_SetPropertyUint32(ctx, arr, (uint32_t)n, JS_DupValue(ctx, argv[1]));
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, events); JS_FreeCString(ctx, ev);
  return JS_DupValue(ctx, this_val);
}
static JSValue worker_port_emit(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_UNDEFINED;
  const char* ev = JS_ToCString(ctx, argv[0]);
  if (!ev) return JS_UNDEFINED;
  JSValue events = JS_GetPropertyStr(ctx, this_val, "_events");
  JSValue arr = JS_GetPropertyStr(ctx, events, ev);
  if (JS_IsArray(ctx, arr)) {
    JSValue len = JS_GetPropertyStr(ctx, arr, "length");
    int32_t n = 0; JS_ToInt32(ctx, &n, len); JS_FreeValue(ctx, len);
    for (int32_t i = 0; i < n; i++) {
      JSValue fn = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
      if (JS_IsFunction(ctx, fn)) {
        JSValue ret = JS_Call(ctx, fn, this_val, argc - 1, argv + 1);
        JS_FreeValue(ctx, ret);
      }
      JS_FreeValue(ctx, fn);
    }
  }
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, events); JS_FreeCString(ctx, ev);
  return JS_UNDEFINED;
}

static JSValue worker_console_log(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  for (int i = 0; i < argc; i++) {
    if (i) fputc(' ', stderr);
    const char* s = JS_ToCString(ctx, argv[i]);
    if (s) { fputs(s, stderr); JS_FreeCString(ctx, s); }
  }
  fputc('\n', stderr);
  return JS_UNDEFINED;
}

/* ---- worker-side async callback: deliver parent->worker messages ---- */
static void worker_async_cb(uv_async_t* handle) {
  WorkerState* ws = (WorkerState*)handle->data;
  JSContext* ctx = ws->worker_ctx;
  JSValue port = ws->worker_port;
  if (!ctx || JS_IsUndefined(port)) { MessageNode* n; while ((n = msgq_pop(&ws->to_worker))) msgq_node_free(n); return; }
  MessageNode* node;
  while ((node = msgq_pop(&ws->to_worker))) {
    JSValue emit = JS_GetPropertyStr(ctx, port, "emit");
    if (JS_IsFunction(ctx, emit)) {
      JSValue msg = bytes_to_value(ctx, node->bytes, node->len);
      JSValue ev = JS_NewString(ctx, "message");
      /* Adopt transferred ports on the worker thread (its loop/ctx). */
      JSValue ports_arr = adopt_transferred_ports(ctx, node->ports, node->nports);
      JSValue args[3] = {ev, msg, ports_arr};
      JSValue ret = JS_Call(ctx, emit, port, 3, args);
      JS_FreeValue(ctx, ret);
      JS_FreeValue(ctx, ev);
      JS_FreeValue(ctx, msg);
      JS_FreeValue(ctx, ports_arr);
    }
    JS_FreeValue(ctx, emit);
    msgq_node_free(node);
  }
}

/* ---- worker thread entry ---- */
/* Interrupt handler installed only on the worker runtime. QuickJS calls this
 * at bytecode loop / function-call boundaries; returning non-zero aborts the
 * running JS with an internal exception. This is what makes terminate() able
 * to break out of an infinite JS loop that never returns to the event loop
 * (borrowed from txiki.js tjs__worker_interrupt_handler). The handler only
 * reads an atomic flag, so it is safe to fire from any point. */
static int worker_interrupt_handler(JSContext* ctx, void* opaque) {
  (void)ctx;
  WorkerState* ws = (WorkerState*)opaque;
  return ws ? atomic_load(&ws->terminating) : 0;
}

static void worker_thread_entry(void* arg) {
  WorkerState* ws = (WorkerState*)arg;

  // Use the full Node runtime so worker scripts get the standard globals
  // (require, Buffer, process, timers, fetch, ...) — matching Node semantics.
  // Initialization/teardown of process-global state (signal handlers, class-id
  // tables, atom caches, protocol registry) is serialized with g_rt_init_mutex;
  // execution still runs concurrently on each worker's own thread/runtime.
  // jsrt_compat_rt is thread-local (see quickjs-compat.c) so each thread binds
  // its own runtime during init.
  if (!g_rt_init_mutex_ready) {
    uv_mutex_init(&g_rt_init_mutex);
    g_rt_init_mutex_ready = 1;
  }
  uv_mutex_lock(&g_rt_init_mutex);
  JSRT_Runtime* wrt = JSRT_RuntimeNew();
  uv_mutex_unlock(&g_rt_init_mutex);
  if (!wrt) { atomic_store(&ws->finished, true); uv_async_send(ws->parent_async); return; }
  ws->full_rt = wrt;
  JSRuntime* jrt = wrt->rt;
  JSContext* ctx = wrt->ctx;
  ws->worker_ctx = ctx;
  /* Install the interrupt handler so parent terminate() can abort busy JS. */
  JS_SetInterruptHandler(jrt, worker_interrupt_handler, ws);

  JSValue global = wrt->global;

  // parentPort: postMessage + on/emit (minimal EventEmitter via _events map).
  JSValue port = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, port, "_ws", ptr_to_js(ctx, ws));
  JS_SetPropertyStr(ctx, port, "postMessage", JS_NewCFunction(ctx, worker_parentPort_postMessage, "postMessage", 2));
  JS_SetPropertyStr(ctx, port, "on", JS_NewCFunction(ctx, worker_port_on, "on", 2));
  JS_SetPropertyStr(ctx, port, "addEventListener", JS_NewCFunction(ctx, worker_port_on, "addEventListener", 2));
  JS_SetPropertyStr(ctx, port, "emit", JS_NewCFunction(ctx, worker_port_emit, "emit", 1));
  JS_SetPropertyStr(ctx, port, "_events", JS_NewObject(ctx));
  ws->worker_port = JS_DupValue(ctx, port);
  JS_SetPropertyStr(ctx, global, "parentPort", JS_DupValue(ctx, port));

  // Globals expected by worker scripts.
  JS_SetPropertyStr(ctx, global, "isMainThread", JS_FALSE);
  JS_SetPropertyStr(ctx, global, "threadId", JS_NewInt64(ctx, (int64_t)ws->thread_id));
  // worker_threads namespace in a worker: isMainThread=false, threadId,
  // parentPort. Worker/MessageChannel are not nested in workers.
  JSValue wt = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, wt, "isMainThread", JS_FALSE);
  JS_SetPropertyStr(ctx, wt, "threadId", JS_NewInt64(ctx, (int64_t)ws->thread_id));
  JS_SetPropertyStr(ctx, wt, "parentPort", JS_DupValue(ctx, port));
  JS_SetPropertyStr(ctx, global, "worker_threads", wt);

  // Minimal console (stdout) so worker scripts can log.
  JSValue console = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, console, "log", JS_NewCFunction(ctx, worker_console_log, "log", 1));
  JS_SetPropertyStr(ctx, global, "console", console);

  // Use the full runtime's own libuv loop so worker scripts' async operations
  // (setTimeout, fetch, fs, ...) and parent->worker message delivery share one
  // loop. This matches txiki.js (worker runs TJS_Run on its own runtime loop).
  uv_loop_t* loop = wrt->uv_loop;
  ws->worker_loop = loop;
  uv_async_init(loop, &ws->worker_async, worker_async_cb);
  ws->worker_async.data = ws;
  atomic_store(&ws->worker_async_ready, true);

  // Evaluate the worker script using the full runtime eval path so require()
  // and CJS modules work. JSRT_RuntimeEval handles module resolution; we then
  // await its result (microtasks / dynamic import) as a normal script run does.
  JSRT_EvalResult er = JSRT_RuntimeEval(wrt, "worker", ws->script, strlen(ws->script));
  if (er.is_error && er.error) {
    fprintf(stderr, "[worker] script error: %s\n", er.error);
    fflush(stderr);
  }
  JSRT_EvalResultFree(&er);

  // Deliver messages that the parent queued before/while the script ran (its
  // 'message' listeners are registered by now).
  worker_async_cb(&ws->worker_async);

  // Run the worker runtime loop until it goes idle or terminate() is requested.
  // A script with pending timers/network keeps the loop alive; a pure-compute
  // script drains immediately. The interrupt handler aborts busy JS loops.
  // Microtasks (nextTick + Promise jobs) are drained before every uv_run and
  // after every I/O batch, mirroring JSRT_RuntimeRun: in Node a nextTick queued
  // by the script runs before any timer/immediate callback.
  int guard = 0;
  while (!atomic_load(&ws->terminating) && guard++ < 100000) {
    if (!JSRT_RuntimeRunTicket(wrt)) break;
    if (uv_run(loop, UV_RUN_NOWAIT) == 0) {
      if (!JSRT_RuntimeRunTicket(wrt)) break;
      // No active handles; check once more then stop.
      if (uv_run(loop, UV_RUN_NOWAIT) == 0) break;
    }
  }

  uv_close((uv_handle_t*)&ws->worker_async, NULL);
  uv_run(loop, UV_RUN_NOWAIT);  /* process the close callback */

  /* Signal completion; the parent thread will join us and free the runtime.
   * We must NOT tear down the runtime here: its teardown drains the uv loop and
   * runs JS, and doing that concurrently with the parent's JS on a second
   * runtime triggers cross-runtime QuickJS state corruption (intermittent
   * SIGABRT / unknown-tag abort). Borrowing txiki.js worker_reap: the parent
   * owns the runtime lifetime and joins before freeing. */
  JS_FreeValue(ctx, ws->worker_port);  /* C-side handle ref (worker ctx still alive) */
  ws->worker_port = JS_UNDEFINED;
  atomic_store(&ws->finished, true);
  uv_async_send(ws->parent_async);
  /* NOTE: wrt / ctx / script are freed by the parent in worker_reap(). */
}

/* ---- Worker.postMessage (parent -> worker) ---- */
static JSValue js_worker_post_message(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue wp = JS_GetPropertyStr(ctx, this_val, "_ws");
  WorkerState* ws = JS_IsUndefined(wp) ? NULL : (WorkerState*)(uintptr_t)ptr_from_js(ctx, wp);
  JS_FreeValue(ctx, wp);
  if (!ws || argc < 1) return JS_UNDEFINED;
  size_t len = 0; void** sabs = NULL; size_t nsabs = 0;
  uint8_t* bytes = postmessage_serialize(ctx, argc, argv, &len, &sabs, &nsabs);
  if (!bytes) return JS_EXCEPTION;
  size_t nports = 0;
  uintptr_t* ports = collect_transfer_ports(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED, NULL, &nports);
  msgq_push(&ws->to_worker, bytes, len, sabs, nsabs, ports, nports);
  if (atomic_load(&ws->worker_async_ready)) uv_async_send(&ws->worker_async);
  return JS_UNDEFINED;
}

static JSValue js_worker_terminate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue wp = JS_GetPropertyStr(ctx, this_val, "_ws");
  WorkerState* ws = JS_IsUndefined(wp) ? NULL : (WorkerState*)(uintptr_t)ptr_from_js(ctx, wp);
  JS_FreeValue(ctx, wp);
  if (ws) {
    /* Signal the worker runtime's interrupt handler: this aborts busy JS loops
     * at the next bytecode/call boundary. Also wake its event loop so a worker
     * blocked in uv_run gets a chance to observe the flag and wind down. */
    atomic_store(&ws->terminating, true);
    if (atomic_load(&ws->worker_async_ready)) uv_async_send(&ws->worker_async);
  }
  /* Node: terminate() returns a Promise resolving to the exit code. */
  JSValue funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, funcs);
  if (JS_IsException(promise)) return promise;
  JSValue undef = JS_UNDEFINED;
  JSValue r = JS_Call(ctx, funcs[0], JS_UNDEFINED, 1, &undef);  /* resolve(0) */
  JS_FreeValue(ctx, r);
  JS_FreeValue(ctx, funcs[0]);
  JS_FreeValue(ctx, funcs[1]);
  return promise;
}

static JSValue js_worker_add_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2 || !JS_IsFunction(ctx, argv[1])) return JS_ThrowTypeError(ctx, "listener must be a function");
  const char* type = JS_ToCString(ctx, argv[0]);
  if (!type) return JS_EXCEPTION;
  JSValue listeners = JS_GetPropertyStr(ctx, this_val, "_listeners");
  JSValue arr = JS_GetPropertyStr(ctx, listeners, type);
  if (!JS_IsArray(ctx, arr)) { arr = JS_NewArray(ctx); JS_SetPropertyStr(ctx, listeners, type, JS_DupValue(ctx, arr)); }
  JSValue len = JS_GetPropertyStr(ctx, arr, "length");
  int32_t n = 0; JS_ToInt32(ctx, &n, len); JS_FreeValue(ctx, len);
  JS_SetPropertyUint32(ctx, arr, (uint32_t)n, JS_DupValue(ctx, argv[1]));
  JS_FreeValue(ctx, arr); JS_FreeValue(ctx, listeners); JS_FreeCString(ctx, type);
  return JS_DupValue(ctx, this_val);
}

/* ---- Worker constructor ---- */
static JSValue js_worker_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_ThrowTypeError(ctx, "Worker requires a script");
  char* script = NULL;   /* owned script SOURCE (not a filename) */
  bool is_eval = false;
  if (JS_IsString(argv[0])) {
    const char* s = JS_ToCString(ctx, argv[0]);
    if (s) script = strdup(s);
    JS_FreeCString(ctx, s);
  } else {
    JSValue p = JS_GetPropertyStr(ctx, argv[0], "eval");
    is_eval = JS_ToBool(ctx, p); JS_FreeValue(ctx, p);
    JSValue f = JS_GetPropertyStr(ctx, argv[0], is_eval ? "eval" : "filename");
    const char* s = JS_ToCString(ctx, f);
    if (s) script = strdup(s);
    JS_FreeCString(ctx, s);
    JS_FreeValue(ctx, f);
  }
  if (!script) return JS_ThrowTypeError(ctx, "Worker requires a script path or eval string");

  // A non-eval string is a FILE PATH: read its contents as the script source.
  if (!is_eval && JS_IsString(argv[0])) {
    FILE* fp = fopen(script, "rb");
    if (fp) {
      fseek(fp, 0, SEEK_END); long sz = ftell(fp); fseek(fp, 0, SEEK_SET);
      char* buf = (char*)malloc((size_t)sz + 1);
      if (buf) {
        size_t got = fread(buf, 1, (size_t)sz, fp); buf[got] = 0;
        free(script); script = buf;
      }
      fclose(fp);
    }
  }

  WorkerState* ws = (WorkerState*)calloc(1, sizeof(WorkerState));
  if (!ws) { free(script); return JS_ThrowOutOfMemory(ctx); }
  ws->parent_ctx = ctx;
  ws->script = script;
  ws->thread_id = g_next_thread_id++;
  uv_mutex_init(&ws->to_parent.mutex);
  uv_mutex_init(&ws->to_worker.mutex);

  JSValue obj = JS_NewObjectClass(ctx, js_worker_class_id);
  if (JS_IsException(obj)) { free(script); free(ws); return obj; }
  JS_SetOpaque(obj, ws);  /* finalizer owns WorkerState when wrapper is GC'd */
  JS_SetPropertyStr(ctx, obj, "threadId", JS_NewInt64(ctx, (int64_t)ws->thread_id));
  JS_SetPropertyStr(ctx, obj, "_ws", ptr_to_js(ctx, ws));
  JSValue listeners = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, obj, "_listeners", listeners);
  // Install methods directly on the instance (JS_NewCFunction2's constructor
  // ignores an overridden .prototype for objects it creates).
  JS_SetPropertyStr(ctx, obj, "postMessage", JS_NewCFunction(ctx, js_worker_post_message, "postMessage", 2));
  JS_SetPropertyStr(ctx, obj, "terminate", JS_NewCFunction(ctx, js_worker_terminate, "terminate", 0));
  JS_SetPropertyStr(ctx, obj, "on", JS_NewCFunction(ctx, js_worker_add_listener, "on", 2));
  JS_SetPropertyStr(ctx, obj, "addEventListener", JS_NewCFunction(ctx, js_worker_add_listener, "addEventListener", 2));
  /* Pin: keep the wrapper alive while the worker runs (so listeners receive
   * messages); released via unpin after 'exit' in parent_async_cb. The class
   * finalizer only runs once the pin is gone and the user dropped the object. */
  ws->worker_obj = JS_DupValue(ctx, obj);

  /* parent async on the main loop */
  JSRT_Runtime* rt = JS_GetContextOpaque(ctx);
  if (!rt || !rt->uv_loop) { JS_FreeValue(ctx, obj); free(ws); return JS_ThrowTypeError(ctx, "event loop unavailable"); }
  ws->parent_async = (uv_async_t*)malloc(sizeof(uv_async_t));
  uv_async_init(rt->uv_loop, ws->parent_async, parent_async_cb);
  ws->parent_async->data = ws;

  if (!g_rt_init_mutex_ready) {
    uv_mutex_init(&g_rt_init_mutex);
    g_rt_init_mutex_ready = 1;
  }
  worker_state_register(ws);
  uv_thread_create(&ws->thread, worker_thread_entry, ws);
  ws->started = true;
  return obj;
}

/* ---- module-level functions ---- */
static JSValue js_worker_isMainThread(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return JS_TRUE; }
static JSValue js_worker_parentPort(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return JS_NULL; }
static JSValue js_worker_threadId(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return JS_NewInt32(ctx, 0); }
static JSValue js_worker_getEnvData(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return JS_NewObject(ctx); }
static JSValue js_worker_setEnvData(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) { return JS_UNDEFINED; }

/* ---- MessageChannel (in-process ports via structured-clone queues) ----
 * Borrowed from txiki.js: each port is an owner of a malloc'd uv_async handle
 * registered on the parent loop. The peer posts serialized bytes into our
 * inbox and wakes our async handle; the callback drains the inbox on the loop
 * thread and emits 'message' to listeners registered on the port object. */
struct PortState {
  MsgQueue* in_q;          /* messages addressed to this port (mailbox, stable) */
  /* The next three fields form the "binding": which thread currently owns the
   * receive end. They migrate when the port is transferred across threads.
   * Guarded by lock: post sends via async, transfer/adopt replace the binding. */
  uv_mutex_t lock;
  uv_async_t* async;       /* wakeup handle on the CURRENT owner's loop */
  JSContext* ctx;          /* CURRENT owner thread's context */
  JSValue port_obj;        /* strong ref to CURRENT owner's JS wrapper */
  struct PortState* peer;  /* the other end of the channel (stable mailbox ref) */
  bool detached;           /* in transit: awaiting adopt on the receiver */
  struct PortState* next;  /* global list for shutdown cleanup */
};

static PortState* g_ports = NULL;

/* Build a JS MessagePort wrapper bound to a PortState (fwd decl; defined below
 * once the method functions exist). Used by constructor and port transfer. */
static JSValue make_port_obj(JSContext* ctx, PortState* p);

/* Deliver queued messages on the owning (loop) thread. */
static void messageport_async_cb(uv_async_t* handle) {
  PortState* self = (PortState*)handle->data;
  if (!self) return;
  JSContext* ctx = self->ctx;
  MessageNode* node;
  while ((node = msgq_pop(self->in_q))) {
    JSValue listeners = JS_GetPropertyStr(ctx, self->port_obj, "_listeners");
    JSValue arr = JS_GetPropertyStr(ctx, listeners, "message");
    if (JS_IsArray(ctx, arr)) {
      JSValue len = JS_GetPropertyStr(ctx, arr, "length");
      int32_t n = 0; JS_ToInt32(ctx, &n, len); JS_FreeValue(ctx, len);
      JSValue msg = bytes_to_value(ctx, node->bytes, node->len);
      /* Reconstruct transferred ports as wrappers bound to THIS thread/loop.
       * This is the receive side of a cross-thread (or same-thread) transfer:
       * each port gets a fresh async on this loop and a fresh wrapper. */
      JSValue ports_arr = adopt_transferred_ports(ctx, node->ports, node->nports);
      for (int32_t i = 0; i < n; i++) {
        JSValue fn = JS_GetPropertyUint32(ctx, arr, (uint32_t)i);
        if (JS_IsFunction(ctx, fn)) {
          JSValue args[2] = {msg, ports_arr};
          JSValue ret = JS_Call(ctx, fn, self->port_obj, 2, args);
          JS_FreeValue(ctx, ret);
        }
        JS_FreeValue(ctx, fn);
      }
      JS_FreeValue(ctx, ports_arr);
      JS_FreeValue(ctx, msg);
    }
    JS_FreeValue(ctx, arr);
    JS_FreeValue(ctx, listeners);
    msgq_node_free(node);
  }
}

/* Close callback for a transfer-detached port async handle. The handle was
 * uv_close'd on its owner thread; only its malloc'd memory is released here.
 * The PortState itself is owned by g_ports until shutdown and is NOT touched. */
static void port_async_detach_close_cb(uv_handle_t* handle) {
  handle->data = NULL;
  free(handle);
}

/* Extract transferred MessagePorts from a transfer list and MIGRATE their
 * binding off this thread. Port objects are recognized by "_port" (PortState*).
 *
 * Caller must be on the current owner thread of each port (tp->ctx == ctx),
 * which holds for postMessage invoked from JS on that runtime. Under tp->lock
 * we mark the port in transit and detach the old binding (async/ctx/wrapper);
 * the old async is uv_close'd here (legal: we are its loop's thread), and the
 * receiver will adopt it with a fresh binding on its own loop.
 *
 * Self-reference guard (txiki port_post): a port whose peer is the message
 * target would be delivered into a mailbox it already owns -> drop it.
 * Returns a malloc'd array of PortState pointers (caller frees); *n set. */
static uintptr_t* collect_transfer_ports(JSContext* ctx, JSValueConst transfer,
                                         PortState* target, size_t* n) {
  *n = 0;
  if (JS_IsUndefined(transfer) || JS_IsNull(transfer) || !JS_IsArray(ctx, transfer)) return NULL;
  JSValue lv = JS_GetPropertyStr(ctx, transfer, "length");
  uint32_t cnt = 0; JS_ToUint32(ctx, &cnt, lv); JS_FreeValue(ctx, lv);
  if (cnt == 0) return NULL;
  uintptr_t* out = (uintptr_t*)malloc(cnt * sizeof(uintptr_t));
  if (!out) return NULL;
  for (uint32_t i = 0; i < cnt; i++) {
    JSValue item = JS_GetPropertyUint32(ctx, transfer, i);
    JSValue pv = JS_GetPropertyStr(ctx, item, "_port");
    if (!JS_IsUndefined(pv)) {
      PortState* tp = (PortState*)(uintptr_t)ptr_from_js(ctx, pv);
      /* Self-reference guard: don't ship a port whose peer is the target. */
      if (tp && tp->ctx == ctx && tp != target && tp->peer != target && !tp->detached) {
        uv_async_t* old_async = NULL;
        JSValue old_obj = JS_UNDEFINED;
        uv_mutex_lock(&tp->lock);
        /* Re-check under lock (peer/target are stable, ctx/detached are not). */
        if (tp->ctx == ctx && !tp->detached) {
          old_async = tp->async;
          old_obj = tp->port_obj;
          tp->async = NULL;
          tp->ctx = NULL;
          tp->port_obj = JS_UNDEFINED;
          tp->detached = true;
          out[(*n)++] = (uintptr_t)tp;
        }
        uv_mutex_unlock(&tp->lock);
        if (old_async) uv_close((uv_handle_t*)old_async, port_async_detach_close_cb);
        /* Make the old JS wrapper inert: its _port is cleared so its
         * postMessage sees no PortState and no-ops. Free our C-side ref. */
        JS_SetPropertyStr(ctx, item, "_port", JS_UNDEFINED);
        if (!JS_IsUndefined(old_obj)) JS_FreeValue(ctx, old_obj);
      }
    }
    JS_FreeValue(ctx, pv);
    JS_FreeValue(ctx, item);
  }
  if (*n == 0) { free(out); return NULL; }
  return out;
}

/* Adopt transferred ports on the receiving thread. For each PortState carried
 * in a message, build a fresh JS wrapper and a fresh uv_async on THIS thread's
 * loop, becoming the new owner. Returns a JS array for the listener's 2nd arg. */
/* Wake a port's owner loop. The async handle may be migrating across threads
 * (transfer/adopt replace it under lock), so read it under the same lock.
 * uv_async_send is thread-safe; a NULL handle means the port is in transit and
 * the receiver will drain any queued messages once it adopts. */
static void port_signal(PortState* p) {
  uv_mutex_lock(&p->lock);
  uv_async_t* a = p->async;
  if (a) uv_async_send(a);
  uv_mutex_unlock(&p->lock);
}

static JSValue adopt_transferred_ports(JSContext* ctx, uintptr_t* ids, size_t n) {
  JSValue arr = JS_NewArray(ctx);
  JSRT_Runtime* rt = (JSRT_Runtime*)JS_GetContextOpaque(ctx);
  for (size_t k = 0; k < n; k++) {
    PortState* tp = (PortState*)ids[k];
    if (!tp) continue;
    JSValue pw = make_port_obj(ctx, tp);
    if (JS_IsUndefined(pw)) continue;
    uv_async_t* na = NULL;
    if (rt && rt->uv_loop) {
      na = (uv_async_t*)malloc(sizeof(uv_async_t));
      if (na) { uv_async_init(rt->uv_loop, na, messageport_async_cb); na->data = tp; }
    }
    uv_mutex_lock(&tp->lock);
    if (!JS_IsUndefined(tp->port_obj)) JS_FreeValue(tp->ctx, tp->port_obj);
    tp->port_obj = JS_DupValue(ctx, pw);
    tp->ctx = ctx;
    tp->async = na;
    tp->detached = false;  /* adopted: active on the new thread */
    uv_mutex_unlock(&tp->lock);
    JS_SetPropertyUint32(ctx, arr, (uint32_t)k, pw);
    JS_FreeValue(ctx, pw);
  }
  return arr;
}

static JSValue js_messageport_postMessage(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_UNDEFINED;
  JSValue pv = JS_GetPropertyStr(ctx, this_val, "_port");
  PortState* self = JS_IsUndefined(pv) ? NULL : (PortState*)(uintptr_t)ptr_from_js(ctx, pv);
  JS_FreeValue(ctx, pv);
  if (!self || self->detached) return JS_UNDEFINED;  /* detached port */
  PortState* peer = self->peer;
  if (!peer) return JS_UNDEFINED;
  size_t len = 0; void** sabs = NULL; size_t nsabs = 0;
  uint8_t* bytes = postmessage_serialize(ctx, argc, argv, &len, &sabs, &nsabs);
  if (!bytes) return JS_EXCEPTION;
  /* Collect transferred ports (argv[1] doubles as ArrayBuffer transfer list;
   * port items there are ignored by the ArrayBuffer validator, so accept both). */
  size_t nports = 0;
  uintptr_t* ports = collect_transfer_ports(ctx, argc >= 2 ? argv[1] : JS_UNDEFINED, peer, &nports);
  msgq_push(peer->in_q, bytes, len, sabs, nsabs, ports, nports);
  port_signal(peer);
  return JS_UNDEFINED;
}
static JSValue js_messageport_close(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  /* Detach: clear _peer so postMessage becomes a no-op afterwards. */
  JS_SetPropertyStr(ctx, this_val, "_peer", JS_UNDEFINED);
  JS_SetPropertyStr(ctx, this_val, "_port", JS_UNDEFINED);
  return JS_UNDEFINED;
}
static JSValue js_messageport_add_listener(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  return js_worker_add_listener(ctx, this_val, argc, argv);
}

/* Build a JS MessagePort wrapper bound to a PortState. */
static JSValue make_port_obj(JSContext* ctx, PortState* p) {
  JSValue obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, obj, "postMessage", JS_NewCFunction(ctx, js_messageport_postMessage, "postMessage", 2));
  JS_SetPropertyStr(ctx, obj, "on", JS_NewCFunction(ctx, js_messageport_add_listener, "on", 2));
  JS_SetPropertyStr(ctx, obj, "addEventListener", JS_NewCFunction(ctx, js_messageport_add_listener, "addEventListener", 2));
  JS_SetPropertyStr(ctx, obj, "close", JS_NewCFunction(ctx, js_messageport_close, "close", 0));
  JS_SetPropertyStr(ctx, obj, "start", JS_NewCFunction(ctx, js_messageport_close, "start", 0));
  JS_SetPropertyStr(ctx, obj, "_listeners", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, obj, "_port", ptr_to_js(ctx, (uintptr_t)p));  /* marks as transferable port */
  JS_SetPropertyStr(ctx, obj, "_peer", ptr_to_js(ctx, (uintptr_t)(p->peer ? p->peer : (PortState*)NULL)));
  return obj;
}

/* ---- structuredClone transfer hooks (see worker_threads.h) ---- */
int jsrt_port_is_transferable(JSContext* ctx, JSValueConst value) {
  if (!JS_IsObject(value)) return 0;
  JSValue pv = JS_GetPropertyStr(ctx, value, "_port");
  int yes = !JS_IsUndefined(pv);
  JS_FreeValue(ctx, pv);
  return yes;
}

/* Same-runtime transfer (structuredClone): the mailbox and its async handle
 * stay on this loop; only the JS wrapper is replaced. The old wrapper is made
 * inert (_port cleared) so its postMessage no-ops; the new wrapper becomes the
 * delivery target (p->port_obj). No thread migration, so we keep the async. */
JSValue jsrt_port_transfer_same_thread(JSContext* ctx, JSValueConst port) {
  JSValue pv = JS_GetPropertyStr(ctx, port, "_port");
  if (JS_IsUndefined(pv)) return JS_ThrowTypeError(ctx, "not a transferable MessagePort");
  PortState* p = (PortState*)(uintptr_t)ptr_from_js(ctx, pv);
  JS_FreeValue(ctx, pv);
  if (!p) return JS_ThrowTypeError(ctx, "invalid MessagePort");

  JSValue fresh = make_port_obj(ctx, p);
  if (JS_IsException(fresh)) return fresh;

  uv_mutex_lock(&p->lock);
  JSValue old_obj = p->port_obj;
  p->port_obj = JS_DupValue(ctx, fresh);
  uv_mutex_unlock(&p->lock);

  /* Detach the original JS wrapper handed to structuredClone. */
  JS_SetPropertyStr(ctx, port, "_port", JS_UNDEFINED);
  JS_SetPropertyStr(ctx, port, "_peer", JS_UNDEFINED);
  if (!JS_IsUndefined(old_obj)) JS_FreeValue(ctx, old_obj);
  return fresh;  /* caller owns this strong ref */
}

static JSValue js_message_channel_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_Runtime* rt = JS_GetContextOpaque(ctx);
  if (!rt || !rt->uv_loop) return JS_ThrowTypeError(ctx, "event loop unavailable");
  JSValue channel = JS_NewObject(ctx);
  PortState* p1 = (PortState*)calloc(1, sizeof(PortState));
  PortState* p2 = (PortState*)calloc(1, sizeof(PortState));
  uv_mutex_init(&p1->lock); uv_mutex_init(&p2->lock);
  p1->in_q = (MsgQueue*)malloc(sizeof(MsgQueue)); p2->in_q = (MsgQueue*)malloc(sizeof(MsgQueue));
  memset(p1->in_q, 0, sizeof(MsgQueue)); memset(p2->in_q, 0, sizeof(MsgQueue));
  uv_mutex_init(&p1->in_q->mutex); uv_mutex_init(&p2->in_q->mutex);
  p1->async = (uv_async_t*)malloc(sizeof(uv_async_t)); p2->async = (uv_async_t*)malloc(sizeof(uv_async_t));
  p1->ctx = ctx; p2->ctx = ctx;
  /* Initialize the async handles on the parent loop (they were malloc'd but
   * never uv_async_init'd before — postMessage on an uninitialized handle is
   * undefined behavior). */
  uv_async_init(rt->uv_loop, p1->async, messageport_async_cb);
  uv_async_init(rt->uv_loop, p2->async, messageport_async_cb);
  p1->async->data = p1;
  p2->async->data = p2;
  /* Register for shutdown cleanup. */
  workers_mutex_init();
  uv_mutex_lock(&g_workers_mutex);
  p1->next = g_ports; g_ports = p1;
  p2->next = g_ports; g_ports = p2;
  uv_mutex_unlock(&g_workers_mutex);

  JSValue port1 = JS_NewObject(ctx), port2 = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, port1, "postMessage", JS_NewCFunction(ctx, js_messageport_postMessage, "postMessage", 2));
  JS_SetPropertyStr(ctx, port2, "postMessage", JS_NewCFunction(ctx, js_messageport_postMessage, "postMessage", 2));
  JS_SetPropertyStr(ctx, port1, "on", JS_NewCFunction(ctx, js_messageport_add_listener, "on", 2));
  JS_SetPropertyStr(ctx, port2, "on", JS_NewCFunction(ctx, js_messageport_add_listener, "on", 2));
  JS_SetPropertyStr(ctx, port1, "close", JS_NewCFunction(ctx, js_messageport_close, "close", 0));
  JS_SetPropertyStr(ctx, port2, "close", JS_NewCFunction(ctx, js_messageport_close, "close", 0));
  JS_SetPropertyStr(ctx, port1, "start", JS_NewCFunction(ctx, js_messageport_close, "start", 0));
  JS_SetPropertyStr(ctx, port2, "start", JS_NewCFunction(ctx, js_messageport_close, "start", 0));
  JS_SetPropertyStr(ctx, port1, "_listeners", JS_NewObject(ctx));
  JS_SetPropertyStr(ctx, port2, "_listeners", JS_NewObject(ctx));
  p1->port_obj = JS_DupValue(ctx, port1); p2->port_obj = JS_DupValue(ctx, port2);
  p1->peer = p2; p2->peer = p1;
  JS_SetPropertyStr(ctx, port1, "_peer", ptr_to_js(ctx, (int64_t)(uintptr_t)p2));
  JS_SetPropertyStr(ctx, port2, "_peer", ptr_to_js(ctx, (int64_t)(uintptr_t)p1));
  JS_SetPropertyStr(ctx, port1, "_port", ptr_to_js(ctx, (uintptr_t)p1));  /* transferable marker + own handle */
  JS_SetPropertyStr(ctx, port2, "_port", ptr_to_js(ctx, (uintptr_t)p2));
  JS_SetPropertyStr(ctx, channel, "port1", port1);
  JS_SetPropertyStr(ctx, channel, "port2", port2);
  return channel;
}

JSValue JSRT_InitNodeWorkerThreads(JSContext* ctx) {
  /* Register the Worker wrapper class (finalizer releases unpinned wrappers). */
  if (js_worker_class_id == 0) {
    JS_NewClassID(&js_worker_class_id);
    JS_NewClass(JS_GetRuntime(ctx), js_worker_class_id, &worker_class);
  }

  JSValue m = JS_NewObject(ctx);
  JSValue proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, proto, "postMessage", JS_NewCFunction(ctx, js_worker_post_message, "postMessage", 2));
  JS_SetPropertyStr(ctx, proto, "terminate", JS_NewCFunction(ctx, js_worker_terminate, "terminate", 0));
  JS_SetPropertyStr(ctx, proto, "on", JS_NewCFunction(ctx, js_worker_add_listener, "on", 2));
  JS_SetPropertyStr(ctx, proto, "addEventListener", JS_NewCFunction(ctx, js_worker_add_listener, "addEventListener", 2));
  JSValue worker_cls = JS_NewCFunction2(ctx, js_worker_constructor, "Worker", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, worker_cls, "prototype", proto);
  JS_SetPropertyStr(ctx, m, "Worker", worker_cls);

  JSValue mc_cls = JS_NewCFunction2(ctx, js_message_channel_constructor, "MessageChannel", 0, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, m, "MessageChannel", mc_cls);
  // Node exposes these as value properties (not functions) on the module.
  JS_SetPropertyStr(ctx, m, "isMainThread", JS_TRUE);
  JS_SetPropertyStr(ctx, m, "parentPort", JS_NULL);
  JS_SetPropertyStr(ctx, m, "threadId", JS_NewInt32(ctx, 0));
  JS_SetPropertyStr(ctx, m, "getEnvironmentData", JS_NewCFunction(ctx, js_worker_getEnvData, "getEnvironmentData", 0));
  JS_SetPropertyStr(ctx, m, "setEnvironmentData", JS_NewCFunction(ctx, js_worker_setEnvData, "setEnvironmentData", 2));
  JS_SetPropertyStr(ctx, m, "SHARE_ENV", JS_NewInt32(ctx, 0));
  return m;
}

int js_node_worker_threads_init(JSContext* ctx, JSModuleDef* m) {
  JSValue wt = JSRT_InitNodeWorkerThreads(ctx);
  const char* names[] = {"Worker","MessageChannel","isMainThread","parentPort","threadId",
                         "getEnvironmentData","setEnvironmentData","SHARE_ENV","default",NULL};
  for (int i = 0; names[i]; i++) {
    JSValue v = JS_GetPropertyStr(ctx, wt, names[i]);
    JS_SetModuleExport(ctx, m, names[i], JS_DupValue(ctx, v));
    JS_FreeValue(ctx, v);
  }
  JS_FreeValue(ctx, wt);
  return 0;
}

/* ---- runtime shutdown cleanup (borrowed from txiki.js worker_reap) ----
 * Called after JS execution has stopped, while the uv loop and JSContext are
 * still alive. Safe teardown order:
 *   1. signal terminate() on every worker (interrupt handler + loop wakeup),
 *   2. join every worker thread (it no longer touches ws after exit),
 *   3. release C-owned JS refs / queues / script,
 *   4. uv_close the parent async handle (freed in its close callback during
 *      the runtime's subsequent uv_run), and unlink WorkerState.
 * Joining before freeing guarantees no worker thread dereferences a freed ws.
 */
static void worker_async_close_cb(uv_handle_t* handle) {
  free(handle->data);   /* data = WorkerState */
  free(handle);
}

static void port_async_close_cb(uv_handle_t* handle) {
  PortState* p = (PortState*)handle->data;
  free(p);
  free(handle);
}

/* Before freeing a worker runtime, reclaim any MessagePort whose binding is
 * currently owned by that worker's ctx. Its async handle lives on the worker
 * loop (still alive here), so close it with a handle-only callback; its JS
 * wrapper will be destroyed by JSRT_RuntimeFree's forced teardown, so we must
 * NOT FreeValue it with the parent ctx later — clear the handle now. */
static void reap_ports_owned_by_ctx(JSContext* owner_ctx) {
  workers_mutex_init();
  uv_mutex_lock(&g_workers_mutex);
  for (PortState* p = g_ports; p; p = p->next) {
    if (p->ctx != owner_ctx) continue;
    uv_mutex_lock(&p->lock);
    if (p->async && !uv_is_closing((uv_handle_t*)p->async)) {
      p->async->data = NULL;
      uv_close((uv_handle_t*)p->async, port_async_detach_close_cb);
    }
    p->async = NULL;
    p->ctx = NULL;
    p->port_obj = JS_UNDEFINED;  /* runtime free destroys the actual object */
    p->detached = false;
    uv_mutex_unlock(&p->lock);
  }
  uv_mutex_unlock(&g_workers_mutex);
}

void jsrt_worker_threads_cleanup(JSContext* ctx) {
  workers_mutex_init();

  /* Snapshot both live and finalized(reap) worker lists so we can drop the
   * lock while joining. No JS callbacks can run at shutdown. */
  uv_mutex_lock(&g_workers_mutex);
  WorkerState* snap = g_workers;
  g_workers = NULL;
  /* Append the reap list (wrappers already GC'd) to the snapshot. */
  WorkerState** tail = &snap;
  while (*tail) tail = &(*tail)->next;
  *tail = g_reap_list;
  g_reap_list = NULL;
  uv_mutex_unlock(&g_workers_mutex);

  /* Phase 1: request termination on all workers. */
  for (WorkerState* ws = snap; ws; ws = ws->next) {
    atomic_store(&ws->terminating, true);
    if (atomic_load(&ws->worker_async_ready)) uv_async_send(&ws->worker_async);
  }

  /* Phase 2: join all threads and reap runtimes on this (parent) thread.
   * Worker threads leave their runtime intact for the parent to free; a busy
   * loop is aborted by the interrupt handler installed at runtime creation. */
  for (WorkerState* ws = snap; ws; ws = ws->next) {
    if (ws->started) { uv_thread_join(&ws->thread); ws->started = false; }
    if (ws->full_rt) {
      /* Reclaim port bindings owned by this worker while its loop is alive. */
      reap_ports_owned_by_ctx(ws->worker_ctx);
      uv_mutex_lock(&g_rt_init_mutex);
      JSRT_RuntimeFree(ws->full_rt);
      uv_mutex_unlock(&g_rt_init_mutex);
      ws->full_rt = NULL;
    }
  }

  /* Phase 3: release resources. */
  for (WorkerState* ws = snap; ws; ) {
    WorkerState* next = ws->next;
    JS_FreeValue(ctx, ws->worker_obj);  /* release C-side strong ref */
    msgq_clear(&ws->to_parent);
    msgq_clear(&ws->to_worker);
    free(ws->script);
    uv_mutex_destroy(&ws->to_parent.mutex);
    uv_mutex_destroy(&ws->to_worker.mutex);
    if (ws->parent_async) {
      ws->parent_async->data = ws;
      uv_close((uv_handle_t*)ws->parent_async, worker_async_close_cb);
    } else {
      free(ws);
    }
    ws = next;
  }

  /* Phase 4: release MessageChannel ports (same-thread, no join needed). */
  PortState* ports = g_ports;
  g_ports = NULL;
  for (PortState* p = ports; p; ) {
    PortState* next = p->next;
    JS_FreeValue(ctx, p->port_obj);
    msgq_clear(p->in_q);
    uv_mutex_destroy(&p->in_q->mutex);
    free(p->in_q);
    if (p->async) {
      p->async->data = p;
      uv_close((uv_handle_t*)p->async, port_async_close_cb);
    } else {
      free(p);
    }
    p = next;
  }
}
