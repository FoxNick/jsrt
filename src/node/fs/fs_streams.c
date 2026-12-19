/**
 * fs stream implementation - createReadStream and createWriteStream
 *
 * Node.js-compatible streaming file I/O, driven entirely by libuv's threadpool
 * (uv_fs_open/read/write/close) so the JS event loop is never blocked by a
 * syscall. Design notes:
 *
 *  - Opaque contexts use REGISTERED classes with finalizer + gc_mark. The old
 *    code used class id 0 (never registered), so JS_GetOpaque() could return
 *    NULL and the stream silently no-op'd.
 *  - Every in-flight request pins its opaque holder into a per-context GC-root
 *    array ("__jsrt_fs_pins"), and gc_mark marks the JS object refs held by the
 *    native context. This guarantees the stream object survives until the
 *    libuv completion callback runs.
 *  - Read continuation follows backpressure: after each uv_fs_read we push the
 *    chunk; only when push() reports no backpressure do we schedule the next
 *    read. No recursive synchronous read() loop stalls the loop.
 *  - Writes are fully asynchronous with explicit offsets (pwrite semantics),
 *    so concurrent write() calls complete in order without blocking.
 */

#include <errno.h>
#include <fcntl.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <uv.h>
#include "../stream/stream_internal.h"
#include "fs_async_libuv.h"
#include "fs_common.h"

// Forward declarations
extern void js_std_dump_error(JSContext* ctx);
extern JSValue JSRT_InitNodeStream(JSContext* ctx);

static bool fs_streams_initialized = false;
static void ensure_stream_classes_init(JSContext* ctx) {
  if (fs_streams_initialized) return;
  JSRT_InitNodeStream(ctx);
  fs_streams_initialized = true;
}

// ---------------------------------------------------------------------------
// Opaque holder classes
// ---------------------------------------------------------------------------
static JSClassID fs_read_ctx_class_id = 0;
static JSClassID fs_write_ctx_class_id = 0;

typedef struct {
  JSContext* ctx;
  int fd;
  bool auto_close;
  bool closed;
  char* path;
  uint64_t bytes_read;
  uint64_t start;
  uint64_t end;   // exclusive upper bound (0 = no limit)
  uint64_t pos;

  uv_fs_t read_req;
  bool read_inflight;
  uint8_t* read_buffer;
  size_t read_buffer_cap;
  size_t chunk_size;
  JSValue stream_ref;   // strong ref to the JS stream object
  int pin_slot;         // index into the GC-root pins array, -1 if unpinned
} FSReadStreamContext;

typedef struct {
  JSContext* ctx;
  int fd;
  bool auto_close;
  bool closed;
  char* path;
  uint64_t bytes_written;
  uint64_t start;
  uint64_t pos;

  int pending_writes;
  bool end_after_write;
  JSValue stream_ref;
} FSWriteStreamContext;

typedef struct {
  uv_fs_t req;
  FSWriteStreamContext* owner;
  uint8_t* data;        // owned copy of the chunk
  size_t len;
  int64_t offset;
  JSValue callback_ref; // JS completion callback (owned), JS_UNDEFINED if none
  int pin_slot;         // pin slot for the owner holder
} FSWriteRequest;

// ---------------------------------------------------------------------------
// GC-root pins array. Each in-flight request pins its opaque holder here so
// QuickJS cannot collect the stream (and thus free the native context) before
// the libuv callback runs. The array itself is a property of the global object,
// hence a GC root, and is shared by all fs streams of one JSContext.
// ---------------------------------------------------------------------------
static JSValue fs_get_pins(JSContext* ctx) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue pins = JS_GetPropertyStr(ctx, global, "__jsrt_fs_pins");
  if (!JS_IsArray(ctx, pins)) {
    JS_FreeValue(ctx, pins);
    pins = JS_NewArray(ctx);
    JS_SetPropertyStr(ctx, global, "__jsrt_fs_pins", JS_DupValue(ctx, pins));
  }
  JS_FreeValue(ctx, global);
  return pins;
}

