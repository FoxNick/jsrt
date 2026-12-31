#include <ctype.h>
#include "../../util/debug.h"
#include "../../util/jsutils.h"
#include "../../util/user_agent.h"
#include "http_internal.h"

// ServerResponse class implementation
// This file contains the HTTP ServerResponse class

// Forward declaration
static JSValue js_http_response_headers_sent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// Fetch JSHttpResponse state from . Native ServerResponse objects carry it
// in the class Opaque slot; legacy-inheritance mock objects (ServerResponse.call(obj),
// e.g. light-my-request) are plain JS objects of a different class_id, so the Opaque
// lookup fails. For those we stash the pointer in a hidden numeric property instead.
static JSHttpResponse* js_get_response(JSContext* ctx, JSValueConst this_val) {
  JSHttpResponse* res = JS_GetOpaque(this_val, js_http_response_class_id);
  if (res) return res;
  JSAtom atom = JS_NewAtom(ctx, "__jsrtResPtr");
  if (atom == JS_ATOM_NULL) return NULL;
  JSValue pv = JS_GetProperty(ctx, this_val, atom);
  JS_FreeAtom(ctx, atom);
  if (!JS_IsUndefined(pv) && !JS_IsNull(pv)) {
    int64_t ip = 0;
    if (JS_ToInt64Ext(ctx, &ip, pv) == 0 && ip) res = (JSHttpResponse*)(intptr_t)ip;
  }
  JS_FreeValue(ctx, pv);
  return res;
}

// Node's ServerResponse.assignSocket(socket): attach a socket for writing.
// light-my-request calls this on mock responses; without it ES5-inheritance
// mocks fail with "assignSocket is not a function".
JSValue js_http_response_assign_socket(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) return JS_ThrowTypeError(ctx, "assignSocket called on non-ServerResponse");
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return JS_ThrowTypeError(ctx, "assignSocket requires a socket object");
  }
  if (!JS_IsUndefined(res->socket)) JS_FreeValue(ctx, res->socket);
  res->socket = JS_DupValue(ctx, argv[0]);
  return JS_DupValue(ctx, this_val);
}

// Node aliases: response.socket === response.connection. light-my-request
// mocks call `this.connection.once(...)` after assignSocket().
JSValue js_http_response_get_socket(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  return res && !JS_IsUndefined(res->socket) ? JS_DupValue(ctx, res->socket) : JS_NULL;
}

// Response writeHead method
JSValue js_http_response_write_head(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || res->headers_sent) {
    return JS_ThrowTypeError(ctx, "Headers already sent");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "writeHead requires status code");
  }

  JS_ToInt32(ctx, &res->status_code, argv[0]);

  /* Node's writeHead(status[, statusMessage][, headers]): the headers
   * object may be the 2nd or 3rd argument. Previously only the 3-arg form
   * stored headers; writeHead(status, {..}) treated the object as a status
   * message and silently dropped every custom header (reproduced: a
   * writeHead(200, {'content-type':...}) response arrived with only the
   * built-in Server/Transfer-Encoding headers). */
  int msg_idx = -1;
  int hdr_idx = -1;
  for (int i = 1; i < argc; i++) {
    if (JS_IsObject(argv[i]) && hdr_idx < 0) {
      hdr_idx = i;
    } else if (msg_idx < 0 && !JS_IsObject(argv[i])) {
      msg_idx = i;
    }
  }
  if (msg_idx >= 0) {
    const char* message = JS_ToCString(ctx, argv[msg_idx]);
    if (message) {
      free(res->status_message);
      res->status_message = strdup(message);
      JS_FreeCString(ctx, message);
    }
  }
  if (hdr_idx >= 0) {
    res->headers = JS_DupValue(ctx, argv[hdr_idx]);
  }

  return JS_UNDEFINED;
}

static int http_response_buffer_chunk(JSContext* ctx, JSStreamData* stream, JSValue chunk) {
  if (!stream) {
    JS_FreeValue(ctx, chunk);
    return -1;
  }

  if (stream->buffer_size >= stream->buffer_capacity) {
    size_t new_capacity = stream->buffer_capacity == 0 ? 8 : stream->buffer_capacity * 2;
    JSValue* new_buffer = realloc(stream->buffered_data, sizeof(JSValue) * new_capacity);
    if (!new_buffer) {
      JS_FreeValue(ctx, chunk);
      return -1;
    }
    stream->buffered_data = new_buffer;
    stream->buffer_capacity = new_capacity;
  }

  stream->buffered_data[stream->buffer_size++] = chunk;
  return 0;
}

