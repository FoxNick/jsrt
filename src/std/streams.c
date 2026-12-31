#include "streams.h"

#include <math.h>
#include <quickjs.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <zlib.h>

#include "../util/debug.h"
#include "../util/jsutils.h"

// Forward declare class IDs
__thread JSClassID JSRT_ReadableStreamClassID;
__thread JSClassID JSRT_ReadableStreamDefaultReaderClassID;
__thread JSClassID JSRT_CompressionStreamClassID;
__thread JSClassID JSRT_DecompressionStreamClassID;
__thread JSClassID JSRT_ReadableStreamDefaultControllerClassID;
__thread JSClassID JSRT_WritableStreamClassID;
__thread JSClassID JSRT_TransformStreamClassID;
__thread JSClassID JSRT_WritableStreamDefaultControllerClassID;
__thread JSClassID JSRT_WritableStreamDefaultWriterClassID;

// Forward declare structures
typedef struct JSRT_ReadableStreamDefaultReader JSRT_ReadableStreamDefaultReader;

// ReadableStreamDefaultReader implementation
struct JSRT_ReadableStreamDefaultReader {
  JSValue stream;
  bool closed;
  JSValue closed_promise;          // Cached closed promise
  JSValue closed_promise_resolve;  // Resolve function for the closed promise
  JSValue closed_promise_reject;   // Reject function for the closed promise
  bool closed_promise_pending;     // Whether the closed promise is still pending
};

// Structure for pending read promise
typedef struct PendingRead {
  JSValue promise_resolve;
  JSValue promise_reject;
  struct PendingRead* next;
} PendingRead;

// ReadableStreamDefaultController implementation
typedef struct {
  JSValue stream;
  JSValue* queue;  // Queue of JSValue chunks (supports Uint8Array, string, etc.)
  size_t queue_size;
  size_t queue_capacity;
  bool closed;
  bool errored;                     // Whether the controller is in error state
  JSValue error_value;              // The error value (if errored)
  PendingRead* pending_reads_head;  // Linked list of pending read promises
  JSValue current_reader;           // Reference to the current reader (if any)
} JSRT_ReadableStreamDefaultController;

static void JSRT_ReadableStreamDefaultControllerFinalize(JSRuntime* rt, JSValue val) {
  JSRT_ReadableStreamDefaultController* controller = JS_GetOpaque(val, JSRT_ReadableStreamDefaultControllerClassID);
  if (controller) {
    if (!JS_IsUndefined(controller->stream)) {
      JS_FreeValueRT(rt, controller->stream);
    }
    if (!JS_IsUndefined(controller->error_value)) {
      JS_FreeValueRT(rt, controller->error_value);
    }
    if (!JS_IsUndefined(controller->current_reader)) {
      JS_FreeValueRT(rt, controller->current_reader);
    }
    // Free queue
    for (size_t i = 0; i < controller->queue_size; i++) {
      JS_FreeValueRT(rt, controller->queue[i]);
    }
    free(controller->queue);

    // Free pending reads
    PendingRead* current = controller->pending_reads_head;
    while (current) {
      PendingRead* next = current->next;
      if (!JS_IsUndefined(current->promise_resolve)) {
        JS_FreeValueRT(rt, current->promise_resolve);
      }
      if (!JS_IsUndefined(current->promise_reject)) {
        JS_FreeValueRT(rt, current->promise_reject);
      }
      free(current);
      current = next;
    }

    free(controller);
  }
}

static JSClassDef JSRT_ReadableStreamDefaultControllerClass = {
    .class_name = "ReadableStreamDefaultController",
    .finalizer = JSRT_ReadableStreamDefaultControllerFinalize,
};

static JSValue JSRT_ReadableStreamDefaultControllerEnqueue(JSContext* ctx, JSValueConst this_val, int argc,
                                                           JSValueConst* argv) {
  JSRT_ReadableStreamDefaultController* controller =
      JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  if (controller->closed) {
    return JS_ThrowTypeError(ctx, "Cannot enqueue a chunk into a readable stream that is closed or errored");
  }

  if (argc > 0) {
    // Store the chunk as a JSValue (supports Uint8Array, string, etc.)
    // Check if there are pending reads to resolve
    if (controller->pending_reads_head) {
      // Resolve the first pending read directly with the chunk
      PendingRead* pending = controller->pending_reads_head;
      controller->pending_reads_head = pending->next;

      // Create result object
      JSValue result = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, result, "value", JS_DupValue(ctx, argv[0]));
      JS_SetPropertyStr(ctx, result, "done", JS_NewBool(ctx, false));

      // Resolve the promise
      if (!JS_IsUndefined(pending->promise_resolve)) {
        JSValue resolve_args[] = {result};
        JS_Call(ctx, pending->promise_resolve, JS_UNDEFINED, 1, resolve_args);
        JS_FreeValue(ctx, pending->promise_resolve);
      }
      if (!JS_IsUndefined(pending->promise_reject)) {
        JS_FreeValue(ctx, pending->promise_reject);
      }

      JS_FreeValue(ctx, result);
      free(pending);
    } else {
      // No pending reads, add chunk to queue
      // Expand queue if needed
      if (controller->queue_size >= controller->queue_capacity) {
        size_t new_capacity = controller->queue_capacity * 2 + 1;
        JSValue* new_queue = realloc(controller->queue, new_capacity * sizeof(JSValue));
        if (new_queue) {
          controller->queue = new_queue;
          controller->queue_capacity = new_capacity;
        }
      }

      // Add chunk to queue (dup the value to keep a reference)
      if (controller->queue_size < controller->queue_capacity) {
        controller->queue[controller->queue_size] = JS_DupValue(ctx, argv[0]);
        controller->queue_size++;
      }
    }
  }

  return JS_UNDEFINED;
}

static JSValue JSRT_ReadableStreamDefaultControllerClose(JSContext* ctx, JSValueConst this_val, int argc,
                                                         JSValueConst* argv) {
  JSRT_ReadableStreamDefaultController* controller =
      JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  controller->closed = true;

  // Resolve any pending reads with {done: true}
  PendingRead* current = controller->pending_reads_head;
  while (current) {
    PendingRead* next = current->next;

    if (!JS_IsUndefined(current->promise_resolve)) {
      // Create result object for closed stream
      JSValue result = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, result, "value", JS_UNDEFINED);
      JS_SetPropertyStr(ctx, result, "done", JS_NewBool(ctx, true));

      // Resolve the promise
      JSValue resolve_args[] = {result};
      JS_Call(ctx, current->promise_resolve, JS_UNDEFINED, 1, resolve_args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, current->promise_resolve);
    }
    if (!JS_IsUndefined(current->promise_reject)) {
      JS_FreeValue(ctx, current->promise_reject);
    }

    free(current);
    current = next;
  }

  // Clear the pending reads list
  controller->pending_reads_head = NULL;

  // Resolve any pending closed promise from the current reader
  if (!JS_IsUndefined(controller->current_reader)) {
    JSRT_ReadableStreamDefaultReader* reader =
        JS_GetOpaque(controller->current_reader, JSRT_ReadableStreamDefaultReaderClassID);
    if (reader && reader->closed_promise_pending && !JS_IsUndefined(reader->closed_promise_resolve)) {
      // Resolve the closed promise
      JSValue undefined_val = JS_UNDEFINED;
      JSValue resolve_args[] = {undefined_val};
      JS_Call(ctx, reader->closed_promise_resolve, JS_UNDEFINED, 1, resolve_args);

      // Clean up the resolve/reject functions
      JS_FreeValue(ctx, reader->closed_promise_resolve);
      JS_FreeValue(ctx, reader->closed_promise_reject);
      reader->closed_promise_resolve = JS_UNDEFINED;
      reader->closed_promise_reject = JS_UNDEFINED;
      reader->closed_promise_pending = false;
    }
  }

  return JS_UNDEFINED;
}

static JSValue JSRT_ReadableStreamDefaultControllerError(JSContext* ctx, JSValueConst this_val, int argc,
                                                         JSValueConst* argv) {
  JSRT_ReadableStreamDefaultController* controller =
      JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  controller->closed = true;   // Error also closes the stream
  controller->errored = true;  // Mark as errored

  // Store the error value (undefined if no argument provided)
  JSValue error_value = (argc > 0) ? argv[0] : JS_UNDEFINED;
  controller->error_value = JS_DupValue(ctx, error_value);

  // Reject any pending reads with the error
  PendingRead* current = controller->pending_reads_head;
  while (current) {
    PendingRead* next = current->next;

    if (!JS_IsUndefined(current->promise_reject)) {
      // Reject the promise with the error
      JSValue reject_args[] = {error_value};
      JS_Call(ctx, current->promise_reject, JS_UNDEFINED, 1, reject_args);
      JS_FreeValue(ctx, current->promise_reject);
    }
    if (!JS_IsUndefined(current->promise_resolve)) {
      JS_FreeValue(ctx, current->promise_resolve);
    }

    free(current);
    current = next;
  }

  // Clear the pending reads list
  controller->pending_reads_head = NULL;

  // Reject any pending closed promise from the current reader
  if (!JS_IsUndefined(controller->current_reader)) {
    JSRT_ReadableStreamDefaultReader* reader =
        JS_GetOpaque(controller->current_reader, JSRT_ReadableStreamDefaultReaderClassID);
    if (reader && reader->closed_promise_pending && !JS_IsUndefined(reader->closed_promise_reject)) {
      // Reject the closed promise with the error
      JSValue reject_args[] = {error_value};
      JS_Call(ctx, reader->closed_promise_reject, JS_UNDEFINED, 1, reject_args);

      // Clean up the resolve/reject functions
      JS_FreeValue(ctx, reader->closed_promise_resolve);
      JS_FreeValue(ctx, reader->closed_promise_reject);
      reader->closed_promise_resolve = JS_UNDEFINED;
      reader->closed_promise_reject = JS_UNDEFINED;
      reader->closed_promise_pending = false;
    }
  }

  return JS_UNDEFINED;
}

// ReadableStream implementation
typedef struct {
  JSValue controller;
  JSValue underlying_source;  // Store the underlying source object
  bool locked;
} JSRT_ReadableStream;

static void JSRT_ReadableStreamFinalize(JSRuntime* rt, JSValue val) {
  JSRT_ReadableStream* stream = JS_GetOpaque(val, JSRT_ReadableStreamClassID);
  if (stream) {
    if (!JS_IsUndefined(stream->controller)) {
      JS_FreeValueRT(rt, stream->controller);
    }
    if (!JS_IsUndefined(stream->underlying_source)) {
      JS_FreeValueRT(rt, stream->underlying_source);
    }
    free(stream);
  }
}

static JSClassDef JSRT_ReadableStreamClass = {
    .class_name = "ReadableStream",
    .finalizer = JSRT_ReadableStreamFinalize,
};