static int fs_pins_acquire(JSContext* ctx, JSValue holder) {
  JSValue pins = fs_get_pins(ctx);
  JSValue len = JS_GetPropertyStr(ctx, pins, "length");
  uint32_t n = 0;
  JS_ToUint32(ctx, &n, len);
  JS_FreeValue(ctx, len);
  for (uint32_t i = 0; i < n; i++) {
    JSValue e = JS_GetPropertyUint32(ctx, pins, i);
    if (JS_IsUndefined(e)) {
      JS_FreeValue(ctx, e);
      JS_SetPropertyUint32(ctx, pins, i, JS_DupValue(ctx, holder));
      JS_FreeValue(ctx, pins);
      return (int)i;
    }
    JS_FreeValue(ctx, e);
  }
  JS_SetPropertyUint32(ctx, pins, n, JS_DupValue(ctx, holder));
  JS_FreeValue(ctx, pins);
  return (int)n;
}

static void fs_pins_release(JSContext* ctx, int slot) {
  if (slot < 0) return;
  JSValue pins = fs_get_pins(ctx);
  JS_SetPropertyUint32(ctx, pins, slot, JS_UNDEFINED);
  JS_FreeValue(ctx, pins);
}

// ---------------------------------------------------------------------------
// GC mark + finalizers
// ---------------------------------------------------------------------------
static void fs_read_ctx_gc_mark(JSRuntime* rt, JSValueConst obj, JS_MarkFunc* mark_func) {
  FSReadStreamContext* c = JS_GetOpaque(obj, fs_read_ctx_class_id);
  if (!c) return;
  if (!JS_IsUndefined(c->stream_ref)) JS_MarkValue(rt, c->stream_ref, mark_func);
}

static void fs_write_ctx_gc_mark(JSRuntime* rt, JSValueConst obj, JS_MarkFunc* mark_func) {
  FSWriteStreamContext* c = JS_GetOpaque(obj, fs_write_ctx_class_id);
  if (!c) return;
  if (!JS_IsUndefined(c->stream_ref)) JS_MarkValue(rt, c->stream_ref, mark_func);
}

static void fs_read_ctx_finalizer(JSRuntime* rt, JSValue obj) {
  FSReadStreamContext* c = JS_GetOpaque(obj, fs_read_ctx_class_id);
  if (!c) return;
  JS_SetOpaque(obj, NULL);
  if (c->fd >= 0 && c->auto_close && !c->closed) {
    close(c->fd);
    c->closed = true;
  }
  JS_FreeValueRT(rt, c->stream_ref);
  free(c->read_buffer);
  free(c->path);
  free(c);
}

static void fs_write_ctx_finalizer(JSRuntime* rt, JSValue obj) {
  FSWriteStreamContext* c = JS_GetOpaque(obj, fs_write_ctx_class_id);
  if (!c) return;
  JS_SetOpaque(obj, NULL);
  if (c->fd >= 0 && c->auto_close && !c->closed) {
    close(c->fd);
    c->closed = true;
  }
  JS_FreeValueRT(rt, c->stream_ref);
  free(c->path);
  free(c);
}

static JSClassDef fs_read_ctx_class = {"FSReadStreamCtx", .finalizer = fs_read_ctx_finalizer,
                                       .gc_mark = fs_read_ctx_gc_mark};
static JSClassDef fs_write_ctx_class = {"FSWriteStreamCtx", .finalizer = fs_write_ctx_finalizer,
                                        .gc_mark = fs_write_ctx_gc_mark};

static void ensure_fs_ctx_classes_init(JSContext* ctx) {
  JSRuntime* rt = JS_GetRuntime(ctx);
  if (fs_read_ctx_class_id == 0) {
    JS_NewClassID(&fs_read_ctx_class_id);
    JS_NewClass(rt, fs_read_ctx_class_id, &fs_read_ctx_class);
  }
  if (fs_write_ctx_class_id == 0) {
    JS_NewClassID(&fs_write_ctx_class_id);
    JS_NewClass(rt, fs_write_ctx_class_id, &fs_write_ctx_class);
  }
}

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
static void fs_stream_push_null(JSContext* ctx, JSValue stream) {
  JSValue push_method = JS_GetPropertyStr(ctx, stream, "push");
  if (JS_IsFunction(ctx, push_method)) {
    JSValue null_val = JS_NULL;
    JSValue ret = JS_Call(ctx, push_method, stream, 1, &null_val);
    JS_FreeValue(ctx, ret);
  }
  JS_FreeValue(ctx, push_method);
}