static void http_response_write_to_socket(JSHttpResponse* res, const char* data, size_t data_len) {
  if (!res || data_len == 0 || JS_IsUndefined(res->socket)) {
    return;
  }

  JSContext* ctx = res->ctx;
  JSValue write_method = JS_GetPropertyStr(ctx, res->socket, "write");
  if (JS_IsFunction(ctx, write_method)) {
    if (res->use_chunked) {
      if (data_len > 0) {
        char chunk_header[32];
        snprintf(chunk_header, sizeof(chunk_header), "%zx\r\n", data_len);

        // Chunk header is text - safe to use string
        JSValue chunk_start = JS_NewString(ctx, chunk_header);
        JS_Call(ctx, write_method, res->socket, 1, &chunk_start);
        JS_FreeValue(ctx, chunk_start);

        // Body data may be binary - use ArrayBuffer to avoid UTF-8 corruption
        JSValue body_data = JS_NewArrayBufferCopy(ctx, (const uint8_t*)data, data_len);
        JS_Call(ctx, write_method, res->socket, 1, &body_data);
        JS_FreeValue(ctx, body_data);

        // Chunk end is text
        JSValue chunk_end = JS_NewString(ctx, "\r\n");
        JS_Call(ctx, write_method, res->socket, 1, &chunk_end);
        JS_FreeValue(ctx, chunk_end);
      }
    } else {
      // Body data may be binary - use ArrayBuffer to avoid UTF-8 corruption
      JSValue body_data = JS_NewArrayBufferCopy(ctx, (const uint8_t*)data, data_len);
      JS_Call(ctx, write_method, res->socket, 1, &body_data);
      JS_FreeValue(ctx, body_data);
    }
  }
  JS_FreeValue(ctx, write_method);
}

static void http_response_update_backpressure(JSHttpResponse* res, size_t bytes_written, bool* can_write_more) {
  if (!res || !res->stream) {
    return;
  }

  if (bytes_written > (size_t)res->stream->options.highWaterMark) {
    res->stream->need_drain = true;
    if (can_write_more) {
      *can_write_more = false;
    }
  }
}

static void http_response_process_write_callbacks(JSContext* ctx, JSHttpResponse* res, JSValue error) {
  if (!res || !res->stream || res->stream->write_callback_count == 0) {
    return;
  }

  bool has_error = !JS_IsUndefined(error) && !JS_IsNull(error);

  for (size_t i = 0; i < res->stream->write_callback_count; i++) {
    JSValue callback = res->stream->write_callbacks[i].callback;
    if (JS_IsUndefined(callback)) {
      continue;
    }

    JSValue result;
    if (has_error) {
      JSValue arg = JS_DupValue(ctx, error);
      JSValue args[1] = {arg};
      result = JS_Call(ctx, callback, res->response_obj, 1, args);
      JS_FreeValue(ctx, arg);
    } else {
      result = JS_Call(ctx, callback, res->response_obj, 0, NULL);
    }
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, callback);
  }

  res->stream->write_callback_count = 0;
}

static void http_response_flush_buffer(JSHttpResponse* res) {
  if (!res || !res->stream || res->stream->buffer_size == 0) {
    return;
  }

  JSContext* ctx = res->ctx;
  for (size_t i = 0; i < res->stream->buffer_size; i++) {
    JSValue chunk_val = res->stream->buffered_data[i];
    /* Buffered chunks are ArrayBuffers (JS_NewArrayBufferCopy in
     * js_http_response_write). JS_ToCStringLen on an ArrayBuffer yields the
     * literal string "[object ArrayBuffer]", so extract raw bytes instead. */
    jsrt_bytes_t body_bytes;
    if (jsrt_to_bytes(ctx, &body_bytes, chunk_val) == 0 && body_bytes.start != NULL) {
      http_response_write_to_socket(res, (const char*)body_bytes.start, body_bytes.length);
      http_response_update_backpressure(res, body_bytes.length, NULL);
      if (body_bytes.tag == JSRT_BYTES_TAG_STRING) {
        JS_FreeCString(ctx, (const char*)body_bytes.start);
      }
    }
    JS_FreeValue(ctx, chunk_val);
  }
  res->stream->buffer_size = 0;
}