static JSValue JSRT_ReadableStreamConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_ReadableStream* stream = malloc(sizeof(JSRT_ReadableStream));
  stream->locked = false;

  // Store the underlying source if provided (first argument)
  if (argc > 0) {
    stream->underlying_source = JS_DupValue(ctx, argv[0]);
  } else {
    stream->underlying_source = JS_UNDEFINED;
  }

  JSValue obj = JS_NewObjectClass(ctx, JSRT_ReadableStreamClassID);
  JS_SetOpaque(obj, stream);

  // Create the controller
  JSRT_ReadableStreamDefaultController* controller_data = malloc(sizeof(JSRT_ReadableStreamDefaultController));
  controller_data->stream = JS_DupValue(ctx, obj);
  controller_data->queue = NULL;
  controller_data->queue_size = 0;
  controller_data->queue_capacity = 0;
  controller_data->closed = false;
  controller_data->errored = false;
  controller_data->error_value = JS_UNDEFINED;
  controller_data->pending_reads_head = NULL;
  controller_data->current_reader = JS_UNDEFINED;

  JSValue controller = JS_NewObjectClass(ctx, JSRT_ReadableStreamDefaultControllerClassID);
  JS_SetOpaque(controller, controller_data);

  // Add methods to controller
  JS_SetPropertyStr(ctx, controller, "enqueue",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultControllerEnqueue, "enqueue", 1));
  JS_SetPropertyStr(ctx, controller, "close",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultControllerClose, "close", 0));
  JS_SetPropertyStr(ctx, controller, "error",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultControllerError, "error", 1));

  stream->controller = controller;

  // If underlyingSource is provided, call its start method
  if (argc > 0 && !JS_IsUndefined(argv[0]) && JS_IsObject(argv[0])) {
    JSValue underlyingSource = argv[0];
    JSValue start = JS_GetPropertyStr(ctx, underlyingSource, "start");

    if (!JS_IsUndefined(start) && JS_IsFunction(ctx, start)) {
      JSValue start_args[] = {controller};
      JSValue result = JS_Call(ctx, start, underlyingSource, 1, start_args);
      if (JS_IsException(result)) {
        JS_FreeValue(ctx, start);
        JS_FreeValue(ctx, controller);
        free(controller_data);
        free(stream);
        return JS_EXCEPTION;
      }
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, start);
  }

  return obj;
}

static JSValue JSRT_ReadableStreamAsyncIteratorSelf(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv);

// ============================================================================
// ReadableStream async iteration (`for await (const chunk of stream)`)
//
// The WHATWG stream spec defines this on the prototype as
//   [Symbol.asyncIterator]() { return new ReadableStreamAsyncIterator(this) }
// and the iterator's next() delegates to a default reader. Node's `fetch`
// responses are commonly consumed this way (e.g. `for await (const c of
// res.body)`), so a stream without it makes such code throw
// "is not async iterable".
// ============================================================================
static JSValue jsrt_stream_get_async_iterator_symbol(JSContext* ctx) {
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue symbol = JS_GetPropertyStr(ctx, global, "Symbol");
  JSValue async_iter = JS_IsObject(symbol) ? JS_GetPropertyStr(ctx, symbol, "asyncIterator") : JS_UNDEFINED;
  JS_FreeValue(ctx, symbol);
  JS_FreeValue(ctx, global);
  return async_iter;
}

static JSValue JSRT_ReadableStreamAsyncIteratorNext(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  JSValue reader = JS_GetPropertyStr(ctx, this_val, "_reader");
  if (JS_IsUndefined(reader) || JS_IsNull(reader)) {
    JS_FreeValue(ctx, reader);
    return JS_NewSettledPromise(ctx, true, JS_UNDEFINED);
  }
  JSValue read = JS_GetPropertyStr(ctx, reader, "read");
  JSValue result = JS_IsFunction(ctx, read) ? JS_Call(ctx, read, reader, 0, NULL)
                                            : JS_NewSettledPromise(ctx, true, JS_UNDEFINED);
  JS_FreeValue(ctx, read);
  JS_FreeValue(ctx, reader);
  return result;
}

static JSValue JSRT_ReadableStreamAsyncIteratorReturn(JSContext* ctx, JSValueConst this_val, int argc,
                                                       JSValueConst* argv) {
  JSValue reader = JS_GetPropertyStr(ctx, this_val, "_reader");
  if (JS_IsUndefined(reader) || JS_IsNull(reader)) {
    JS_FreeValue(ctx, reader);
    return JS_NewSettledPromise(ctx, true, JS_UNDEFINED);
  }
  JSValue cancel = JS_GetPropertyStr(ctx, reader, "cancel");
  JSValue args[1] = {argc > 0 ? argv[0] : JS_UNDEFINED};
  JSValue result = JS_IsFunction(ctx, cancel) ? JS_Call(ctx, cancel, reader, 1, args)
                                              : JS_NewSettledPromise(ctx, true, JS_UNDEFINED);
  JS_FreeValue(ctx, cancel);
  JS_FreeValue(ctx, reader);
  return result;
}

static JSValue JSRT_ReadableStreamAsyncIterator(JSContext* ctx, JSValueConst this_val, int argc,
                                                 JSValueConst* argv) {
  JSValue get_reader = JS_GetPropertyStr(ctx, this_val, "getReader");
  if (!JS_IsFunction(ctx, get_reader)) {
    JS_FreeValue(ctx, get_reader);
    return JS_ThrowTypeError(ctx, "stream is not readable");
  }
  JSValue reader = JS_Call(ctx, get_reader, this_val, 0, NULL);
  JS_FreeValue(ctx, get_reader);
  if (JS_IsException(reader)) {
    return reader;
  }

  JSValue iter = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, iter, "_reader", JS_DupValue(ctx, reader));
  JS_SetPropertyStr(ctx, iter, "next",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamAsyncIteratorNext, "next", 0));
  JS_SetPropertyStr(ctx, iter, "return",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamAsyncIteratorReturn, "return", 1));

  // The iterator is its own async iterator (per spec).
  JSValue async_iter_sym = jsrt_stream_get_async_iterator_symbol(ctx);
  if (!JS_IsUndefined(async_iter_sym) && !JS_IsException(async_iter_sym)) {
    JSAtom atom = JS_ValueToAtom(ctx, async_iter_sym);
    if (atom != JS_ATOM_NULL) {
      JSValue self_fn = JS_NewCFunction(ctx, JSRT_ReadableStreamAsyncIteratorSelf, "[Symbol.asyncIterator]", 0);
      JS_DefinePropertyValue(ctx, iter, atom, self_fn, JS_PROP_C_W_E);
      JS_FreeAtom(ctx, atom);
    }
  }
  JS_FreeValue(ctx, async_iter_sym);
  JS_FreeValue(ctx, reader);
  return iter;
}

static JSValue JSRT_ReadableStreamAsyncIteratorSelf(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  return JS_DupValue(ctx, this_val);
}

static JSValue JSRT_ReadableStreamGetLocked(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_ReadableStream* stream = JS_GetOpaque(this_val, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, stream->locked);
}

static JSValue JSRT_ReadableStreamGetReader(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Validate the optional options parameter
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    // Check if it's an object
    if (!JS_IsObject(argv[0])) {
      return JS_ThrowTypeError(ctx, "getReader() options must be an object");
    }

    // Check for mode property
    JSValue mode = JS_GetPropertyStr(ctx, argv[0], "mode");
    if (!JS_IsException(mode) && !JS_IsUndefined(mode)) {
      const char* mode_str = JS_ToCString(ctx, mode);
      if (mode_str) {
        // Only allow "byob" as a valid mode (besides undefined)
        if (strcmp(mode_str, "byob") != 0) {
          JS_FreeCString(ctx, mode_str);
          JS_FreeValue(ctx, mode);
          return JS_ThrowTypeError(ctx, "getReader() mode must be \"byob\" or undefined");
        }
        JS_FreeCString(ctx, mode_str);
      }
    }
    JS_FreeValue(ctx, mode);
  }

  // Call the ReadableStreamDefaultReader constructor with this stream
  JSValue reader_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "ReadableStreamDefaultReader");
  JSValue reader = JS_CallConstructor(ctx, reader_ctor, 1, &this_val);
  JS_FreeValue(ctx, reader_ctor);
  return reader;
}

static JSValue JSRT_ReadableStreamCancel(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_ReadableStream* stream = JS_GetOpaque(this_val, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  JSValue reason = argc > 0 ? argv[0] : JS_UNDEFINED;

  // Get the controller and close it
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_ReadableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
    if (controller) {
      controller->closed = true;
    }
  }

  // Return a resolved promise with the reason
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, &reason);
  JS_FreeValue(ctx, resolve_method);
  JS_FreeValue(ctx, promise_ctor);
  return promise;
}

// ReadableStreamDefaultReader implementation (definition moved to top of file)

static void JSRT_ReadableStreamDefaultReaderFinalize(JSRuntime* rt, JSValue val) {
  JSRT_ReadableStreamDefaultReader* reader = JS_GetOpaque(val, JSRT_ReadableStreamDefaultReaderClassID);
  if (reader) {
    if (!JS_IsUndefined(reader->stream)) {
      JS_FreeValueRT(rt, reader->stream);
    }
    if (!JS_IsUndefined(reader->closed_promise)) {
      JS_FreeValueRT(rt, reader->closed_promise);
    }
    if (!JS_IsUndefined(reader->closed_promise_resolve)) {
      JS_FreeValueRT(rt, reader->closed_promise_resolve);
    }
    if (!JS_IsUndefined(reader->closed_promise_reject)) {
      JS_FreeValueRT(rt, reader->closed_promise_reject);
    }
    free(reader);
  }
}

static JSClassDef JSRT_ReadableStreamDefaultReaderClass = {
    .class_name = "ReadableStreamDefaultReader",
    .finalizer = JSRT_ReadableStreamDefaultReaderFinalize,
};

static JSValue JSRT_ReadableStreamDefaultReaderConstructor(JSContext* ctx, JSValueConst new_target, int argc,
                                                           JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "ReadableStreamDefaultReader constructor requires a ReadableStream argument");
  }

  JSValue stream_val = argv[0];
  JSRT_ReadableStream* stream = JS_GetOpaque(stream_val, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_ThrowTypeError(ctx,
                             "ReadableStreamDefaultReader constructor should get a ReadableStream object as argument");
  }

  if (stream->locked) {
    return JS_ThrowTypeError(ctx, "ReadableStream is already locked to a reader");
  }

  stream->locked = true;

  JSRT_ReadableStreamDefaultReader* reader = malloc(sizeof(JSRT_ReadableStreamDefaultReader));
  reader->stream = JS_DupValue(ctx, stream_val);
  reader->closed = false;
  reader->closed_promise = JS_UNINITIALIZED;  // Initialize as uninitialized
  reader->closed_promise_resolve = JS_UNDEFINED;
  reader->closed_promise_reject = JS_UNDEFINED;
  reader->closed_promise_pending = false;

  JSValue obj = JS_NewObjectClass(ctx, JSRT_ReadableStreamDefaultReaderClassID);
  JS_SetOpaque(obj, reader);

  // Set the reader reference in the controller
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_ReadableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
    if (controller) {
      if (!JS_IsUndefined(controller->current_reader)) {
        JS_FreeValue(ctx, controller->current_reader);
      }
      controller->current_reader = JS_DupValue(ctx, obj);
    }
  }

  return obj;
}