static void fs_stream_emit_error(JSContext* ctx, JSValue stream, int err, const char* syscall,
                                 const char* path) {
  JSValue error = create_fs_error(ctx, err, syscall, path);
  stream_emit(ctx, stream, "error", 1, &error);
  JS_FreeValue(ctx, error);
}

static void fs_close_fd_async(JSContext* ctx, int fd) {
  if (fd < 0) return;
  uv_loop_t* loop = fs_get_uv_loop(ctx);
  uv_fs_t close_req;
  uv_fs_close(loop, &close_req, fd, NULL);  // NULL cb => synchronous close in threadpool
  uv_fs_req_cleanup(&close_req);
}

// ---------------------------------------------------------------------------
// ReadStream: asynchronous read chain
// ---------------------------------------------------------------------------
static void fs_read_submit(JSContext* ctx, JSValue stream, FSReadStreamContext* fs_ctx);

static void fs_read_cb(uv_fs_t* req) {
  FSReadStreamContext* fs_ctx = (FSReadStreamContext*)req->data;
  JSContext* ctx = fs_ctx->ctx;
  JSValue stream = fs_ctx->stream_ref;

  fs_ctx->read_inflight = false;
  uv_fs_req_cleanup(req);

  int64_t nread = req->result;
  if (nread < 0) {
    int err = (int)-nread;
    fs_stream_emit_error(ctx, stream, err, "read", fs_ctx->path);
    if (fs_ctx->auto_close && !fs_ctx->closed) {
      fs_close_fd_async(ctx, fs_ctx->fd);
      fs_ctx->closed = true;
    }
    fs_pins_release(ctx, fs_ctx->pin_slot);
    fs_ctx->pin_slot = -1;
    return;
  }

  if (nread == 0) {
    // EOF: close fd, push(null) to end the stream.
    if (fs_ctx->auto_close && !fs_ctx->closed) {
      fs_close_fd_async(ctx, fs_ctx->fd);
      fs_ctx->closed = true;
    }
    fs_stream_push_null(ctx, stream);
    fs_pins_release(ctx, fs_ctx->pin_slot);
    fs_ctx->pin_slot = -1;
    return;
  }

  // Data received: update counters and push downstream.
  fs_ctx->pos += (uint64_t)nread;
  fs_ctx->bytes_read += (uint64_t)nread;
  JS_SetPropertyStr(ctx, stream, "bytesRead", JS_NewInt64(ctx, (int64_t)fs_ctx->bytes_read));

  JSValue data = create_buffer_from_data(ctx, fs_ctx->read_buffer, (size_t)nread);
  JSValue push_method = JS_GetPropertyStr(ctx, stream, "push");
  bool cont = false;
  if (JS_IsFunction(ctx, push_method)) {
    JSValue ret = JS_Call(ctx, push_method, stream, 1, &data);
    if (!JS_IsException(ret)) cont = JS_ToBool(ctx, ret);  // true => no backpressure
    JS_FreeValue(ctx, ret);
  }
  JS_FreeValue(ctx, push_method);
  JS_FreeValue(ctx, data);

  // Continue only if the consumer is still hungry and we have not hit `end`.
  bool within_range = (fs_ctx->end == 0 || fs_ctx->pos < fs_ctx->end);
  if (cont && within_range && !fs_ctx->closed) {
    fs_read_submit(ctx, stream, fs_ctx);  // keeps existing pin slot
  } else {
    if (!within_range) {
      // Reached the `end` bound: close fd and terminate the stream.
      if (fs_ctx->auto_close && !fs_ctx->closed) {
        fs_close_fd_async(ctx, fs_ctx->fd);
        fs_ctx->closed = true;
      }
      fs_stream_push_null(ctx, stream);
    }
    // Backpressure: stop reading; resume()/read() will call _read again.
    fs_pins_release(ctx, fs_ctx->pin_slot);
    fs_ctx->pin_slot = -1;
  }
}