// Response write method
JSValue js_http_response_write(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Check if response is already finished
  if (res->finished) {
    return JS_ThrowTypeError(ctx, "Cannot write after end");
  }

  if (res->stream && res->stream->destroyed) {
    return JS_ThrowTypeError(ctx, "Response has been destroyed");
  }

  if (!res->headers_sent) {
    // Send headers first (implicit writeHead)
    if (res->status_code == 0)
      res->status_code = 200;
    if (!res->status_message)
      res->status_message = strdup("OK");

    // CRITICAL FIX #1.3: Build headers with dynamic allocation to prevent buffer overflow
    size_t buffer_capacity = 4096;
    size_t buffer_size = 0;
    char* header_buffer = malloc(buffer_capacity);
    if (!header_buffer) {
      return JS_ThrowOutOfMemory(ctx);
    }

    // Helper macro for safe append
#define APPEND_HEADER(fmt, ...)                                                                            \
  do {                                                                                                     \
    int needed = snprintf(NULL, 0, fmt, __VA_ARGS__);                                                      \
    if (needed < 0) {                                                                                      \
      free(header_buffer);                                                                                 \
      return JS_ThrowInternalError(ctx, "Header formatting error");                                        \
    }                                                                                                      \
    if (buffer_size + needed + 1 > buffer_capacity) {                                                      \
      size_t new_capacity = (buffer_size + needed + 1) * 2;                                                \
      char* new_buffer = realloc(header_buffer, new_capacity);                                             \
      if (!new_buffer) {                                                                                   \
        free(header_buffer);                                                                               \
        return JS_ThrowOutOfMemory(ctx);                                                                   \
      }                                                                                                    \
      header_buffer = new_buffer;                                                                          \
      buffer_capacity = new_capacity;                                                                      \
    }                                                                                                      \
    buffer_size += snprintf(header_buffer + buffer_size, buffer_capacity - buffer_size, fmt, __VA_ARGS__); \
  } while (0)

    // Status line
    APPEND_HEADER("HTTP/1.1 %d %s\r\n", res->status_code, res->status_message);

    // Check if we need chunked encoding (no Content-Length set)
    JSValue content_length = JS_GetPropertyStr(ctx, res->headers, "content-length");
    if (JS_IsUndefined(content_length)) {
      res->use_chunked = true;
    }
    JS_FreeValue(ctx, content_length);

    // Write custom headers
    JSPropertyEnum* props;
    uint32_t prop_count;
    if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, res->headers, JS_GPN_STRING_MASK) == 0) {
      for (uint32_t i = 0; i < prop_count; i++) {
        JSValue key = JS_AtomToString(ctx, props[i].atom);
        JSValue val = JS_GetProperty(ctx, res->headers, props[i].atom);

        const char* key_str = JS_ToCString(ctx, key);
        const char* val_str = JS_ToCString(ctx, val);

        if (key_str && val_str) {
          // Capitalize header name (first letter + after hyphens)
          char header_name[256];
          size_t j = 0;
          bool capitalize = true;
          while (key_str[j] && j < sizeof(header_name) - 1) {
            if (capitalize) {
              header_name[j] = toupper((unsigned char)key_str[j]);
              capitalize = false;
            } else {
              header_name[j] = key_str[j];
            }
            if (key_str[j] == '-')
              capitalize = true;
            j++;
          }
          header_name[j] = '\0';

          APPEND_HEADER("%s: %s\r\n", header_name, val_str);
        }

        if (key_str)
          JS_FreeCString(ctx, key_str);
        if (val_str)
          JS_FreeCString(ctx, val_str);
        JS_FreeValue(ctx, key);
        JS_FreeValue(ctx, val);
      }
      js_free(ctx, props);
    }

    // Add chunked encoding header if needed
    if (res->use_chunked) {
      APPEND_HEADER("%s", "Transfer-Encoding: chunked\r\n");
    }

    // Add Server header and finalize
    char* server_header = jsrt_generate_user_agent(ctx);
    APPEND_HEADER("Server: %s\r\n\r\n", server_header);
    free(server_header);

#undef APPEND_HEADER

    // Write headers to socket
    if (!JS_IsUndefined(res->socket)) {
      JSValue write_method = JS_GetPropertyStr(ctx, res->socket, "write");
      if (JS_IsFunction(ctx, write_method)) {
        JSValue header_data = JS_NewStringLen(ctx, header_buffer, buffer_size);
        JS_Call(ctx, write_method, res->socket, 1, &header_data);
        JS_FreeValue(ctx, header_data);
      }
      JS_FreeValue(ctx, write_method);
    }

    free(header_buffer);
    res->headers_sent = true;
  }

  // Write body data
  bool can_write_more = true;  // Phase 4.2: Track back-pressure
  size_t bytes_written = 0;

  if (argc > 0 && !JS_IsNull(argv[0]) && !JS_IsUndefined(argv[0])) {
    // Node.js semantics: res.write(null) and res.write(undefined) are no-ops.
    // Without this check, JS_ToCString would convert them to the string
    // "null"/"undefined" and append it to the response body.
    // Unified extraction for string / TypedArray / DataView / ArrayBuffer /
    // SharedArrayBuffer (jsrt_to_bytes applies byteOffset and never leaves a
    // residual TypeError in ctx on class mismatch).
    jsrt_bytes_t body_bytes;
    if (jsrt_to_bytes(ctx, &body_bytes, argv[0]) != 0 || body_bytes.start == NULL) {
      return JS_EXCEPTION;
    }
    const char* data = (const char*)body_bytes.start;
    size_t data_len = body_bytes.length;
    bool need_free = (body_bytes.tag == JSRT_BYTES_TAG_STRING);

    if (data && !JS_IsUndefined(res->socket)) {
      bytes_written = data_len;

      // Phase 4.2: Check if corked - if so, buffer and return
      if (res->stream && res->stream->writable_corked > 0) {
        JSValue chunk_value = JS_NewArrayBufferCopy(ctx, (const uint8_t*)data, data_len);
        if (JS_IsException(chunk_value)) {
          if (need_free) JS_FreeCString(ctx, data);
          return JS_EXCEPTION;
        }
        if (http_response_buffer_chunk(ctx, res->stream, chunk_value) < 0) {
          if (need_free) JS_FreeCString(ctx, data);
          return JS_ThrowOutOfMemory(ctx);
        }
        if (need_free) JS_FreeCString(ctx, data);
        return JS_NewBool(ctx, true);
      }

      http_response_write_to_socket(res, data, data_len);
      if (need_free) JS_FreeCString(ctx, data);

      // Phase 4.2: Check for back-pressure
      http_response_update_backpressure(res, bytes_written, &can_write_more);
    } else {
      if (need_free && data) JS_FreeCString(ctx, data);
    }
  }

  // Phase 4.2: Return false if back-pressure detected, true otherwise
  return JS_NewBool(ctx, can_write_more);
}