static JSValue JSRT_ReadableStreamDefaultReaderGetClosed(JSContext* ctx, JSValueConst this_val, int argc,
                                                         JSValueConst* argv) {
  JSRT_ReadableStreamDefaultReader* reader = JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultReaderClassID);
  if (!reader) {
    return JS_EXCEPTION;
  }

  // Get the stream and its controller to check current error state
  JSRT_ReadableStream* stream = JS_GetOpaque(reader->stream, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  JSRT_ReadableStreamDefaultController* controller =
      JS_GetOpaque(stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  // If no promise has been created yet, create it based on current state
  if (JS_IsUninitialized(reader->closed_promise)) {
    if (reader->closed) {
      // Reader has been released, create a rejected promise with TypeError
      JSValue global_obj = JS_GetGlobalObject(ctx);
      JSValue promise_ctor = JS_GetPropertyStr(ctx, global_obj, "Promise");
      JSValue reject_method = JS_GetPropertyStr(ctx, promise_ctor, "reject");
      JSValue type_error_ctor = JS_GetPropertyStr(ctx, global_obj, "TypeError");
      JSValue message = JS_NewString(ctx, "Reader was released");
      JSValue error = JS_CallConstructor(ctx, type_error_ctor, 1, &message);
      JSValue promise = JS_Call(ctx, reject_method, promise_ctor, 1, &error);

      JS_FreeValue(ctx, reject_method);
      JS_FreeValue(ctx, promise_ctor);
      JS_FreeValue(ctx, type_error_ctor);
      JS_FreeValue(ctx, message);
      JS_FreeValue(ctx, error);
      JS_FreeValue(ctx, global_obj);

      reader->closed_promise = JS_DupValue(ctx, promise);
      reader->closed_promise_pending = false;
      return promise;
    } else if (controller->errored) {
      // Stream is already errored, create a rejected promise
      JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
      JSValue reject_method = JS_GetPropertyStr(ctx, promise_ctor, "reject");
      JSValue promise = JS_Call(ctx, reject_method, promise_ctor, 1, &controller->error_value);
      JS_FreeValue(ctx, reject_method);
      JS_FreeValue(ctx, promise_ctor);
      reader->closed_promise = JS_DupValue(ctx, promise);
      reader->closed_promise_pending = false;
      return promise;
    } else if (controller->closed) {
      // Stream is already closed, create a resolved promise
      JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
      JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
      JSValue undefined_val = JS_UNDEFINED;
      JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, &undefined_val);
      JS_FreeValue(ctx, resolve_method);
      JS_FreeValue(ctx, promise_ctor);
      reader->closed_promise = JS_DupValue(ctx, promise);
      reader->closed_promise_pending = false;
      return promise;
    } else {
      // Stream is open, create a pending promise
      JSValue resolving_funcs[2];
      JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
      if (JS_IsException(promise)) {
        return promise;
      }

      reader->closed_promise = JS_DupValue(ctx, promise);
      reader->closed_promise_resolve = resolving_funcs[0];  // Store resolve function
      reader->closed_promise_reject = resolving_funcs[1];   // Store reject function
      reader->closed_promise_pending = true;
      return promise;
    }
  }

  // Promise already exists, but check if we need to resolve/reject it
  if (reader->closed_promise_pending) {
    if (controller->errored) {
      // Stream became errored, reject the pending promise
      JSValue reject_args[] = {controller->error_value};
      JS_Call(ctx, reader->closed_promise_reject, JS_UNDEFINED, 1, reject_args);

      // Clean up the resolve/reject functions
      JS_FreeValue(ctx, reader->closed_promise_resolve);
      JS_FreeValue(ctx, reader->closed_promise_reject);
      reader->closed_promise_resolve = JS_UNDEFINED;
      reader->closed_promise_reject = JS_UNDEFINED;
      reader->closed_promise_pending = false;
    } else if (controller->closed) {
      // Stream became closed, resolve the pending promise
      JSValue undefined_val = JS_UNDEFINED;
      JSValue resolve_args[] = {undefined_val};
      JS_Call(ctx, reader->closed_promise_resolve, JS_UNDEFINED, 1, resolve_args);

      // Clean up the resolve/reject functions
      JS_FreeValue(ctx, reader->closed_promise_resolve);
      JS_FreeValue(ctx, reader->closed_promise_reject);
      reader->closed_promise_resolve = JS_UNDEFINED;
      reader->closed_promise_reject = JS_UNDEFINED;
      reader->closed_promise_pending = false;
    }
  }

  // Return the existing promise
  return JS_DupValue(ctx, reader->closed_promise);
}

static JSValue JSRT_ReadableStreamDefaultReaderRead(JSContext* ctx, JSValueConst this_val, int argc,
                                                    JSValueConst* argv) {
  JSRT_ReadableStreamDefaultReader* reader = JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultReaderClassID);
  if (!reader) {
    return JS_EXCEPTION;
  }

  // Get the stream and its controller
  JSRT_ReadableStream* stream = JS_GetOpaque(reader->stream, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  JSRT_ReadableStreamDefaultController* controller =
      JS_GetOpaque(stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  // Check if the stream is errored first
  if (controller->errored) {
    // Return a rejected promise with the error
    JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
    JSValue reject_method = JS_GetPropertyStr(ctx, promise_ctor, "reject");
    JSValue reject_args[] = {controller->error_value};
    JSValue promise = JS_Call(ctx, reject_method, promise_ctor, 1, reject_args);
    JS_FreeValue(ctx, promise_ctor);
    JS_FreeValue(ctx, reject_method);
    return promise;
  }

  // Check if there are chunks in the queue
  if (controller->queue_size > 0) {
    // Return the first chunk from the queue
    JSValue chunk = controller->queue[0];
    JSValue result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "value", chunk);  // transfer ownership
    JS_SetPropertyStr(ctx, result, "done", JS_NewBool(ctx, false));

    // Remove the chunk from queue (shift)
    for (size_t i = 1; i < controller->queue_size; i++) {
      controller->queue[i - 1] = controller->queue[i];
    }
    controller->queue_size--;

    // Return a resolved promise with the result
    JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
    JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    JSValue resolve_args[] = {result};
    JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, resolve_args);

    JS_FreeValue(ctx, promise_ctor);
    JS_FreeValue(ctx, resolve_method);
    JS_FreeValue(ctx, result);

    return promise;
  } else if (controller->closed) {
    // Stream is closed and no more chunks
    JSValue result = JS_NewObject(ctx);
    JS_SetPropertyStr(ctx, result, "value", JS_UNDEFINED);
    JS_SetPropertyStr(ctx, result, "done", JS_NewBool(ctx, true));

    // Return a resolved promise with the result
    JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
    JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
    JSValue resolve_args[] = {result};
    JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, resolve_args);

    JS_FreeValue(ctx, promise_ctor);
    JS_FreeValue(ctx, resolve_method);
    JS_FreeValue(ctx, result);

    return promise;
  } else {
    // Stream is still open but no chunks yet - create a pending promise
    // Create a new pending read entry
    PendingRead* pending = malloc(sizeof(PendingRead));
    pending->next = NULL;

    // Create the promise with resolve/reject callbacks
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);

    if (JS_IsException(promise)) {
      free(pending);
      return promise;
    }

    pending->promise_resolve = resolving_funcs[0];
    pending->promise_reject = resolving_funcs[1];

    // Add to the linked list of pending reads
    pending->next = controller->pending_reads_head;
    controller->pending_reads_head = pending;

    return promise;
  }
}

static JSValue JSRT_ReadableStreamDefaultReaderCancel(JSContext* ctx, JSValueConst this_val, int argc,
                                                      JSValueConst* argv) {
  JSRT_ReadableStreamDefaultReader* reader = JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultReaderClassID);
  if (!reader) {
    return JS_EXCEPTION;
  }

  // If the reader has been released (is closed), return a rejected promise
  if (reader->closed) {
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue promise_ctor = JS_GetPropertyStr(ctx, global_obj, "Promise");
    JSValue reject_method = JS_GetPropertyStr(ctx, promise_ctor, "reject");
    JSValue type_error_ctor = JS_GetPropertyStr(ctx, global_obj, "TypeError");
    JSValue message = JS_NewString(ctx, "This readable stream reader has been released");
    JSValue error = JS_CallConstructor(ctx, type_error_ctor, 1, &message);
    JSValue reject_args[] = {error};
    JSValue rejected_promise = JS_Call(ctx, reject_method, promise_ctor, 1, reject_args);

    JS_FreeValue(ctx, promise_ctor);
    JS_FreeValue(ctx, reject_method);
    JS_FreeValue(ctx, type_error_ctor);
    JS_FreeValue(ctx, message);
    JS_FreeValue(ctx, error);
    JS_FreeValue(ctx, global_obj);
    return rejected_promise;
  }

  // Get the stream
  JSRT_ReadableStream* stream = JS_GetOpaque(reader->stream, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Get the cancellation reason (first argument, default to undefined)
  JSValue reason = (argc > 0) ? argv[0] : JS_UNDEFINED;

  // The stream should REMAIN LOCKED during cancel operation (per WPT test expectation)
  // Do NOT unlock it here: stream->locked should stay true

  // Get the underlying source and call its cancel method if it exists
  if (!JS_IsUndefined(stream->underlying_source)) {
    JSValue cancel_method = JS_GetPropertyStr(ctx, stream->underlying_source, "cancel");
    if (!JS_IsUndefined(cancel_method) && JS_IsFunction(ctx, cancel_method)) {
      // Call the underlying source's cancel method with the reason
      JSValue cancel_args[] = {reason};
      JSValue cancel_result = JS_Call(ctx, cancel_method, stream->underlying_source, 1, cancel_args);
      JS_FreeValue(ctx, cancel_method);

      // Check if cancel returned a promise or threw an exception
      if (JS_IsException(cancel_result)) {
        return cancel_result;
      }

      // If cancel method returns a promise, return it; otherwise wrap result in resolved promise
      JSValue then_method = JS_GetPropertyStr(ctx, cancel_result, "then");
      if (!JS_IsUndefined(then_method) && JS_IsFunction(ctx, then_method)) {
        // It's a promise, return it directly
        JS_FreeValue(ctx, then_method);
        return cancel_result;
      } else {
        // Not a promise, wrap in resolved promise
        JS_FreeValue(ctx, then_method);
        JS_FreeValue(ctx, cancel_result);
      }
    } else {
      JS_FreeValue(ctx, cancel_method);
    }
  }

  // Close the reader and controller after calling cancel
  reader->closed = true;
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_ReadableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
    if (controller) {
      controller->closed = true;
    }
  }

  // Update the reader's closed promise to reflect the cancel operation
  // If cancel reason is undefined, the closed promise should be rejected
  if (!JS_IsUninitialized(reader->closed_promise)) {
    JS_FreeValue(ctx, reader->closed_promise);
    reader->closed_promise = JS_UNINITIALIZED;
  }

  // Return a resolved promise
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue resolve_args[] = {undefined_val};
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, resolve_args);

  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, resolve_method);
  return promise;
}