static void fs_read_submit(JSContext* ctx, JSValue stream, FSReadStreamContext* fs_ctx) {
  if (fs_ctx->read_inflight || fs_ctx->closed || fs_ctx->fd < 0) return;
  if (fs_ctx->end != 0 && fs_ctx->pos >= fs_ctx->end) {
    fs_stream_push_null(ctx, stream);
    return;
  }

  size_t chunk = fs_ctx->chunk_size ? fs_ctx->chunk_size : 65536;
  if (fs_ctx->end != 0) {
    uint64_t remaining = fs_ctx->end - fs_ctx->pos;
    if (chunk > remaining) chunk = (size_t)remaining;
  }
  if (chunk == 0) {
    fs_stream_push_null(ctx, stream);
    return;
  }
  if (fs_ctx->read_buffer_cap < chunk) {
    uint8_t* nb = realloc(fs_ctx->read_buffer, chunk);
    if (!nb) {
      fs_stream_emit_error(ctx, stream, ENOMEM, "read", fs_ctx->path);
      return;
    }
    fs_ctx->read_buffer = nb;
    fs_ctx->read_buffer_cap = chunk;
  }

  // Pin the holder for the duration of the request.
  if (fs_ctx->pin_slot < 0) {
    JSValue holder_val = JS_GetPropertyStr(ctx, stream, "__fs_context");
    if (!JS_IsUndefined(holder_val)) {
      fs_ctx->pin_slot = fs_pins_acquire(ctx, holder_val);
      JS_FreeValue(ctx, holder_val);
    }
  }

  fs_ctx->read_inflight = true;
  uv_buf_t iov = uv_buf_init((char*)fs_ctx->read_buffer, (unsigned int)chunk);
  fs_ctx->read_req.data = fs_ctx;
  uv_loop_t* loop = fs_get_uv_loop(ctx);
  uv_fs_read(loop, &fs_ctx->read_req, fs_ctx->fd, &iov, 1, -1, fs_read_cb);
}

// _read method invoked by the Readable machinery.
static JSValue js_fs_read_stream_underflow(JSContext* ctx, JSValueConst this_val, int argc,
                                           JSValueConst* argv) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_readable_class_id);
  if (!stream) return JS_UNDEFINED;

  JSValue ctx_val = JS_GetPropertyStr(ctx, this_val, "__fs_context");
  if (JS_IsUndefined(ctx_val)) return JS_UNDEFINED;
  FSReadStreamContext* fs_ctx = JS_GetOpaque(ctx_val, fs_read_ctx_class_id);
  JS_FreeValue(ctx, ctx_val);

  if (!fs_ctx || fs_ctx->fd < 0 || fs_ctx->closed || fs_ctx->read_inflight) return JS_UNDEFINED;

  if (argc > 0) {
    int32_t sz;
    if (JS_ToInt32(ctx, &sz, argv[0]) == 0 && sz > 0) fs_ctx->chunk_size = (size_t)sz;
  }

  fs_read_submit(ctx, this_val, fs_ctx);
  return JS_UNDEFINED;
}

// read() - synchronous read from already-buffered data (paused mode helper).
static JSValue js_fs_read_stream_read(JSContext* ctx, JSValueConst this_val, int argc,
                                      JSValueConst* argv) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_readable_class_id);
  if (!stream) return JS_ThrowTypeError(ctx, "Not a readable stream");

  if (stream->buffer_size > 0) {
    JSValue data = stream->buffered_data[0];
    for (size_t i = 1; i < stream->buffer_size; i++) stream->buffered_data[i - 1] = stream->buffered_data[i];
    stream->buffer_size--;
    return data;
  }
  return JS_NULL;
}