// Response end method
JSValue js_http_response_end(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Check if already finished
  if (res->finished) {
    return JS_ThrowTypeError(ctx, "Response already ended");
  }

  if (res->stream && res->stream->destroyed) {
    return JS_ThrowTypeError(ctx, "Response has been destroyed");
  }

  if (argc > 0) {
    // Write final data
    js_http_response_write(ctx, this_val, argc, argv);
  }

  // Ensure headers are sent even for empty response
  if (!res->headers_sent) {
    js_http_response_write(ctx, this_val, 0, NULL);
  }

  if (res->stream) {
    res->stream->writable_corked = 0;
    http_response_flush_buffer(res);
  }

  // Send chunked terminator if using chunked encoding
  if (res->use_chunked && !JS_IsUndefined(res->socket)) {
    JSValue write_method = JS_GetPropertyStr(ctx, res->socket, "write");
    if (JS_IsFunction(ctx, write_method)) {
      JSValue terminator = JS_NewString(ctx, "0\r\n\r\n");
      JS_Call(ctx, write_method, res->socket, 1, &terminator);
      JS_FreeValue(ctx, terminator);
    }
    JS_FreeValue(ctx, write_method);
  }

  // Mark as finished
  res->finished = true;

  // Phase 4.2: Update Writable stream state
  if (res->stream) {
    res->stream->writable = false;
    res->stream->writable_ended = true;
    res->stream->writable_finished = true;
  }

  // Emit 'finish' event
  JSValue emit = JS_GetPropertyStr(ctx, this_val, "emit");
  if (JS_IsFunction(ctx, emit)) {
    JSValue event_name = JS_NewString(ctx, "finish");
    JSValue result = JS_Call(ctx, emit, this_val, 1, &event_name);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, event_name);
  }
  JS_FreeValue(ctx, emit);

  // Close or keep-alive based on Connection header
  // For now, always close (keep-alive will be enhanced in connection management)
  if (!JS_IsUndefined(res->socket)) {
    JSValue socket_val = JS_DupValue(ctx, res->socket);

    JSValue end_method = JS_GetPropertyStr(ctx, socket_val, "end");
    if (JS_IsFunction(ctx, end_method)) {
      JSRT_Debug_Truncated("[debug] server calling socket.end\n");
      JSValue result = JS_Call(ctx, end_method, socket_val, 0, NULL);
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, end_method);

    JSValue unref_method = JS_GetPropertyStr(ctx, socket_val, "unref");
    if (JS_IsFunction(ctx, unref_method)) {
      JSRT_Debug_Truncated("[debug] server calling socket.unref\n");
      JSValue result = JS_Call(ctx, unref_method, socket_val, 0, NULL);
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, unref_method);

    res->socket = JS_UNDEFINED;
    JS_FreeValue(ctx, socket_val);
  }

  return JS_UNDEFINED;
}

// Response setHeader method
JSValue js_http_response_set_header(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || res->headers_sent) {
    return JS_ThrowTypeError(ctx, "Headers already sent");
  }

  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "setHeader requires name and value");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  const char* value = JS_ToCString(ctx, argv[1]);

  if (name && value) {
    // Store header with lowercase key for case-insensitive access
    char* lower_name = malloc(strlen(name) + 1);
    if (lower_name) {
      for (size_t i = 0; name[i]; i++) {
        lower_name[i] = tolower((unsigned char)name[i]);
      }
      lower_name[strlen(name)] = '\0';
      JS_SetPropertyStr(ctx, res->headers, lower_name, JS_NewString(ctx, value));
      free(lower_name);
    }
  }

  if (name)
    JS_FreeCString(ctx, name);
  if (value)
    JS_FreeCString(ctx, value);

  return JS_UNDEFINED;
}

// Response getHeader method
JSValue js_http_response_get_header(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "getHeader requires name");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_UNDEFINED;
  }

  // Convert to lowercase for case-insensitive lookup
  char* lower_name = malloc(strlen(name) + 1);
  JSValue result = JS_UNDEFINED;

  if (lower_name) {
    for (size_t i = 0; name[i]; i++) {
      lower_name[i] = tolower((unsigned char)name[i]);
    }
    lower_name[strlen(name)] = '\0';

    result = JS_GetPropertyStr(ctx, res->headers, lower_name);
    free(lower_name);
  }

  JS_FreeCString(ctx, name);
  return result;
}