static JSValue JSRT_ReadableStreamDefaultReaderReleaseLock(JSContext* ctx, JSValueConst this_val, int argc,
                                                           JSValueConst* argv) {
  JSRT_ReadableStreamDefaultReader* reader = JS_GetOpaque(this_val, JSRT_ReadableStreamDefaultReaderClassID);
  if (!reader) {
    return JS_EXCEPTION;
  }

  // Get the associated stream
  JSRT_ReadableStream* stream = JS_GetOpaque(reader->stream, JSRT_ReadableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Release the lock on the stream
  stream->locked = false;

  // Mark the reader as closed
  reader->closed = true;

  // Check if we should reject the existing closed promise
  // Only reject if the stream is not closed/errored (i.e., if the promise would never resolve naturally)
  JSRT_ReadableStream* release_stream = JS_GetOpaque(reader->stream, JSRT_ReadableStreamClassID);
  JSRT_ReadableStreamDefaultController* release_controller = NULL;
  bool stream_will_resolve = false;

  if (release_stream && !JS_IsUndefined(release_stream->controller)) {
    release_controller = JS_GetOpaque(release_stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
    if (release_controller && (release_controller->closed || release_controller->errored)) {
      stream_will_resolve = true;
    }
  }

  if (reader->closed_promise_pending && !JS_IsUndefined(reader->closed_promise_reject) && !stream_will_resolve) {
    // Only reject if the stream won't resolve the promise naturally
    // Create a proper TypeError for the rejection
    JSValue global_obj = JS_GetGlobalObject(ctx);
    JSValue type_error_ctor = JS_GetPropertyStr(ctx, global_obj, "TypeError");
    JSValue message = JS_NewString(ctx, "Reader was released");
    JSValue error = JS_CallConstructor(ctx, type_error_ctor, 1, &message);

    // Call the reject function
    JSValue result = JS_Call(ctx, reader->closed_promise_reject, JS_UNDEFINED, 1, &error);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, error);
    JS_FreeValue(ctx, message);
    JS_FreeValue(ctx, type_error_ctor);
    JS_FreeValue(ctx, global_obj);

    reader->closed_promise_pending = false;
  }

  // Clear the cached closed promise so a new one will be created
  // This is required by WPT test: "closed is replaced when stream closes and reader releases its lock"
  if (!JS_IsUninitialized(reader->closed_promise)) {
    JS_FreeValue(ctx, reader->closed_promise);
    reader->closed_promise = JS_UNINITIALIZED;
  }

  // Clean up pending promise resolve/reject functions if any
  if (!JS_IsUndefined(reader->closed_promise_resolve)) {
    JS_FreeValue(ctx, reader->closed_promise_resolve);
    reader->closed_promise_resolve = JS_UNDEFINED;
  }
  if (!JS_IsUndefined(reader->closed_promise_reject)) {
    JS_FreeValue(ctx, reader->closed_promise_reject);
    reader->closed_promise_reject = JS_UNDEFINED;
  }

  // Reject any pending read requests for this reader
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_ReadableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_ReadableStreamDefaultControllerClassID);
    if (controller) {
      // Reject all pending reads since the reader is being released
      PendingRead* current = controller->pending_reads_head;
      while (current) {
        PendingRead* next = current->next;

        if (!JS_IsUndefined(current->promise_reject)) {
          // Create a proper TypeError for the rejection
          JSValue global_obj = JS_GetGlobalObject(ctx);
          JSValue type_error_ctor = JS_GetPropertyStr(ctx, global_obj, "TypeError");
          JSValue message = JS_NewString(ctx, "Reader was released");
          JSValue error = JS_CallConstructor(ctx, type_error_ctor, 1, &message);

          // Call the reject function
          JSValue reject_args[] = {error};
          JS_Call(ctx, current->promise_reject, JS_UNDEFINED, 1, reject_args);

          JS_FreeValue(ctx, error);
          JS_FreeValue(ctx, message);
          JS_FreeValue(ctx, type_error_ctor);
          JS_FreeValue(ctx, global_obj);
          JS_FreeValue(ctx, current->promise_reject);
        }
        if (!JS_IsUndefined(current->promise_resolve)) {
          JS_FreeValue(ctx, current->promise_resolve);
        }

        free(current);
        current = next;
      }

      // Clear the pending reads list
      controller->pending_reads_head = NULL;

      // Clear the reader reference from the controller
      if (!JS_IsUndefined(controller->current_reader)) {
        JS_FreeValue(ctx, controller->current_reader);
        controller->current_reader = JS_UNDEFINED;
      }
    }
  }

  return JS_UNDEFINED;
}

// WritableStreamDefaultController implementation
typedef struct {
  JSValue stream;
  bool closed;
  bool errored;
  JSValue error_value;  // Store the error value passed to controller.error()
} JSRT_WritableStreamDefaultController;

static void JSRT_WritableStreamDefaultControllerFinalize(JSRuntime* rt, JSValue val) {
  JSRT_WritableStreamDefaultController* controller = JS_GetOpaque(val, JSRT_WritableStreamDefaultControllerClassID);
  if (controller) {
    if (!JS_IsUndefined(controller->stream)) {
      JS_FreeValueRT(rt, controller->stream);
    }
    if (!JS_IsUndefined(controller->error_value)) {
      JS_FreeValueRT(rt, controller->error_value);
    }
    free(controller);
  }
}

static JSClassDef JSRT_WritableStreamDefaultControllerClass = {
    .class_name = "WritableStreamDefaultController",
    .finalizer = JSRT_WritableStreamDefaultControllerFinalize,
};

static JSValue JSRT_WritableStreamDefaultControllerError(JSContext* ctx, JSValueConst this_val, int argc,
                                                         JSValueConst* argv) {
  JSRT_WritableStreamDefaultController* controller =
      JS_GetOpaque(this_val, JSRT_WritableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  // Store the error value if provided
  if (argc > 0) {
    if (!JS_IsUndefined(controller->error_value)) {
      JS_FreeValue(ctx, controller->error_value);
    }
    controller->error_value = JS_DupValue(ctx, argv[0]);
  }

  controller->errored = true;
  controller->closed = true;  // Error also closes the stream
  return JS_UNDEFINED;
}

static JSValue JSRT_WritableStreamDefaultControllerClose(JSContext* ctx, JSValueConst this_val, int argc,
                                                         JSValueConst* argv) {
  JSRT_WritableStreamDefaultController* controller =
      JS_GetOpaque(this_val, JSRT_WritableStreamDefaultControllerClassID);
  if (!controller) {
    return JS_EXCEPTION;
  }

  // Close the controller
  controller->closed = true;
  return JS_UNDEFINED;
}

// WritableStream implementation
typedef struct {
  JSValue controller;
  bool locked;
  JSValue underlying_sink;           // Store the underlyingSink for write method calls
  int high_water_mark;               // Store the highWaterMark from queuingStrategy
  bool high_water_mark_is_infinity;  // True if highWaterMark is Infinity
} JSRT_WritableStream;

static void JSRT_WritableStreamFinalize(JSRuntime* rt, JSValue val) {
  JSRT_WritableStream* stream = JS_GetOpaque(val, JSRT_WritableStreamClassID);
  if (stream) {
    if (!JS_IsUndefined(stream->controller)) {
      JS_FreeValueRT(rt, stream->controller);
    }
    if (!JS_IsUndefined(stream->underlying_sink)) {
      JS_FreeValueRT(rt, stream->underlying_sink);
    }
    free(stream);
  }
}

static JSClassDef JSRT_WritableStreamClass = {
    .class_name = "WritableStream",
    .finalizer = JSRT_WritableStreamFinalize,
};

static JSValue JSRT_WritableStreamConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_WritableStream* stream = malloc(sizeof(JSRT_WritableStream));
  stream->locked = false;
  stream->underlying_sink = JS_UNDEFINED;
  stream->high_water_mark = 1;  // Default highWaterMark
  stream->high_water_mark_is_infinity = false;

  JSValue obj = JS_NewObjectClass(ctx, JSRT_WritableStreamClassID);
  JS_SetOpaque(obj, stream);

  // Create the controller
  JSRT_WritableStreamDefaultController* controller_data = malloc(sizeof(JSRT_WritableStreamDefaultController));
  controller_data->stream = JS_DupValue(ctx, obj);
  controller_data->closed = false;
  controller_data->errored = false;
  controller_data->error_value = JS_UNDEFINED;

  JSValue controller = JS_NewObjectClass(ctx, JSRT_WritableStreamDefaultControllerClassID);
  JS_SetOpaque(controller, controller_data);

  // Add methods to controller
  JS_SetPropertyStr(ctx, controller, "error",
                    JS_NewCFunction(ctx, JSRT_WritableStreamDefaultControllerError, "error", 1));
  JS_SetPropertyStr(ctx, controller, "close",
                    JS_NewCFunction(ctx, JSRT_WritableStreamDefaultControllerClose, "close", 0));

  stream->controller = controller;

  // Handle queuingStrategy parameter (second argument)
  // Per spec, queuingStrategy is processed at IDL layer (before underlyingSink)
  if (argc > 1 && !JS_IsUndefined(argv[1]) && JS_IsObject(argv[1])) {
    JSValue queuingStrategy = argv[1];

    // Access size property first - this may throw (as expected by WPT tests)
    JSValue size_prop = JS_GetPropertyStr(ctx, queuingStrategy, "size");
    if (JS_IsException(size_prop)) {
      // Clean up and propagate the exception
      JS_FreeValue(ctx, controller);  // This will free controller_data via finalizer
      free(stream);
      return size_prop;
    }
    JS_FreeValue(ctx, size_prop);

    // Then access highWaterMark property
    JSValue highWaterMark = JS_GetPropertyStr(ctx, queuingStrategy, "highWaterMark");
    if (JS_IsException(highWaterMark)) {
      // Clean up and propagate the exception
      JS_FreeValue(ctx, controller);  // This will free controller_data via finalizer
      free(stream);
      return highWaterMark;
    }

    if (!JS_IsUndefined(highWaterMark) && JS_IsNumber(highWaterMark)) {
      double hwm_double;
      JS_ToFloat64(ctx, &hwm_double, highWaterMark);
      if (isinf(hwm_double)) {
        stream->high_water_mark_is_infinity = true;
        stream->high_water_mark = 0;  // Not used when infinity
      } else {
        int32_t hwm;
        JS_ToInt32(ctx, &hwm, highWaterMark);
        stream->high_water_mark = hwm;
        stream->high_water_mark_is_infinity = false;
      }
    }
    JS_FreeValue(ctx, highWaterMark);
  }

  // If underlyingSink is provided, store it and call its start method
  if (argc > 0 && !JS_IsUndefined(argv[0]) && JS_IsObject(argv[0])) {
    JSValue underlyingSink = argv[0];

    // Check for invalid type property - per spec, WritableStream cannot have 'bytes' type
    JSValue type_prop = JS_GetPropertyStr(ctx, underlyingSink, "type");
    if (!JS_IsUndefined(type_prop)) {
      const char* type_str = JS_ToCString(ctx, type_prop);
      if (type_str && strcmp(type_str, "bytes") == 0) {
        JS_FreeCString(ctx, type_str);
        JS_FreeValue(ctx, type_prop);
        // Don't free controller_data - JS_FreeValue(ctx, controller) handles it
        JS_FreeValue(ctx, controller);
        free(stream);
        return JS_ThrowRangeError(ctx, "WritableStream does not support 'bytes' type");
      }
      if (type_str) {
        JS_FreeCString(ctx, type_str);
      }
    }
    JS_FreeValue(ctx, type_prop);

    stream->underlying_sink = JS_DupValue(ctx, underlyingSink);  // Store the underlyingSink
    JSValue start = JS_GetPropertyStr(ctx, underlyingSink, "start");

    if (!JS_IsUndefined(start) && JS_IsFunction(ctx, start)) {
      JSValue start_args[] = {controller};
      JSValue result = JS_Call(ctx, start, underlyingSink, 1, start_args);
      if (JS_IsException(result)) {
        JS_FreeValue(ctx, start);
        JS_FreeValue(ctx, controller);
        free(controller_data);
        free(stream);
        return JS_EXCEPTION;
      }
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, start);
  }

  return obj;
}