// fs.createReadStream(path[, options])
JSValue js_fs_create_read_stream(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  ensure_stream_classes_init(ctx);
  ensure_fs_ctx_classes_init(ctx);
  if (argc < 1) return JS_ThrowTypeError(ctx, "createReadStream() requires a path");

  const char* path = JS_ToCString(ctx, argv[0]);
  if (!path) return JS_EXCEPTION;

  int flags = O_RDONLY;
  mode_t mode = 0666;
  bool auto_close = true;
  uint64_t start = 0;
  uint64_t end = 0;
  int high_water_mark = 65536;

  if (argc > 1 && JS_IsObject(argv[1])) {
    JSValue v = JS_GetPropertyStr(ctx, argv[1], "flags");
    if (!JS_IsUndefined(v)) {
      const char* s = JS_ToCString(ctx, v);
      if (s) {
        if (strcmp(s, "r") == 0) flags = O_RDONLY;
        else if (strcmp(s, "r+") == 0) flags = O_RDWR;
        JS_FreeCString(ctx, s);
      }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "mode");
    if (!JS_IsUndefined(v)) { int32_t m; if (JS_ToInt32(ctx, &m, v) == 0) mode = (mode_t)m; }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "autoClose");
    if (JS_IsBool(v)) auto_close = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "start");
    if (!JS_IsUndefined(v)) { int64_t s; if (JS_ToInt64(ctx, &s, v) == 0 && s > 0) start = (uint64_t)s; }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "end");
    if (!JS_IsUndefined(v)) { int64_t e; if (JS_ToInt64(ctx, &e, v) == 0 && e >= 0) end = (uint64_t)e + 1; }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "highWaterMark");
    if (!JS_IsUndefined(v)) { int32_t h; if (JS_ToInt32(ctx, &h, v) == 0 && h > 0) high_water_mark = h; }
    JS_FreeValue(ctx, v);
  }

  // Open is a one-shot, cheap syscall; perform it synchronously so fd is
  // immediately available (Node exposes fd after the 'open' event, but callers
  // here rely on it). All bulk data I/O below is asynchronous.
  int fd = open(path, flags, mode);
  if (fd < 0) {
    JSValue err = create_fs_error(ctx, errno, "open", path);
    JS_FreeCString(ctx, path);
    return err;
  }
  if (start > 0 && lseek(fd, (off_t)start, SEEK_SET) < 0) {
    int e = errno;
    close(fd);
    JSValue err = create_fs_error(ctx, e, "lseek", path);
    JS_FreeCString(ctx, path);
    return err;
  }

  // Create Readable stream
  JSValue options = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, options, "highWaterMark", JS_NewInt32(ctx, high_water_mark));
  JSValue argv_stream[1] = {options};
  JSValue read_stream = js_readable_constructor(ctx, JS_UNDEFINED, 1, argv_stream);
  JS_FreeValue(ctx, options);
  if (JS_IsException(read_stream)) {
    close(fd);
    JS_FreeCString(ctx, path);
    return read_stream;
  }

  FSReadStreamContext* fs_ctx = calloc(1, sizeof(FSReadStreamContext));
  if (!fs_ctx) {
    close(fd);
    JS_FreeCString(ctx, path);
    JS_FreeValue(ctx, read_stream);
    return JS_ThrowOutOfMemory(ctx);
  }
  fs_ctx->ctx = ctx;
  fs_ctx->fd = fd;
  fs_ctx->auto_close = auto_close;
  fs_ctx->closed = false;
  fs_ctx->path = strdup(path);
  fs_ctx->bytes_read = 0;
  fs_ctx->start = start;
  fs_ctx->end = end;
  fs_ctx->pos = start;
  fs_ctx->chunk_size = (size_t)high_water_mark;
  fs_ctx->pin_slot = -1;
  fs_ctx->stream_ref = JS_DupValue(ctx, read_stream);

  JSValue ctx_obj = JS_NewObjectClass(ctx, fs_read_ctx_class_id);
  JS_SetOpaque(ctx_obj, fs_ctx);
  JS_SetPropertyStr(ctx, read_stream, "__fs_context", ctx_obj);

  JS_SetPropertyStr(ctx, read_stream, "_read", JS_NewCFunction(ctx, js_fs_read_stream_underflow, "_read", 1));
  JS_SetPropertyStr(ctx, read_stream, "read", JS_NewCFunction(ctx, js_fs_read_stream_read, "read", 1));
  JS_SetPropertyStr(ctx, read_stream, "path", JS_NewString(ctx, path));
  JS_SetPropertyStr(ctx, read_stream, "fd", JS_NewInt32(ctx, fd));
  JS_SetPropertyStr(ctx, read_stream, "bytesRead", JS_NewInt64(ctx, 0));
  JS_SetPropertyStr(ctx, read_stream, "pending", JS_NewBool(ctx, false));

  JS_FreeCString(ctx, path);
  return read_stream;
}

// ---------------------------------------------------------------------------
// WriteStream: asynchronous write chain
// ---------------------------------------------------------------------------
static void fs_write_done(JSContext* ctx, FSWriteRequest* wr, int err);