// Response removeHeader method
JSValue js_http_response_remove_header(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || res->headers_sent) {
    return JS_ThrowTypeError(ctx, "Headers already sent");
  }

  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "removeHeader requires name");
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_UNDEFINED;
  }

  // Convert to lowercase for case-insensitive removal
  char* lower_name = malloc(strlen(name) + 1);
  if (lower_name) {
    for (size_t i = 0; name[i]; i++) {
      lower_name[i] = tolower((unsigned char)name[i]);
    }
    lower_name[strlen(name)] = '\0';

    JSAtom atom = JS_NewAtom(ctx, lower_name);
    JS_DeleteProperty(ctx, res->headers, atom, 0);
    JS_FreeAtom(ctx, atom);
    free(lower_name);
  }

  JS_FreeCString(ctx, name);
  return JS_UNDEFINED;
}

// Response getHeaders method
JSValue js_http_response_get_headers(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Return a copy of the headers object
  return JS_DupValue(ctx, res->headers);
}

// Response hasHeader method
JSValue js_http_response_has_header(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_FALSE;
  }

  if (argc < 1) {
    return JS_FALSE;
  }

  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) {
    return JS_FALSE;
  }

  // Convert to lowercase for case-insensitive lookup
  char* lower_name = malloc(strlen(name) + 1);
  JSValue result = JS_FALSE;
  if (lower_name) {
    for (size_t i = 0; name[i]; i++) {
      lower_name[i] = tolower((unsigned char)name[i]);
    }
    lower_name[strlen(name)] = '\0';

    JSAtom atom = JS_NewAtom(ctx, lower_name);
    JSValue val = JS_GetProperty(ctx, res->headers, atom);
    if (!JS_IsUndefined(val)) {
      result = JS_TRUE;
    }
    JS_FreeValue(ctx, val);
    JS_FreeAtom(ctx, atom);
    free(lower_name);
  }

  JS_FreeCString(ctx, name);
  return result;
}

// Response writeContinue method - sends 100 Continue
JSValue js_http_response_write_continue(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Send 100 Continue status line
  const char* continue_response = "HTTP/1.1 100 Continue\r\n\r\n";

  if (!JS_IsUndefined(res->socket)) {
    JSValue write_method = JS_GetPropertyStr(ctx, res->socket, "write");
    if (JS_IsFunction(ctx, write_method)) {
      JSValue data = JS_NewString(ctx, continue_response);
      JS_Call(ctx, write_method, res->socket, 1, &data);
      JS_FreeValue(ctx, data);
    }
    JS_FreeValue(ctx, write_method);
  }

  return JS_UNDEFINED;
}

// Response writeProcessing method - sends 102 Processing (Phase 5.4.4)
JSValue js_http_response_write_processing(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Send 102 Processing status line
  const char* processing_response = "HTTP/1.1 102 Processing\r\n\r\n";

  if (!JS_IsUndefined(res->socket)) {
    JSValue write_method = JS_GetPropertyStr(ctx, res->socket, "write");
    if (JS_IsFunction(ctx, write_method)) {
      JSValue data = JS_NewString(ctx, processing_response);
      JS_Call(ctx, write_method, res->socket, 1, &data);
      JS_FreeValue(ctx, data);
    }
    JS_FreeValue(ctx, write_method);
  }

  return JS_UNDEFINED;
}

// Phase 5.4.5: Generic method for sending informational (1xx) responses
JSValue js_http_response_write_early_hints(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // writeEarlyHints sends 103 Early Hints with Link headers
  // Expects an object with headers (specifically Link headers for resource hints)
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return JS_ThrowTypeError(ctx, "writeEarlyHints requires headers object");
  }

  if (JS_IsUndefined(res->socket)) {
    return JS_UNDEFINED;
  }

  // Build 103 response with headers
  char response_buffer[4096];
  int offset = snprintf(response_buffer, sizeof(response_buffer), "HTTP/1.1 103 Early Hints\r\n");

  // Add headers from the provided object
  JSPropertyEnum* props;
  uint32_t prop_count;
  if (JS_GetOwnPropertyNames(ctx, &props, &prop_count, argv[0], JS_GPN_STRING_MASK) == 0) {
    for (uint32_t i = 0; i < prop_count && offset < (int)sizeof(response_buffer) - 100; i++) {
      JSValue key = JS_AtomToString(ctx, props[i].atom);
      JSValue val = JS_GetProperty(ctx, argv[0], props[i].atom);

      const char* key_str = JS_ToCString(ctx, key);
      const char* val_str = JS_ToCString(ctx, val);

      if (key_str && val_str) {
        offset += snprintf(response_buffer + offset, sizeof(response_buffer) - offset, "%s: %s\r\n", key_str, val_str);
      }

      if (key_str)
        JS_FreeCString(ctx, key_str);
      if (val_str)
        JS_FreeCString(ctx, val_str);
      JS_FreeValue(ctx, key);
      JS_FreeValue(ctx, val);
    }
    js_free(ctx, props);
  }

  // Add final CRLF
  snprintf(response_buffer + offset, sizeof(response_buffer) - offset, "\r\n");

  // Send to socket
  JSValue write_method = JS_GetPropertyStr(ctx, res->socket, "write");
  if (JS_IsFunction(ctx, write_method)) {
    JSValue data = JS_NewString(ctx, response_buffer);
    JS_Call(ctx, write_method, res->socket, 1, &data);
    JS_FreeValue(ctx, data);
  }
  JS_FreeValue(ctx, write_method);

  return JS_UNDEFINED;
}