static JSValue JSRT_WritableStreamGetLocked(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_WritableStream* stream = JS_GetOpaque(this_val, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }
  return JS_NewBool(ctx, stream->locked);
}

static JSValue JSRT_WritableStreamGetWriter(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Call the WritableStreamDefaultWriter constructor with this stream
  JSValue writer_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "WritableStreamDefaultWriter");
  JSValue writer = JS_CallConstructor(ctx, writer_ctor, 1, &this_val);
  JS_FreeValue(ctx, writer_ctor);
  return writer;
}

static JSValue JSRT_WritableStreamAbort(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_WritableStream* stream = JS_GetOpaque(this_val, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Get the controller and error it
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_WritableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_WritableStreamDefaultControllerClassID);
    if (controller) {
      controller->errored = true;
      controller->closed = true;
    }
  }

  // Return a resolved promise
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, &undefined_val);
  JS_FreeValue(ctx, resolve_method);
  JS_FreeValue(ctx, promise_ctor);
  return promise;
}

static JSValue JSRT_WritableStreamClose(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_WritableStream* stream = JS_GetOpaque(this_val, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Get the controller and close it
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_WritableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_WritableStreamDefaultControllerClassID);
    if (controller) {
      controller->closed = true;
    }
  }

  // Return a resolved promise
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, &undefined_val);
  JS_FreeValue(ctx, resolve_method);
  JS_FreeValue(ctx, promise_ctor);
  return promise;
}

// WritableStreamDefaultWriter implementation
typedef struct {
  JSValue stream;
  bool closed;
  bool errored;
  int desired_size;
  int high_water_mark;               // Inherited from the stream's highWaterMark
  bool high_water_mark_is_infinity;  // True if highWaterMark is Infinity
} JSRT_WritableStreamDefaultWriter;

static void JSRT_WritableStreamDefaultWriterFinalize(JSRuntime* rt, JSValue val) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(val, JSRT_WritableStreamDefaultWriterClassID);
  if (writer) {
    if (!JS_IsUndefined(writer->stream)) {
      JS_FreeValueRT(rt, writer->stream);
    }
    free(writer);
  }
}

static JSClassDef JSRT_WritableStreamDefaultWriterClass = {
    .class_name = "WritableStreamDefaultWriter",
    .finalizer = JSRT_WritableStreamDefaultWriterFinalize,
};

static JSValue JSRT_WritableStreamDefaultWriterConstructor(JSContext* ctx, JSValueConst new_target, int argc,
                                                           JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "WritableStreamDefaultWriter constructor requires a WritableStream argument");
  }

  JSValue stream_val = argv[0];

  // Check if it's a WritableStream by trying to get the opaque data
  JSRT_WritableStream* stream = JS_GetOpaque(stream_val, JSRT_WritableStreamClassID);
  if (!stream) {
    // Check if the argument is actually a WritableStream by checking prototype or constructor
    JSValue proto = JS_GetPrototype(ctx, stream_val);
    JSValue writablestream_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "WritableStream");
    JSValue writablestream_proto = JS_GetPropertyStr(ctx, writablestream_ctor, "prototype");

    int is_equal = JS_StrictEq(ctx, proto, writablestream_proto);
    bool is_writablestream = (is_equal == 1);

    JS_FreeValue(ctx, proto);
    JS_FreeValue(ctx, writablestream_ctor);
    JS_FreeValue(ctx, writablestream_proto);

    if (!is_writablestream) {
      return JS_ThrowTypeError(
          ctx, "WritableStreamDefaultWriter constructor should get a WritableStream object as argument");
    }

    // If we reach here, it might be a WritableStream but without opaque data somehow
    // This shouldn't happen in normal cases
    return JS_ThrowTypeError(ctx, "Invalid WritableStream object");
  }

  if (stream->locked) {
    return JS_ThrowTypeError(ctx, "WritableStream is already locked to a writer");
  }

  stream->locked = true;

  JSRT_WritableStreamDefaultWriter* writer = malloc(sizeof(JSRT_WritableStreamDefaultWriter));
  writer->stream = JS_DupValue(ctx, stream_val);
  writer->closed = false;
  writer->errored = false;
  writer->desired_size = 1;  // Default desired size

  // Inherit highWaterMark from the stream
  writer->high_water_mark = stream->high_water_mark;
  writer->high_water_mark_is_infinity = stream->high_water_mark_is_infinity;

  JSValue obj = JS_NewObjectClass(ctx, JSRT_WritableStreamDefaultWriterClassID);
  JS_SetOpaque(obj, writer);
  return obj;
}

static JSValue JSRT_WritableStreamDefaultWriterGetDesiredSize(JSContext* ctx, JSValueConst this_val, int argc,
                                                              JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Check if the stream is errored
  JSRT_WritableStream* stream = JS_GetOpaque(writer->stream, JSRT_WritableStreamClassID);
  if (stream && !JS_IsUndefined(stream->controller)) {
    JSRT_WritableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_WritableStreamDefaultControllerClassID);
    if (controller && controller->errored) {
      return JS_NULL;  // Return null for errored streams
    }
  }

  if (writer->high_water_mark_is_infinity) {
    return JS_NewFloat64(ctx, INFINITY);
  }
  return JS_NewInt32(ctx, writer->high_water_mark);
}

static JSValue JSRT_WritableStreamDefaultWriterGetClosed(JSContext* ctx, JSValueConst this_val, int argc,
                                                         JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Check if the stream is errored and return rejected promise
  JSRT_WritableStream* stream = JS_GetOpaque(writer->stream, JSRT_WritableStreamClassID);
  if (stream && !JS_IsUndefined(stream->controller)) {
    JSRT_WritableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_WritableStreamDefaultControllerClassID);
    if (controller && controller->errored) {
      // Return a rejected promise with the stored error
      JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
      JSValue reject_method = JS_GetPropertyStr(ctx, promise_ctor, "reject");
      JSValue error_val = JS_IsUndefined(controller->error_value) ? JS_NewString(ctx, "Stream errored")
                                                                  : JS_DupValue(ctx, controller->error_value);
      JSValue reject_args[] = {error_val};
      JSValue promise = JS_Call(ctx, reject_method, promise_ctor, 1, reject_args);

      JS_FreeValue(ctx, promise_ctor);
      JS_FreeValue(ctx, reject_method);
      JS_FreeValue(ctx, error_val);
      return promise;
    }
  }

  // Return a resolved promise for now (simplified implementation)
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue resolve_args[] = {undefined_val};
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, resolve_args);

  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, resolve_method);
  return promise;
}

static JSValue JSRT_WritableStreamDefaultWriterClose(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Get the stream
  JSRT_WritableStream* stream = JS_GetOpaque(writer->stream, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Mark writer as closed
  writer->closed = true;

  // Check if we have an underlyingSink with a close method
  if (!JS_IsUndefined(stream->underlying_sink)) {
    JSValue close_method = JS_GetPropertyStr(ctx, stream->underlying_sink, "close");
    if (!JS_IsUndefined(close_method) && JS_IsFunction(ctx, close_method)) {
      // Call the close method WITHOUT controller argument per spec
      JSValue result = JS_Call(ctx, close_method, stream->underlying_sink, 0, NULL);
      JS_FreeValue(ctx, close_method);
      if (JS_IsException(result)) {
        return result;
      }
      JS_FreeValue(ctx, result);
    } else {
      JS_FreeValue(ctx, close_method);
    }
  }

  // Get the controller and close it
  if (!JS_IsUndefined(stream->controller)) {
    JSRT_WritableStreamDefaultController* controller =
        JS_GetOpaque(stream->controller, JSRT_WritableStreamDefaultControllerClassID);
    if (controller) {
      controller->closed = true;
    }
  }

  // Return resolved promise
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, &undefined_val);
  JS_FreeValue(ctx, resolve_method);
  JS_FreeValue(ctx, promise_ctor);
  return promise;
}

static JSValue JSRT_WritableStreamDefaultWriterAbort(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Get the stream
  JSRT_WritableStream* stream = JS_GetOpaque(writer->stream, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Mark writer as closed/errored
  writer->closed = true;
  writer->errored = true;

  // Get the abort reason
  JSValue reason = argc > 0 ? argv[0] : JS_UNDEFINED;

  // Check if we have an underlyingSink with an abort method
  if (!JS_IsUndefined(stream->underlying_sink)) {
    JSValue abort_method = JS_GetPropertyStr(ctx, stream->underlying_sink, "abort");
    if (!JS_IsUndefined(abort_method) && JS_IsFunction(ctx, abort_method)) {
      // Call the abort method with reason
      JSValue result = JS_Call(ctx, abort_method, stream->underlying_sink, 1, &reason);
      JS_FreeValue(ctx, abort_method);
      if (JS_IsException(result)) {
        return result;
      }
      JS_FreeValue(ctx, result);
    } else {
      JS_FreeValue(ctx, abort_method);
    }
  }

  // Return resolved promise with reason
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, &reason);
  JS_FreeValue(ctx, resolve_method);
  JS_FreeValue(ctx, promise_ctor);
  return promise;
}