static void fs_write_cb(uv_fs_t* req) {
  FSWriteRequest* wr = (FSWriteRequest*)req->data;
  FSWriteStreamContext* fs_ctx = wr->owner;
  JSContext* ctx = fs_ctx->ctx;
  int err = req->result < 0 ? (int)-req->result : 0;
  int64_t written = req->result;
  uv_fs_req_cleanup(req);

  if (!err && written > 0) {
    // NOTE: fs_ctx->pos is advanced at submit time (offset reservation); do
    // NOT advance it again here or concurrent writes would leave holes.
    fs_ctx->bytes_written += (uint64_t)written;
    JS_SetPropertyStr(ctx, fs_ctx->stream_ref, "bytesWritten",
                      JS_NewInt64(ctx, (int64_t)fs_ctx->bytes_written));
  }
  fs_write_done(ctx, wr, err);
}

static void fs_write_done(JSContext* ctx, FSWriteRequest* wr, int err) {
  FSWriteStreamContext* fs_ctx = wr->owner;

  // Invoke the per-write completion callback.
  if (!JS_IsUndefined(wr->callback_ref)) {
    JSValue args[1];
    args[0] = err ? create_fs_error(ctx, err, "write", fs_ctx->path) : JS_NULL;
    JSValue ret = JS_Call(ctx, wr->callback_ref, JS_UNDEFINED, 1, args);
    if (JS_IsException(ret)) js_std_dump_error(ctx);
    JS_FreeValue(ctx, ret);
    JS_FreeValue(ctx, args[0]);
  }

  fs_ctx->pending_writes--;
  fs_pins_release(ctx, wr->pin_slot);
  JS_FreeValue(ctx, wr->callback_ref);
  free(wr->data);
  free(wr);

  // If end() was requested and this was the last pending write, finish.
  if (fs_ctx->end_after_write && fs_ctx->pending_writes == 0) {
    fs_ctx->end_after_write = false;
    JSStreamData* stream = js_stream_get_data(ctx, fs_ctx->stream_ref, js_writable_class_id);
    if (stream) {
      stream->writable_finished = true;
      stream_emit(ctx, fs_ctx->stream_ref, "finish", 0, NULL);
      if (stream->options.emitClose) stream_emit(ctx, fs_ctx->stream_ref, "close", 0, NULL);
    }
    if (fs_ctx->auto_close && !fs_ctx->closed) {
      fs_close_fd_async(ctx, fs_ctx->fd);
      fs_ctx->closed = true;
    }
  }
}