// ServerResponse constructor
// Initialize an existing object as a ServerResponse. Shared by the native
// constructor (new ServerResponse()) and the JS wrapper (ServerResponse.call(this)
// ES5-inheritance pattern used by light-my-request / undici).
static JSValue js_http_response_init_on(JSContext* ctx, JSValueConst obj) {
  // Already initialized -> no-op (avoid double-init leaking Opaque).
  if (JS_GetOpaque(obj, js_http_response_class_id) != NULL) return JS_DupValue(ctx, obj);

  JSHttpResponse* res = calloc(1, sizeof(JSHttpResponse));
  if (!res) {
    JS_FreeValue(ctx, obj);
    return JS_ThrowOutOfMemory(ctx);
  }

  res->ctx = ctx;
  res->response_obj = JS_DupValue(ctx, obj);
  res->headers_sent = false;
  res->finished = false;
  res->status_code = 0;
  res->use_chunked = false;
  res->headers = JS_NewObject(ctx);
  res->socket = JS_UNDEFINED;

  // Phase 4.2: Initialize Writable stream data
  res->stream = calloc(1, sizeof(JSStreamData));
  if (!res->stream) {
    JS_FreeValue(ctx, obj);
    JS_FreeValue(ctx, res->headers);
    free(res);
    return JS_ThrowOutOfMemory(ctx);
  }

  // Initialize Writable stream state
  res->stream->writable = true;
  res->stream->writable_ended = false;
  res->stream->writable_finished = false;
  res->stream->writable_corked = 0;
  res->stream->need_drain = false;
  res->stream->destroyed = false;
  res->stream->errored = false;
  res->stream->error_value = JS_UNDEFINED;
  res->stream->options.highWaterMark = 16384;  // 16KB default

  // Initialize write callbacks array
  res->stream->write_callback_capacity = 4;
  res->stream->write_callbacks = malloc(sizeof(WriteCallback) * res->stream->write_callback_capacity);
  if (!res->stream->write_callbacks) {
    free(res->stream);
    JS_FreeValue(ctx, obj);
    JS_FreeValue(ctx, res->headers);
    free(res);
    return JS_ThrowOutOfMemory(ctx);
  }
  res->stream->write_callback_count = 0;

  JS_SetOpaque(obj, res);

  // Also stash the state pointer as a hidden property so legacy-inheritance mock
  // objects (plain JS objects with a different class_id) can retrieve it via
  // js_get_response(). Native ServerResponse objects still use the Opaque slot.
  JSAtom atom = JS_NewAtom(ctx, "__jsrtResPtr");
  if (atom != JS_ATOM_NULL) {
    JS_SetProperty(ctx, obj, atom, jsrt_ptr_to_js(ctx, res));
    JS_FreeAtom(ctx, atom);
  }

  // Add response methods
  JS_SetPropertyStr(ctx, obj, "writeHead", JS_NewCFunction(ctx, js_http_response_write_head, "writeHead", 3));
  JS_SetPropertyStr(ctx, obj, "write", JS_NewCFunction(ctx, js_http_response_write, "write", 1));
  JS_SetPropertyStr(ctx, obj, "end", JS_NewCFunction(ctx, js_http_response_end, "end", 1));
  JS_SetPropertyStr(ctx, obj, "setHeader", JS_NewCFunction(ctx, js_http_response_set_header, "setHeader", 2));
  JS_SetPropertyStr(ctx, obj, "getHeader", JS_NewCFunction(ctx, js_http_response_get_header, "getHeader", 1));
  JS_SetPropertyStr(ctx, obj, "hasHeader", JS_NewCFunction(ctx, js_http_response_has_header, "hasHeader", 1));
  JS_SetPropertyStr(ctx, obj, "removeHeader", JS_NewCFunction(ctx, js_http_response_remove_header, "removeHeader", 1));
  JS_SetPropertyStr(ctx, obj, "getHeaders", JS_NewCFunction(ctx, js_http_response_get_headers, "getHeaders", 0));
  JS_SetPropertyStr(ctx, obj, "writeContinue",
                    JS_NewCFunction(ctx, js_http_response_write_continue, "writeContinue", 0));

  // Phase 5.4: Add informational response methods
  JS_SetPropertyStr(ctx, obj, "writeProcessing",
                    JS_NewCFunction(ctx, js_http_response_write_processing, "writeProcessing", 0));
  JS_SetPropertyStr(ctx, obj, "writeEarlyHints",
                    JS_NewCFunction(ctx, js_http_response_write_early_hints, "writeEarlyHints", 1));

  // Phase 4.2: Add Writable stream methods
  JS_SetPropertyStr(ctx, obj, "cork", JS_NewCFunction(ctx, js_http_response_cork, "cork", 0));
  JS_SetPropertyStr(ctx, obj, "uncork", JS_NewCFunction(ctx, js_http_response_uncork, "uncork", 0));
  JS_SetPropertyStr(ctx, obj, "destroy", JS_NewCFunction(ctx, js_http_response_destroy, "destroy", 1));
  JS_SetPropertyStr(ctx, obj, "assignSocket", JS_NewCFunction(ctx, js_http_response_assign_socket, "assignSocket", 1));
  JSAtom socket_atom = JS_NewAtom(ctx, "socket");
  JS_DefinePropertyGetSet(ctx, obj, socket_atom,
                          JS_NewCFunction(ctx, js_http_response_get_socket, "get socket", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, socket_atom);
  JSAtom conn_atom = JS_NewAtom(ctx, "connection");
  JS_DefinePropertyGetSet(ctx, obj, conn_atom,
                          JS_NewCFunction(ctx, js_http_response_get_socket, "get connection", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, conn_atom);

  // Add properties
  JS_SetPropertyStr(ctx, obj, "statusCode", JS_NewInt32(ctx, 200));
  JS_SetPropertyStr(ctx, obj, "statusMessage", JS_NewString(ctx, "OK"));

  // headersSent as dynamic getter
  JSAtom headers_sent_atom = JS_NewAtom(ctx, "headersSent");
  JS_DefinePropertyGetSet(ctx, obj, headers_sent_atom,
                          JS_NewCFunction(ctx, js_http_response_headers_sent, "get headersSent", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, headers_sent_atom);

  // Phase 4.4: Add Writable stream property getters
  JSAtom writable_atom = JS_NewAtom(ctx, "writable");
  JS_DefinePropertyGetSet(ctx, obj, writable_atom, JS_NewCFunction(ctx, js_http_response_writable, "get writable", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_atom);

  JSAtom writable_ended_atom = JS_NewAtom(ctx, "writableEnded");
  JS_DefinePropertyGetSet(ctx, obj, writable_ended_atom,
                          JS_NewCFunction(ctx, js_http_response_writable_ended, "get writableEnded", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_ended_atom);

  JSAtom writable_finished_atom = JS_NewAtom(ctx, "writableFinished");
  JS_DefinePropertyGetSet(ctx, obj, writable_finished_atom,
                          JS_NewCFunction(ctx, js_http_response_writable_finished, "get writableFinished", 0),
                          JS_UNDEFINED, JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_finished_atom);

  JSAtom writable_hwm_atom = JS_NewAtom(ctx, "writableHighWaterMark");
  JS_DefinePropertyGetSet(
      ctx, obj, writable_hwm_atom,
      JS_NewCFunction(ctx, js_http_response_writable_high_water_mark, "get writableHighWaterMark", 0), JS_UNDEFINED,
      JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, writable_hwm_atom);

  JSAtom destroyed_atom = JS_NewAtom(ctx, "destroyed");
  JS_DefinePropertyGetSet(ctx, obj, destroyed_atom,
                          JS_NewCFunction(ctx, js_http_response_destroyed, "get destroyed", 0), JS_UNDEFINED,
                          JS_PROP_CONFIGURABLE);
  JS_FreeAtom(ctx, destroyed_atom);

  setup_event_emitter_inheritance(ctx, obj);

  return obj;
}

// Native constructor: create a fresh ServerResponse object then initialize it.
JSValue js_http_response_constructor(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  JSValue obj = JS_NewObjectClass(ctx, js_http_response_class_id);
  if (JS_IsException(obj)) return obj;
  JSValue r = js_http_response_init_on(ctx, obj);
  if (JS_IsException(r)) { JS_FreeValue(ctx, obj); return r; }
  JS_FreeValue(ctx, r);  // init_on returns a dup of obj
  return obj;
}

// Generic init exposed to the JS wrapper: initializes the given `this` object.
// This is what makes `ServerResponse.call(thisObj)` work like Node's legacy
// callable constructor (light-my-request / undici mock response pattern).
JSValue js_http_response_init_generic(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (!JS_IsObject(this_val)) {
    return JS_ThrowTypeError(ctx, "ServerResponse init requires an object as this");
  }
  return js_http_response_init_on(ctx, this_val);
}

// ServerResponse finalizer
void js_http_response_finalizer(JSRuntime* rt, JSValue val) {
  JSHttpResponse* res = JS_GetOpaque(val, js_http_response_class_id);
  if (res) {
    free(res->status_message);
    JS_FreeValueRT(rt, res->headers);
    JS_FreeValueRT(rt, res->socket);

    // Phase 4.2: Clean up Writable stream data
    if (res->stream) {
      if (res->stream->write_callbacks) {
        // Free any pending callbacks
        for (size_t i = 0; i < res->stream->write_callback_count; i++) {
          JS_FreeValueRT(rt, res->stream->write_callbacks[i].callback);
        }
        free(res->stream->write_callbacks);
      }
      if (!JS_IsUndefined(res->stream->error_value)) {
        JS_FreeValueRT(rt, res->stream->error_value);
      }
      free(res->stream);
    }

    free(res);
  }
}

// ============================================================================
// Phase 4.2: Writable Stream Implementation
// ============================================================================

// cork() - Buffer writes
JSValue js_http_response_cork(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Increment cork count (can be nested)
  res->stream->writable_corked++;

  return JS_UNDEFINED;
}

// uncork() - Flush buffered writes
JSValue js_http_response_uncork(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  // Decrement cork count
  if (res->stream->writable_corked > 0) {
    res->stream->writable_corked--;
  }

  if (res->stream->writable_corked == 0) {
    http_response_flush_buffer(res);
  }

  // If fully uncorked and we need drain, emit it
  if (res->stream->writable_corked == 0 && res->stream->need_drain) {
    res->stream->need_drain = false;

    // Emit 'drain' event
    JSValue emit = JS_GetPropertyStr(ctx, this_val, "emit");
    if (JS_IsFunction(ctx, emit)) {
      JSValue event_name = JS_NewString(ctx, "drain");
      JSValue result = JS_Call(ctx, emit, this_val, 1, &event_name);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, event_name);
    }
    JS_FreeValue(ctx, emit);
  }

  return JS_UNDEFINED;
}

// Property getters for Writable stream properties
JSValue js_http_response_writable(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_FALSE;
  }
  bool writable = res->stream->writable && !res->stream->destroyed;
  return JS_NewBool(ctx, writable);
}

JSValue js_http_response_writable_ended(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, res->stream->writable_ended);
}

JSValue js_http_response_writable_finished(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, res->stream->writable_finished);
}

JSValue js_http_response_writable_high_water_mark(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_NewInt32(ctx, 0);
  }
  return JS_NewInt32(ctx, res->stream->options.highWaterMark);
}