static JSValue JSRT_WritableStreamDefaultWriterGetReady(JSContext* ctx, JSValueConst this_val, int argc,
                                                        JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Return a resolved promise (simplified implementation)
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue resolve_args[] = {undefined_val};
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, resolve_args);

  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, resolve_method);
  return promise;
}

static JSValue JSRT_WritableStreamDefaultWriterWrite(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Get the stream
  JSRT_WritableStream* stream = JS_GetOpaque(writer->stream, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Check if we have an underlyingSink with a write method
  if (!JS_IsUndefined(stream->underlying_sink)) {
    JSValue write_method = JS_GetPropertyStr(ctx, stream->underlying_sink, "write");
    if (!JS_IsUndefined(write_method) && JS_IsFunction(ctx, write_method)) {
      // Call the write method with chunk and controller
      JSValue chunk = argc > 0 ? argv[0] : JS_UNDEFINED;
      JSValue write_args[] = {chunk, stream->controller};
      JSValue result = JS_Call(ctx, write_method, stream->underlying_sink, 2, write_args);

      if (JS_IsException(result)) {
        JS_FreeValue(ctx, write_method);
        return result;
      }
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, write_method);
  }

  // Return a resolved promise (simplified implementation)
  JSValue promise_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "Promise");
  JSValue resolve_method = JS_GetPropertyStr(ctx, promise_ctor, "resolve");
  JSValue undefined_val = JS_UNDEFINED;
  JSValue resolve_args[] = {undefined_val};
  JSValue promise = JS_Call(ctx, resolve_method, promise_ctor, 1, resolve_args);

  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, resolve_method);
  return promise;
}

static JSValue JSRT_WritableStreamDefaultWriterReleaseLock(JSContext* ctx, JSValueConst this_val, int argc,
                                                           JSValueConst* argv) {
  JSRT_WritableStreamDefaultWriter* writer = JS_GetOpaque(this_val, JSRT_WritableStreamDefaultWriterClassID);
  if (!writer) {
    return JS_EXCEPTION;
  }

  // Get the associated stream
  JSRT_WritableStream* stream = JS_GetOpaque(writer->stream, JSRT_WritableStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }

  // Release the lock on the stream
  stream->locked = false;

  // Mark the writer as closed
  writer->closed = true;

  return JS_UNDEFINED;
}

// TransformStream implementation
typedef struct {
  JSValue readable;
  JSValue writable;
} JSRT_TransformStream;

static void JSRT_TransformStreamFinalize(JSRuntime* rt, JSValue val) {
  JSRT_TransformStream* stream = JS_GetOpaque(val, JSRT_TransformStreamClassID);
  if (stream) {
    if (!JS_IsUndefined(stream->readable)) {
      JS_FreeValueRT(rt, stream->readable);
    }
    if (!JS_IsUndefined(stream->writable)) {
      JS_FreeValueRT(rt, stream->writable);
    }
    free(stream);
  }
}

static JSClassDef JSRT_TransformStreamClass = {
    .class_name = "TransformStream",
    .finalizer = JSRT_TransformStreamFinalize,
};

static JSValue JSRT_TransformStreamConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSRT_TransformStream* stream = malloc(sizeof(JSRT_TransformStream));

  // Create readable and writable streams
  JSValue readable_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "ReadableStream");
  JSValue writable_ctor = JS_GetPropertyStr(ctx, JS_GetGlobalObject(ctx), "WritableStream");

  stream->readable = JS_CallConstructor(ctx, readable_ctor, 0, NULL);
  stream->writable = JS_CallConstructor(ctx, writable_ctor, 0, NULL);

  JS_FreeValue(ctx, readable_ctor);
  JS_FreeValue(ctx, writable_ctor);

  JSValue obj = JS_NewObjectClass(ctx, JSRT_TransformStreamClassID);
  JS_SetOpaque(obj, stream);
  return obj;
}

static JSValue JSRT_TransformStreamGetReadable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_TransformStream* stream = JS_GetOpaque(this_val, JSRT_TransformStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }
  return JS_DupValue(ctx, stream->readable);
}

static JSValue JSRT_TransformStreamGetWritable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSRT_TransformStream* stream = JS_GetOpaque(this_val, JSRT_TransformStreamClassID);
  if (!stream) {
    return JS_EXCEPTION;
  }
  return JS_DupValue(ctx, stream->writable);
}

/* ---- CompressionStream / DecompressionStream (real zlib-backed) ----
 * Modeled on nx.js source/compression.c: a z_stream is driven incrementally
 * from the WritableStream write/close path, and produced bytes are enqueued
 * into the paired ReadableStream controller. The readable controller is
 * extracted directly from the C-side JSRT_ReadableStream struct (streams.c
 * owns both class IDs in this translation unit), so no JS-visible capture
 * state is needed. The z_stream lives in a malloc'd state attached to the
 * CompressionStream instance opaque and is freed by the class finalizer. */

#define JSRT_COMP_OUT_CHUNK 16384

typedef struct {
  z_stream zs;
  bool is_compress;
  bool finished;
  uint8_t* out_buf;
} JSRT_CompressionState;

static void JSRT_CompressionStateFree(JSRT_CompressionState* st) {
  if (!st)
    return;
  if (st->is_compress) {
    deflateEnd(&st->zs);
  } else {
    inflateEnd(&st->zs);
  }
  free(st->out_buf);
  free(st);
}

static void JSRT_CompressionStreamClearException(JSContext* ctx) {
  JSValue exc = JS_GetException(ctx);
  JS_FreeValue(ctx, exc);
}

/* Feed zlib from [in, in+in_len) and enqueue all produced bytes into
 * `controller` (the C-side ReadableStreamDefaultController object). Returns
 * 0 on success, -1 on zlib failure (exception left set on ctx). */
static int JSRT_CompressionPump(JSContext* ctx, JSRT_CompressionState* st, JSValue controller,
                                const uint8_t* in, size_t in_len, bool finish) {
  if (!st->out_buf) {
    st->out_buf = malloc(JSRT_COMP_OUT_CHUNK);
    if (!st->out_buf) {
      JS_ThrowOutOfMemory(ctx);
      return -1;
    }
  }

  st->zs.next_in = (Bytef*)(void*)(uintptr_t)in;
  st->zs.avail_in = (uInt)in_len;

  while (1) {
    st->zs.next_out = st->out_buf;
    st->zs.avail_out = JSRT_COMP_OUT_CHUNK;
    int ret;
    if (st->is_compress) {
      ret = deflate(&st->zs, finish ? Z_FINISH : Z_NO_FLUSH);
      if (ret != Z_OK && ret != Z_BUF_ERROR && ret != Z_STREAM_END) {
        JS_ThrowTypeError(ctx, "deflate failed (zlib rc=%d)", ret);
        return -1;
      }
    } else {
      ret = inflate(&st->zs, finish ? Z_FINISH : Z_NO_FLUSH);
      if (ret != Z_OK && ret != Z_BUF_ERROR && ret != Z_STREAM_END) {
        JS_ThrowTypeError(ctx, "invalid compressed data (zlib rc=%d)", ret);
        return -1;
      }
    }
    size_t produced = JSRT_COMP_OUT_CHUNK - st->zs.avail_out;
    if (produced > 0) {
      JSValue chunk = JS_NewUint8ArrayCopy(ctx, st->out_buf, produced);
      if (JS_IsException(chunk)) {
        return -1;
      }
      JSValue ctl = JS_DupValue(ctx, controller);
      JSValue enq = JS_GetPropertyStr(ctx, ctl, "enqueue");
      JSValue args[1];
      args[0] = chunk;
      JSValue r = JS_Call(ctx, enq, ctl, 1, args);
      JS_FreeValue(ctx, enq);
      JS_FreeValue(ctx, ctl);
      JS_FreeValue(ctx, chunk);
      if (JS_IsException(r)) {
        return -1;
      }
      JS_FreeValue(ctx, r);
    }
    if (ret == Z_STREAM_END) {
      st->finished = true;
      break;
    }
    if (st->zs.avail_out > 0) {
      // Output drained; remaining input is buffered inside zlib.
      break;
    }
    // Output buffer full; loop to drain more.
  }
  return 0;
}

// Extract the C-side readable controller from a jsrt ReadableStream value.
// Returns an empty JSValue (undefined) if the shape is not as expected.
static JSValue JSRT_CompressionGetReadableController(JSContext* ctx, JSValue readable) {
  JSRT_ReadableStream* stream = JS_GetOpaque(readable, JSRT_ReadableStreamClassID);
  if (!stream || JS_IsUndefined(stream->controller)) {
    return JS_UNDEFINED;
  }
  return JS_DupValue(ctx, stream->controller);
}

/* Shared write()/close()/abort() implementation. These are CFunctionData
 * closures over the CompressionStream instance (func_data[0] = instance,
 * magic: 0 = write, 1 = close, 2 = abort). argv[0] for write is the chunk;
 * for abort it is the reason. `this` is ignored so the WritableStream can
 * invoke them with its own underlying-sink receiver. */