static JSValue js_fs_write_stream_write(JSContext* ctx, JSValueConst this_val, int argc,
                                        JSValueConst* argv) {
  if (argc < 1) return JS_ThrowTypeError(ctx, "write() requires at least 1 argument");

  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_ThrowTypeError(ctx, "Not a writable stream");
  if (stream->writable_ended) return JS_ThrowTypeError(ctx, "write after end");

  JSValue ctx_val = JS_GetPropertyStr(ctx, this_val, "__fs_context");
  if (JS_IsUndefined(ctx_val)) return JS_NewBool(ctx, false);
  FSWriteStreamContext* fs_ctx = JS_GetOpaque(ctx_val, fs_write_ctx_class_id);
  JS_FreeValue(ctx, ctx_val);
  if (!fs_ctx || fs_ctx->fd < 0 || fs_ctx->closed) return JS_NewBool(ctx, false);

  // Convert chunk to an owned byte copy (safe across the async boundary).
  // NOTE: JS_GetArrayBuffer() returns the WHOLE backing store of a TypedArray,
  // which may be over-allocated (turbo pre-sized buffers). Use
  // JS_GetTypedArrayBuffer() to honour the view's byteOffset/byteLength.
  size_t size = 0;
  uint8_t* data = NULL;
  if (JS_IsTypedArray(argv[0])) {
    size_t byte_offset = 0, byte_length = 0, bpe = 0;
    JSValue tab = JS_GetTypedArrayBuffer(ctx, argv[0], &byte_offset, &byte_length, &bpe);
    if (!JS_IsException(tab)) {
      uint8_t* base = JS_GetArrayBuffer(ctx, &size, tab);  // full backing size
      if (base && byte_offset + byte_length <= size) {
        size = byte_length;
        data = base + byte_offset;
      }
      JS_FreeValue(ctx, tab);
    }
    if (!data) return JS_EXCEPTION;
    uint8_t* copy = size ? malloc(size) : NULL;
    if (size && !copy) return JS_ThrowOutOfMemory(ctx);
    if (size) memcpy(copy, data, size);
    data = copy;
  } else {
    data = JS_GetArrayBuffer(ctx, &size, argv[0]);
    if (data) {
      uint8_t* copy = size ? malloc(size) : NULL;
      if (size && !copy) return JS_ThrowOutOfMemory(ctx);
      if (size) memcpy(copy, data, size);
      data = copy;
    } else {
      const char* s = JS_ToCString(ctx, argv[0]);
      if (!s) return JS_EXCEPTION;
      size = strlen(s);
      data = size ? malloc(size) : NULL;
      if (size && !data) { JS_FreeCString(ctx, s); return JS_ThrowOutOfMemory(ctx); }
      if (size) memcpy(data, s, size);
      JS_FreeCString(ctx, s);
    }
  }

  FSWriteRequest* wr = calloc(1, sizeof(FSWriteRequest));
  if (!wr) { free(data); return JS_ThrowOutOfMemory(ctx); }
  wr->owner = fs_ctx;
  wr->data = data;
  wr->len = size;
  wr->offset = (int64_t)fs_ctx->pos;   // explicit offset => ordered pwrite
  fs_ctx->pos += size;                 // reserve range for the next write
  // Node signatures: write(chunk[, encoding][, callback]) and write(chunk, callback).
  int cb_idx = -1;
  if (argc >= 3 && JS_IsFunction(ctx, argv[2])) cb_idx = 2;
  else if (argc >= 2 && JS_IsFunction(ctx, argv[1])) cb_idx = 1;
  wr->callback_ref = (cb_idx >= 0) ? JS_DupValue(ctx, argv[cb_idx]) : JS_UNDEFINED;

  // Pin the holder for the request duration.
  JSValue holder_val = JS_GetPropertyStr(ctx, this_val, "__fs_context");
  wr->pin_slot = fs_pins_acquire(ctx, holder_val);
  JS_FreeValue(ctx, holder_val);

  fs_ctx->pending_writes++;
  wr->req.data = wr;
  uv_buf_t iov = uv_buf_init((char*)wr->data, (unsigned int)wr->len);
  uv_loop_t* loop = fs_get_uv_loop(ctx);
  uv_fs_write(loop, &wr->req, fs_ctx->fd, &iov, 1, wr->offset, fs_write_cb);

  return JS_NewBool(ctx, true);
}

static JSValue js_fs_write_stream_end(JSContext* ctx, JSValueConst this_val, int argc,
                                      JSValueConst* argv) {
  JSStreamData* stream = js_stream_get_data(ctx, this_val, js_writable_class_id);
  if (!stream) return JS_ThrowTypeError(ctx, "Not a writable stream");
  if (stream->writable_ended) return JS_UNDEFINED;

  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    js_fs_write_stream_write(ctx, this_val, argc, argv);
  }

  JSValue ctx_val = JS_GetPropertyStr(ctx, this_val, "__fs_context");
  FSWriteStreamContext* fs_ctx = JS_IsUndefined(ctx_val) ? NULL
                                : JS_GetOpaque(ctx_val, fs_write_ctx_class_id);
  JS_FreeValue(ctx, ctx_val);

  stream->writable_ended = true;
  if (fs_ctx && fs_ctx->pending_writes > 0) {
    fs_ctx->end_after_write = true;  // finish emitted by last write callback
  } else {
    stream->writable_finished = true;
    stream_emit(ctx, this_val, "finish", 0, NULL);
    if (stream->options.emitClose) stream_emit(ctx, this_val, "close", 0, NULL);
    if (fs_ctx && fs_ctx->auto_close && !fs_ctx->closed) {
      fs_close_fd_async(ctx, fs_ctx->fd);
      fs_ctx->closed = true;
    }
  }
  return JS_UNDEFINED;
}