JSValue js_http_response_destroyed(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, res->stream->destroyed);
}

// Getter for headersSent property (dynamic)
static JSValue js_http_response_headers_sent(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, res->headers_sent);
}

JSValue js_http_response_destroy(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSHttpResponse* res = js_get_response(ctx, this_val);
  if (!res || !res->stream) {
    return JS_ThrowTypeError(ctx, "Invalid response object");
  }

  if (res->stream->destroyed) {
    return JS_UNDEFINED;
  }

  JSValue error = JS_UNDEFINED;
  if (argc > 0 && !JS_IsUndefined(argv[0])) {
    error = JS_DupValue(ctx, argv[0]);
    if (!JS_IsUndefined(res->stream->error_value)) {
      JS_FreeValue(ctx, res->stream->error_value);
    }
    res->stream->errored = true;
    res->stream->error_value = JS_DupValue(ctx, argv[0]);

    // Emit error event
    JSValue emit_error = JS_GetPropertyStr(ctx, this_val, "emit");
    if (JS_IsFunction(ctx, emit_error)) {
      JSValue args[2] = {JS_NewString(ctx, "error"), JS_DupValue(ctx, argv[0])};
      JSValue result = JS_Call(ctx, emit_error, this_val, 2, args);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, args[0]);
      JS_FreeValue(ctx, args[1]);
    }
    JS_FreeValue(ctx, emit_error);
  }

  res->stream->destroyed = true;
  res->stream->writable = false;
  res->stream->writable_ended = true;
  res->stream->writable_finished = true;
  res->finished = true;

  // Resolve any pending write callbacks
  http_response_process_write_callbacks(ctx, res, error);

  if (!JS_IsUndefined(error)) {
    JS_FreeValue(ctx, error);
    error = JS_UNDEFINED;
  }

  if (!JS_IsUndefined(res->socket)) {
    JSValue destroy_method = JS_GetPropertyStr(ctx, res->socket, "destroy");
    if (JS_IsFunction(ctx, destroy_method)) {
      JSValue result = JS_Call(ctx, destroy_method, res->socket, 0, NULL);
      JS_FreeValue(ctx, result);
    }
    JS_FreeValue(ctx, destroy_method);
  }

  JSValue emit_close = JS_GetPropertyStr(ctx, this_val, "emit");
  if (JS_IsFunction(ctx, emit_close)) {
    JSValue args[1] = {JS_NewString(ctx, "close")};
    JSValue result = JS_Call(ctx, emit_close, this_val, 1, args);
    JS_FreeValue(ctx, result);
    JS_FreeValue(ctx, args[0]);
  }
  JS_FreeValue(ctx, emit_close);

  return JS_UNDEFINED;
}