static JSValue JSRT_CompressionStreamMethod(JSContext* ctx, JSValueConst this_val, int argc,
                                            JSValueConst* argv, int magic, JSValueConst* func_data) {
  JSValueConst this_obj = func_data[0];
  JSRT_CompressionState* st = (JSRT_CompressionState*)JS_GetOpaque(this_obj, JSRT_CompressionStreamClassID);
  if (!st) {
    return JS_ThrowTypeError(ctx, "not a CompressionStream instance");
  }

  if (magic == 0) {
    // write(chunk)
    if (argc < 1) {
      return JS_ThrowTypeError(ctx, "write requires a chunk");
    }
    jsrt_str_t view = {0};
    if (JS_IsException(jsrt_typed_array_data(ctx, argv[0], &view))) {
      JSRT_CompressionStreamClearException(ctx);
      return JS_ThrowTypeError(ctx, "chunk must be an ArrayBuffer or typed array");
    }
    JSValue readable = JS_GetPropertyStr(ctx, this_obj, "readable");
    if (JS_IsException(readable)) {
      return readable;
    }
    JSValue controller = JSRT_CompressionGetReadableController(ctx, readable);
    JS_FreeValue(ctx, readable);
    if (JS_IsUndefined(controller)) {
      JS_FreeValue(ctx, controller);
      return JS_ThrowTypeError(ctx, "readable side not initialized");
    }
    int rc = JSRT_CompressionPump(ctx, st, controller, view.start, view.length, false);
    JS_FreeValue(ctx, controller);
    if (rc < 0) {
      return JS_EXCEPTION;
    }
    return JS_UNDEFINED;
  }

  JSValue readable = JS_GetPropertyStr(ctx, this_obj, "readable");
  if (JS_IsException(readable)) {
    return readable;
  }
  JSValue controller = JSRT_CompressionGetReadableController(ctx, readable);
  JS_FreeValue(ctx, readable);
  if (JS_IsUndefined(controller)) {
    JS_FreeValue(ctx, controller);
    return JS_ThrowTypeError(ctx, "readable side not initialized");
  }

  JSValue ret;
  if (magic == 1) {
    // close(): drain remaining input, then close the readable side.
    if (JSRT_CompressionPump(ctx, st, controller, NULL, 0, true) < 0) {
      JS_FreeValue(ctx, controller);
      return JS_EXCEPTION;
    }
    JSValue ctl_close = JS_GetPropertyStr(ctx, controller, "close");
    ret = JS_Call(ctx, ctl_close, controller, 0, NULL);
    JS_FreeValue(ctx, ctl_close);
  } else {
    // abort(reason): error the readable side.
    JSValue ctl_err = JS_GetPropertyStr(ctx, controller, "error");
    JSValue err_args[1];
    err_args[0] = argc > 0 ? argv[0] : JS_UNDEFINED;
    ret = JS_Call(ctx, ctl_err, controller, 1, err_args);
    JS_FreeValue(ctx, ctl_err);
  }
  JS_FreeValue(ctx, controller);
  return ret;
}

static void JSRT_CompressionStreamFinalizer(JSRuntime* rt, JSValue val) {
  JSRT_CompressionState* st = (JSRT_CompressionState*)JS_GetOpaque(val, JSRT_CompressionStreamClassID);
  if (st) {
    JSRT_CompressionStateFree(st);
  }
}

static JSClassDef JSRT_CompressionStreamClass = {
    .class_name = "CompressionStream",
    .finalizer = JSRT_CompressionStreamFinalizer,
};

/* Constructor shared by CompressionStream (magic 0) and DecompressionStream
 * (magic 1). Builds the paired readable/writable streams with instance-level
 * write/close/abort methods that drive the shared z_stream. */
static JSValue JSRT_CompressionStreamConstructorMagic(JSContext* ctx, JSValueConst new_target, int argc,
                                                      JSValueConst* argv, int magic) {
  JSRT_CompressionState* st = calloc(1, sizeof(JSRT_CompressionState));
  if (!st) {
    return JS_ThrowOutOfMemory(ctx);
  }
  st->is_compress = (magic == 0);

  const char* format = "gzip";
  char format_buf[16];
  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    size_t flen = 0;
    const char* f = JS_ToCStringLen(ctx, &flen, argv[0]);
    if (!f || flen >= sizeof(format_buf)) {
      JS_FreeCString(ctx, f);
      free(st);
      return JS_ThrowTypeError(ctx, "unsupported format");
    }
    memcpy(format_buf, f, flen);
    format_buf[flen] = '\0';
    JS_FreeCString(ctx, f);
    if (strcmp(format_buf, "gzip") != 0 && strcmp(format_buf, "deflate") != 0 &&
        strcmp(format_buf, "deflate-raw") != 0) {
      free(st);
      return JS_ThrowTypeError(ctx, "unsupported format: expected 'gzip', 'deflate' or 'deflate-raw'");
    }
    format = format_buf;
  }

  if (st->is_compress) {
    int window_bits = MAX_WBITS | 16;        // gzip
    if (strcmp(format, "deflate") == 0) {
      window_bits = MAX_WBITS;               // zlib wrapper
    } else if (strcmp(format, "deflate-raw") == 0) {
      window_bits = -MAX_WBITS;              // raw
    }
    if (deflateInit2(&st->zs, Z_DEFAULT_COMPRESSION, Z_DEFLATED, window_bits, 8, Z_DEFAULT_STRATEGY) != Z_OK) {
      free(st);
      return JS_ThrowTypeError(ctx, "deflateInit2 failed");
    }
  } else {
    int window_bits = MAX_WBITS | 32;        // auto-detect gzip/zlib
    if (strcmp(format, "deflate-raw") == 0) {
      window_bits = -MAX_WBITS;              // raw
    } else if (strcmp(format, "gzip") == 0) {
      window_bits = MAX_WBITS | 16;
    }
    if (inflateInit2(&st->zs, window_bits) != Z_OK) {
      free(st);
      return JS_ThrowTypeError(ctx, "inflateInit2 failed");
    }
  }

  JSValue obj = JS_NewObjectClass(ctx, JSRT_CompressionStreamClassID);
  if (JS_IsException(obj)) {
    JSRT_CompressionStateFree(st);
    return obj;
  }
  JS_SetOpaque(obj, st);

  // Build the paired readable + writable streams.
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue rs_ctor = JS_GetPropertyStr(ctx, global, "ReadableStream");
  JSValue ws_ctor = JS_GetPropertyStr(ctx, global, "WritableStream");
  JS_FreeValue(ctx, global);
  if (!JS_IsFunction(ctx, rs_ctor) || !JS_IsFunction(ctx, ws_ctor)) {
    JS_FreeValue(ctx, rs_ctor);
    JS_FreeValue(ctx, ws_ctor);
    JS_FreeValue(ctx, obj);  // finalizer frees st
    return JS_ThrowTypeError(ctx, "ReadableStream/WritableStream unavailable");
  }

  JSValue readable = JS_CallConstructor(ctx, rs_ctor, 0, NULL);
  JS_FreeValue(ctx, rs_ctor);
  if (JS_IsException(readable)) {
    JS_FreeValue(ctx, ws_ctor);
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
  }

  // Instance methods drive the z_stream and the readable controller. The
  // instance is captured as CFunctionData so the WritableStream can invoke
  // them with any receiver.
  JSValueConst mdata[1];
  mdata[0] = obj;
  JSValue wfn = JS_NewCFunctionData(ctx, JSRT_CompressionStreamMethod, 1, 0, 1, mdata);
  JSValue cfn = JS_NewCFunctionData(ctx, JSRT_CompressionStreamMethod, 0, 1, 1, mdata);
  JSValue afn = JS_NewCFunctionData(ctx, JSRT_CompressionStreamMethod, 1, 2, 1, mdata);

  JSValue sink = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, sink, "write", wfn);
  JS_SetPropertyStr(ctx, sink, "close", cfn);
  JS_SetPropertyStr(ctx, sink, "abort", afn);
  JSValueConst ws_args[1];
  ws_args[0] = sink;
  JSValue writable = JS_CallConstructor(ctx, ws_ctor, 1, ws_args);
  JS_FreeValue(ctx, sink);
  JS_FreeValue(ctx, ws_ctor);
  if (JS_IsException(writable)) {
    JS_FreeValue(ctx, readable);
    JS_FreeValue(ctx, obj);
    return JS_EXCEPTION;
  }

  JS_SetPropertyStr(ctx, obj, "readable", readable);
  JS_SetPropertyStr(ctx, obj, "writable", writable);
  return obj;
}

static JSValue JSRT_CompressionStreamCtor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  return JSRT_CompressionStreamConstructorMagic(ctx, new_target, argc, argv, 0);
}

static JSValue JSRT_DecompressionStreamCtor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  return JSRT_CompressionStreamConstructorMagic(ctx, new_target, argc, argv, 1);
}

void JSRT_StreamsInitCompressionStream(JSRT_Runtime* rt) {
  JS_NewClassID(&JSRT_CompressionStreamClassID);
  JS_NewClass(rt->rt, JSRT_CompressionStreamClassID, &JSRT_CompressionStreamClass);

  JSValue ctor = JS_NewCFunction2(rt->ctx, JSRT_CompressionStreamCtor, "CompressionStream", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(rt->ctx, rt->global, "CompressionStream", ctor);

  JSValue dctor = JS_NewCFunction2(rt->ctx, JSRT_DecompressionStreamCtor, "DecompressionStream", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(rt->ctx, rt->global, "DecompressionStream", dctor);
}

void JSRT_StreamsInitDecompressionStream(JSRT_Runtime* rt) {
  // DecompressionStream shares the class and constructor machinery with
  // CompressionStream (registered together above); this symbol exists so the
  // header contract stays explicit for future split-direction refactors.
}


/* ---- ByteLengthQueuingStrategy / CountQueuingStrategy (Web Streams) ---- */
/* The streams implementation reads `size` and `highWaterMark` from the
 * strategy object; these are the two default strategies Node exposes as
 * globals. size(chunk) = chunk.byteLength / 1 per the Web Streams spec. */
static JSValue JSRT_ByteLengthQueuingStrategySize(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  if (argc < 1 || JS_IsUndefined(argv[0])) return JS_NewInt32(ctx, 0);
  JSValue byteLength = JS_GetPropertyStr(ctx, argv[0], "byteLength");
  if (JS_IsException(byteLength)) return byteLength;
  if (JS_IsUndefined(byteLength)) {
    JS_FreeValue(ctx, byteLength);
    return JS_NewInt32(ctx, 0);
  }
  JSValue n = JS_ToNumber(ctx, byteLength);
  JS_FreeValue(ctx, byteLength);
  return n;
}

static JSValue JSRT_CountQueuingStrategySize(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)ctx; (void)this_val; (void)argc; (void)argv;
  return JS_NewInt32(ctx, 1);
}

static JSValue JSRT_QueuingStrategyConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv,
                                               JSValue (*size_fn)(JSContext*, JSValueConst, int, JSValueConst*),
                                               const char* name) {
  (void)new_target;
  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj)) return obj;
  JS_SetPropertyStr(ctx, obj, "size", JS_NewCFunction(ctx, size_fn, "size", 1));
  /* options: object with highWaterMark, or a raw number */
  if (argc > 0) {
    JSValue hwm;
    if (JS_IsObject(argv[0]) && !JS_IsArray(ctx, argv[0])) {
      hwm = JS_GetPropertyStr(ctx, argv[0], "highWaterMark");
    } else {
      hwm = JS_ToNumber(ctx, argv[0]);
    }
    if (!JS_IsException(hwm)) {
      JS_SetPropertyStr(ctx, obj, "highWaterMark", hwm);
    } else {
      JS_FreeValue(ctx, hwm);
    }
  }
  return obj;
}

static JSValue JSRT_ByteLengthQueuingStrategyConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  return JSRT_QueuingStrategyConstructor(ctx, new_target, argc, argv, JSRT_ByteLengthQueuingStrategySize, "ByteLengthQueuingStrategy");
}

static JSValue JSRT_CountQueuingStrategyConstructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  return JSRT_QueuingStrategyConstructor(ctx, new_target, argc, argv, JSRT_CountQueuingStrategySize, "CountQueuingStrategy");
}