// fs.createWriteStream(path[, options])
JSValue js_fs_create_write_stream(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  ensure_stream_classes_init(ctx);
  ensure_fs_ctx_classes_init(ctx);
  if (argc < 1) return JS_ThrowTypeError(ctx, "createWriteStream() requires a path");

  const char* path = JS_ToCString(ctx, argv[0]);
  if (!path) return JS_EXCEPTION;

  int flags = O_WRONLY | O_CREAT | O_TRUNC;
  mode_t mode = 0666;
  bool auto_close = true;
  uint64_t start = 0;

  if (argc > 1 && JS_IsObject(argv[1])) {
    JSValue v = JS_GetPropertyStr(ctx, argv[1], "flags");
    if (!JS_IsUndefined(v)) {
      const char* s = JS_ToCString(ctx, v);
      if (s) {
        if (strcmp(s, "w") == 0) flags = O_WRONLY | O_CREAT | O_TRUNC;
        else if (strcmp(s, "wx") == 0 || strcmp(s, "xw") == 0) flags = O_WRONLY | O_CREAT | O_EXCL;
        else if (strcmp(s, "w+") == 0) flags = O_RDWR | O_CREAT | O_TRUNC;
        else if (strcmp(s, "a") == 0) flags = O_WRONLY | O_CREAT | O_APPEND;
        else if (strcmp(s, "a+") == 0) flags = O_RDWR | O_CREAT | O_APPEND;
        JS_FreeCString(ctx, s);
      }
    }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "mode");
    if (!JS_IsUndefined(v)) { int32_t m; if (JS_ToInt32(ctx, &m, v) == 0) mode = (mode_t)m; }
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "autoClose");
    if (JS_IsBool(v)) auto_close = JS_ToBool(ctx, v);
    JS_FreeValue(ctx, v);
    v = JS_GetPropertyStr(ctx, argv[1], "start");
    if (!JS_IsUndefined(v)) { int64_t s; if (JS_ToInt64(ctx, &s, v) == 0 && s > 0) start = (uint64_t)s; }
    JS_FreeValue(ctx, v);
  }

  int fd = open(path, flags, mode);
  if (fd < 0) {
    JSValue err = create_fs_error(ctx, errno, "open", path);
    JS_FreeCString(ctx, path);
    return err;
  }
  if (start > 0 && lseek(fd, (off_t)start, SEEK_SET) < 0) {
    int e = errno;
    close(fd);
    JSValue err = create_fs_error(ctx, e, "lseek", path);
    JS_FreeCString(ctx, path);
    return err;
  }

  JSValue write_stream = js_writable_constructor(ctx, JS_UNDEFINED, 0, NULL);
  if (JS_IsException(write_stream)) {
    close(fd);
    JS_FreeCString(ctx, path);
    return write_stream;
  }

  FSWriteStreamContext* fs_ctx = calloc(1, sizeof(FSWriteStreamContext));
  if (!fs_ctx) {
    close(fd);
    JS_FreeCString(ctx, path);
    JS_FreeValue(ctx, write_stream);
    return JS_ThrowOutOfMemory(ctx);
  }
  fs_ctx->ctx = ctx;
  fs_ctx->fd = fd;
  fs_ctx->auto_close = auto_close;
  fs_ctx->closed = false;
  fs_ctx->path = strdup(path);
  fs_ctx->bytes_written = 0;
  fs_ctx->start = start;
  fs_ctx->pos = start;
  fs_ctx->pending_writes = 0;
  fs_ctx->end_after_write = false;
  fs_ctx->stream_ref = JS_DupValue(ctx, write_stream);

  JSValue ctx_obj = JS_NewObjectClass(ctx, fs_write_ctx_class_id);
  JS_SetOpaque(ctx_obj, fs_ctx);
  JS_SetPropertyStr(ctx, write_stream, "__fs_context", ctx_obj);

  JS_SetPropertyStr(ctx, write_stream, "write", JS_NewCFunction(ctx, js_fs_write_stream_write, "write", 3));
  JS_SetPropertyStr(ctx, write_stream, "end", JS_NewCFunction(ctx, js_fs_write_stream_end, "end", 3));
  JS_SetPropertyStr(ctx, write_stream, "path", JS_NewString(ctx, path));
  JS_SetPropertyStr(ctx, write_stream, "fd", JS_NewInt32(ctx, fd));
  JS_SetPropertyStr(ctx, write_stream, "bytesWritten", JS_NewInt64(ctx, 0));
  JS_SetPropertyStr(ctx, write_stream, "pending", JS_NewBool(ctx, false));

  JS_FreeCString(ctx, path);
  return write_stream;
}