void JSRT_RuntimeSetupStdStreams(JSRT_Runtime* rt) {
  JSRT_Debug("JSRT_RuntimeSetupStdStreams: initializing Streams API");

  JSContext* ctx = rt->ctx;

  // Register ReadableStream class
  JS_NewClassID(&JSRT_ReadableStreamClassID);
  JS_NewClass(rt->rt, JSRT_ReadableStreamClassID, &JSRT_ReadableStreamClass);

  JSValue readable_proto = JS_NewObject(ctx);

  // Properties
  JSValue get_locked = JS_NewCFunction(ctx, JSRT_ReadableStreamGetLocked, "get locked", 0);
  JSAtom locked_atom = JS_NewAtom(ctx, "locked");
  JS_DefinePropertyGetSet(ctx, readable_proto, locked_atom, get_locked, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, locked_atom);

  // Methods
  JS_SetPropertyStr(ctx, readable_proto, "getReader",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamGetReader, "getReader", 0));
  JS_SetPropertyStr(ctx, readable_proto, "cancel", JS_NewCFunction(ctx, JSRT_ReadableStreamCancel, "cancel", 1));

  // for-await support: ReadableStream.prototype[Symbol.asyncIterator]
  {
    JSValue async_iter_sym = jsrt_stream_get_async_iterator_symbol(ctx);
    if (!JS_IsUndefined(async_iter_sym) && !JS_IsException(async_iter_sym)) {
      JSAtom atom = JS_ValueToAtom(ctx, async_iter_sym);
      if (atom != JS_ATOM_NULL) {
        JSValue fn = JS_NewCFunction(ctx, JSRT_ReadableStreamAsyncIterator, "[Symbol.asyncIterator]", 0);
        JS_DefinePropertyValue(ctx, readable_proto, atom, fn, JS_PROP_C_W_E);
        JS_FreeAtom(ctx, atom);
      }
    }
    JS_FreeValue(ctx, async_iter_sym);
  }

  JS_SetClassProto(ctx, JSRT_ReadableStreamClassID, readable_proto);

  JSValue readable_ctor =
      JS_NewCFunction2(ctx, JSRT_ReadableStreamConstructor, "ReadableStream", 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, readable_ctor, readable_proto);
  JS_SetPropertyStr(ctx, rt->global, "ReadableStream", readable_ctor);

  // Register ReadableStreamDefaultController class
  JS_NewClassID(&JSRT_ReadableStreamDefaultControllerClassID);
  JS_NewClass(rt->rt, JSRT_ReadableStreamDefaultControllerClassID, &JSRT_ReadableStreamDefaultControllerClass);

  // Register ReadableStreamDefaultReader class
  JS_NewClassID(&JSRT_ReadableStreamDefaultReaderClassID);
  JS_NewClass(rt->rt, JSRT_ReadableStreamDefaultReaderClassID, &JSRT_ReadableStreamDefaultReaderClass);

  JSValue reader_proto = JS_NewObject(ctx);

  // Properties
  JSValue get_closed = JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultReaderGetClosed, "get closed", 0);
  JSAtom closed_atom = JS_NewAtom(ctx, "closed");
  JS_DefinePropertyGetSet(ctx, reader_proto, closed_atom, get_closed, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, closed_atom);

  // Methods
  JS_SetPropertyStr(ctx, reader_proto, "read", JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultReaderRead, "read", 0));
  JS_SetPropertyStr(ctx, reader_proto, "cancel",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultReaderCancel, "cancel", 1));
  JS_SetPropertyStr(ctx, reader_proto, "releaseLock",
                    JS_NewCFunction(ctx, JSRT_ReadableStreamDefaultReaderReleaseLock, "releaseLock", 0));

  JSValue reader_ctor = JS_NewCFunction2(ctx, JSRT_ReadableStreamDefaultReaderConstructor,
                                         "ReadableStreamDefaultReader", 1, JS_CFUNC_constructor, 0);

  // Set prototype property on constructor function
  JS_SetPropertyStr(ctx, reader_ctor, "prototype", JS_DupValue(ctx, reader_proto));

  // Set constructor property on prototype
  JS_SetPropertyStr(ctx, reader_proto, "constructor", JS_DupValue(ctx, reader_ctor));

  JS_SetClassProto(ctx, JSRT_ReadableStreamDefaultReaderClassID, reader_proto);
  JS_SetPropertyStr(ctx, rt->global, "ReadableStreamDefaultReader", reader_ctor);

  // Register WritableStream class
  JS_NewClassID(&JSRT_WritableStreamClassID);
  JS_NewClass(rt->rt, JSRT_WritableStreamClassID, &JSRT_WritableStreamClass);

  // Register WritableStreamDefaultController class
  JS_NewClassID(&JSRT_WritableStreamDefaultControllerClassID);
  JS_NewClass(rt->rt, JSRT_WritableStreamDefaultControllerClassID, &JSRT_WritableStreamDefaultControllerClass);

  JSValue writable_proto = JS_NewObject(ctx);

  // Properties
  JSValue get_locked_w = JS_NewCFunction(ctx, JSRT_WritableStreamGetLocked, "get locked", 0);
  JSAtom locked_atom_w = JS_NewAtom(ctx, "locked");
  JS_DefinePropertyGetSet(ctx, writable_proto, locked_atom_w, get_locked_w, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, locked_atom_w);

  // Methods
  JS_SetPropertyStr(ctx, writable_proto, "getWriter",
                    JS_NewCFunction(ctx, JSRT_WritableStreamGetWriter, "getWriter", 0));
  JS_SetPropertyStr(ctx, writable_proto, "abort", JS_NewCFunction(ctx, JSRT_WritableStreamAbort, "abort", 1));
  JS_SetPropertyStr(ctx, writable_proto, "close", JS_NewCFunction(ctx, JSRT_WritableStreamClose, "close", 0));

  JS_SetClassProto(ctx, JSRT_WritableStreamClassID, writable_proto);

  JSValue writable_ctor =
      JS_NewCFunction2(ctx, JSRT_WritableStreamConstructor, "WritableStream", 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, writable_ctor, writable_proto);
  JS_SetPropertyStr(ctx, rt->global, "WritableStream", writable_ctor);

  // Register WritableStreamDefaultWriter class
  JS_NewClassID(&JSRT_WritableStreamDefaultWriterClassID);
  JS_NewClass(rt->rt, JSRT_WritableStreamDefaultWriterClassID, &JSRT_WritableStreamDefaultWriterClass);

  JSValue writer_proto = JS_NewObject(ctx);

  // Properties
  JSValue get_desired_size = JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterGetDesiredSize, "get desiredSize", 0);
  JSValue get_closed_writer = JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterGetClosed, "get closed", 0);
  JSValue get_ready = JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterGetReady, "get ready", 0);

  JSAtom desired_size_atom = JS_NewAtom(ctx, "desiredSize");
  JSAtom closed_writer_atom = JS_NewAtom(ctx, "closed");
  JSAtom ready_atom = JS_NewAtom(ctx, "ready");

  JS_DefinePropertyGetSet(ctx, writer_proto, desired_size_atom, get_desired_size, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, writer_proto, closed_writer_atom, get_closed_writer, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, writer_proto, ready_atom, get_ready, JS_UNDEFINED, JS_PROP_CONFIGURABLE);

  JS_FreeAtom(ctx, desired_size_atom);
  JS_FreeAtom(ctx, closed_writer_atom);
  JS_FreeAtom(ctx, ready_atom);

  // Methods
  JS_SetPropertyStr(ctx, writer_proto, "write",
                    JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterWrite, "write", 1));
  JS_SetPropertyStr(ctx, writer_proto, "close",
                    JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterClose, "close", 0));
  JS_SetPropertyStr(ctx, writer_proto, "abort",
                    JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterAbort, "abort", 1));
  JS_SetPropertyStr(ctx, writer_proto, "releaseLock",
                    JS_NewCFunction(ctx, JSRT_WritableStreamDefaultWriterReleaseLock, "releaseLock", 0));

  JSValue writer_ctor = JS_NewCFunction2(ctx, JSRT_WritableStreamDefaultWriterConstructor,
                                         "WritableStreamDefaultWriter", 1, JS_CFUNC_constructor, 0);

  // Set prototype property on constructor function
  JS_SetPropertyStr(ctx, writer_ctor, "prototype", JS_DupValue(ctx, writer_proto));

  // Set constructor property on prototype
  JS_SetPropertyStr(ctx, writer_proto, "constructor", JS_DupValue(ctx, writer_ctor));

  JS_SetClassProto(ctx, JSRT_WritableStreamDefaultWriterClassID, writer_proto);
  JS_SetPropertyStr(ctx, rt->global, "WritableStreamDefaultWriter", writer_ctor);

  // Register TransformStream class
  JS_NewClassID(&JSRT_TransformStreamClassID);
  JS_NewClass(rt->rt, JSRT_TransformStreamClassID, &JSRT_TransformStreamClass);

  JSValue transform_proto = JS_NewObject(ctx);

  // Properties
  JSValue get_readable = JS_NewCFunction(ctx, JSRT_TransformStreamGetReadable, "get readable", 0);
  JSValue get_writable = JS_NewCFunction(ctx, JSRT_TransformStreamGetWritable, "get writable", 0);
  JSAtom readable_atom = JS_NewAtom(ctx, "readable");
  JSAtom writable_atom = JS_NewAtom(ctx, "writable");
  JS_DefinePropertyGetSet(ctx, transform_proto, readable_atom, get_readable, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_DefinePropertyGetSet(ctx, transform_proto, writable_atom, get_writable, JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, readable_atom);
  JS_FreeAtom(ctx, writable_atom);

  JS_SetClassProto(ctx, JSRT_TransformStreamClassID, transform_proto);

  JSValue transform_ctor =
      JS_NewCFunction2(ctx, JSRT_TransformStreamConstructor, "TransformStream", 0, JS_CFUNC_constructor, 0);
  JS_SetConstructor(ctx, transform_ctor, transform_proto);
  JS_SetPropertyStr(ctx, rt->global, "TransformStream", transform_ctor);

  /* Default Web Streams queuing strategies (Node/whatwg-aligned globals). */
  JSValue bytelen_ctor =
      JS_NewCFunction2(ctx, JSRT_ByteLengthQueuingStrategyConstructor, "ByteLengthQueuingStrategy", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, rt->global, "ByteLengthQueuingStrategy", bytelen_ctor);

  JSValue count_ctor =
      JS_NewCFunction2(ctx, JSRT_CountQueuingStrategyConstructor, "CountQueuingStrategy", 1, JS_CFUNC_constructor, 0);
  JS_SetPropertyStr(ctx, rt->global, "CountQueuingStrategy", count_ctor);

  JSRT_StreamsInitCompressionStream(rt);
}