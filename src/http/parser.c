#include "parser.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <ctype.h>
#include <zlib.h>
#include <brotli/decode.h>

static char* jsrt_strdup(const char* str) {
  if (!str)
    return NULL;
  size_t len = strlen(str);
  char* copy = malloc(len + 1);
  if (copy) {
    memcpy(copy, str, len + 1);
  }
  return copy;
}

static char* jsrt_strndup(const char* str, size_t n) {
  if (!str)
    return NULL;
  char* copy = malloc(n + 1);
  if (copy) {
    memcpy(copy, str, n);
    copy[n] = '\0';
  }
  return copy;
}

jsrt_buffer_t* jsrt_buffer_create(size_t initial_capacity) {
  jsrt_buffer_t* buffer = malloc(sizeof(jsrt_buffer_t));
  if (!buffer)
    return NULL;

  buffer->size = 0;
  buffer->capacity = initial_capacity > 0 ? initial_capacity : 4096;
  buffer->data = malloc(buffer->capacity);
  if (!buffer->data) {
    free(buffer);
    return NULL;
  }

  return buffer;
}

void jsrt_buffer_destroy(jsrt_buffer_t* buffer) {
  if (!buffer)
    return;
  free(buffer->data);
  free(buffer);
}

jsrt_http_error_t jsrt_buffer_append(jsrt_buffer_t* buffer, const char* data, size_t len) {
  if (!buffer || !data || len == 0)
    return JSRT_HTTP_OK;

  if (buffer->size + len > buffer->capacity) {
    size_t new_capacity = buffer->capacity * 2;
    while (new_capacity < buffer->size + len) {
      new_capacity *= 2;
    }

    char* new_data = realloc(buffer->data, new_capacity);
    if (!new_data)
      return JSRT_HTTP_ERROR_MEMORY;

    buffer->data = new_data;
    buffer->capacity = new_capacity;
  }

  memcpy(buffer->data + buffer->size, data, len);
  buffer->size += len;

  return JSRT_HTTP_OK;
}

jsrt_http_headers_t* jsrt_http_headers_create(void) {
  jsrt_http_headers_t* headers = malloc(sizeof(jsrt_http_headers_t));
  if (!headers)
    return NULL;

  headers->first = NULL;
  headers->last = NULL;
  headers->count = 0;

  return headers;
}

void jsrt_http_headers_destroy(jsrt_http_headers_t* headers) {
  if (!headers)
    return;

  jsrt_http_header_t* current = headers->first;
  while (current) {
    jsrt_http_header_t* next = current->next;
    free(current->name);
    free(current->value);
    free(current);
    current = next;
  }

  free(headers);
}

void jsrt_http_headers_add(jsrt_http_headers_t* headers, const char* name, const char* value) {
  if (!headers || !name || !value)
    return;

  jsrt_http_header_t* header = malloc(sizeof(jsrt_http_header_t));
  if (!header)
    return;

  header->name = jsrt_strdup(name);
  header->value = jsrt_strdup(value);
  header->next = NULL;

  if (!header->name || !header->value) {
    free(header->name);
    free(header->value);
    free(header);
    return;
  }

  if (!headers->first) {
    headers->first = headers->last = header;
  } else {
    headers->last->next = header;
    headers->last = header;
  }

  headers->count++;
}

const char* jsrt_http_headers_get(jsrt_http_headers_t* headers, const char* name) {
  if (!headers || !name)
    return NULL;

  jsrt_http_header_t* current = headers->first;
  while (current) {
    if (strcasecmp(current->name, name) == 0) {
      return current->value;
    }
    current = current->next;
  }

  return NULL;
}

jsrt_http_message_t* jsrt_http_message_create(void) {
  jsrt_http_message_t* message = malloc(sizeof(jsrt_http_message_t));
  if (!message)
    return NULL;

  memset(message, 0, sizeof(jsrt_http_message_t));

  message->headers.first = NULL;
  message->headers.last = NULL;
  message->headers.count = 0;

  message->body.data = NULL;
  message->body.size = 0;
  message->body.capacity = 0;

  return message;
}

void jsrt_http_message_destroy(jsrt_http_message_t* message) {
  if (!message)
    return;

  free(message->status_message);
  free(message->method);
  free(message->url);
  free(message->_current_header_field);
  free(message->_current_header_value);

  // Free headers manually
  jsrt_http_header_t* current = message->headers.first;
  while (current) {
    jsrt_http_header_t* next = current->next;
    free(current->name);
    free(current->value);
    free(current);
    current = next;
  }

  // Free body data directly
  free(message->body.data);

  free(message);
}

static int on_message_begin(llhttp_t* parser) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;

  if (jsrt_parser->current_message) {
    jsrt_http_message_destroy(jsrt_parser->current_message);
  }

  jsrt_parser->current_message = jsrt_http_message_create();
  return jsrt_parser->current_message ? 0 : -1;
}

static int on_url(llhttp_t* parser, const char* at, size_t length) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  free(message->url);
  message->url = jsrt_strndup(at, length);
  return message->url ? 0 : -1;
}

static int on_status(llhttp_t* parser, const char* at, size_t length) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  free(message->status_message);
  message->status_message = jsrt_strndup(at, length);
  return message->status_message ? 0 : -1;
}

static int on_header_field(llhttp_t* parser, const char* at, size_t length) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  if (message->_current_header_value) {
    jsrt_http_headers_add(&message->headers, message->_current_header_field, message->_current_header_value);
    free(message->_current_header_field);
    free(message->_current_header_value);
    message->_current_header_field = NULL;
    message->_current_header_value = NULL;
  }

  message->_current_header_field = jsrt_strndup(at, length);
  return message->_current_header_field ? 0 : -1;
}

static int on_header_value(llhttp_t* parser, const char* at, size_t length) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  message->_current_header_value = jsrt_strndup(at, length);
  return message->_current_header_value ? 0 : -1;
}

static int on_headers_complete(llhttp_t* parser) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  if (message->_current_header_field && message->_current_header_value) {
    jsrt_http_headers_add(&message->headers, message->_current_header_field, message->_current_header_value);
    free(message->_current_header_field);
    free(message->_current_header_value);
    message->_current_header_field = NULL;
    message->_current_header_value = NULL;
  }

  message->major_version = parser->http_major;
  message->minor_version = parser->http_minor;
  message->status_code = parser->status_code;

  if (parser->method != 0) {
    message->method = jsrt_strdup(llhttp_method_name(parser->method));
  }

  return 0;
}

static int on_body(llhttp_t* parser, const char* at, size_t length) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  if (!message->body.data) {
    message->body.data = malloc(4096);
    message->body.capacity = 4096;
    message->body.size = 0;
    if (!message->body.data)
      return -1;
  }

  if (jsrt_buffer_append(&message->body, at, length) != JSRT_HTTP_OK) {
    return -1;
  }

  return 0;
}

static int on_message_complete(llhttp_t* parser) {
  jsrt_http_parser_t* jsrt_parser = (jsrt_http_parser_t*)parser->data;
  jsrt_http_message_t* message = jsrt_parser->current_message;

  if (!message)
    return -1;

  message->complete = 1;
  return 0;
}

jsrt_http_parser_t* jsrt_http_parser_create(JSContext* ctx, jsrt_http_type_t type) {
  jsrt_http_parser_t* parser = malloc(sizeof(jsrt_http_parser_t));
  if (!parser)
    return NULL;

  parser->ctx = ctx;
  parser->current_message = NULL;
  parser->user_data = NULL;

  llhttp_type_t llhttp_type = type == JSRT_HTTP_REQUEST ? HTTP_REQUEST : HTTP_RESPONSE;
  llhttp_init(&parser->parser, llhttp_type, &parser->settings);
  parser->parser.data = parser;

  llhttp_settings_init(&parser->settings);
  parser->settings.on_message_begin = on_message_begin;
  parser->settings.on_url = on_url;
  parser->settings.on_status = on_status;
  parser->settings.on_header_field = on_header_field;
  parser->settings.on_header_value = on_header_value;
  parser->settings.on_headers_complete = on_headers_complete;
  parser->settings.on_body = on_body;
  parser->settings.on_message_complete = on_message_complete;

  return parser;
}

void jsrt_http_parser_destroy(jsrt_http_parser_t* parser) {
  if (!parser)
    return;

  if (parser->current_message) {
    jsrt_http_message_destroy(parser->current_message);
  }

  free(parser);
}

jsrt_http_error_t jsrt_http_parser_execute(jsrt_http_parser_t* parser, const char* data, size_t len) {
  if (!parser || !data)
    return JSRT_HTTP_ERROR_INVALID_DATA;

  llhttp_errno_t err = llhttp_execute(&parser->parser, data, len);

  if (err != HPE_OK) {
    if (parser->current_message) {
      parser->current_message->error = 1;
    }

    switch (err) {
      case HPE_PAUSED:
      case HPE_PAUSED_UPGRADE:
        return JSRT_HTTP_ERROR_INCOMPLETE;
      default:
        return JSRT_HTTP_ERROR_PROTOCOL;
    }
  }

  return JSRT_HTTP_OK;
}

// entries() method for plain headers objects created by jsrt_http_message_to_js.
// Returns an array of [key, value] pairs, matching the Headers.entries() API.
static JSValue headers_entries_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSPropertyEnum* tab;
  uint32_t len;
  if (JS_GetOwnPropertyNames(ctx, &tab, &len, this_val, JS_GPN_STRING_MASK) != 0) {
    return JS_NewArray(ctx);
  }

  JSValue arr = JS_NewArray(ctx);
  uint32_t idx = 0;
  for (uint32_t i = 0; i < len; i++) {
    JSValue key = JS_AtomToString(ctx, tab[i].atom);
    JSValue value = JS_GetProperty(ctx, this_val, tab[i].atom);
    // Skip function properties (entries/get/has/forEach etc.)
    if (JS_IsFunction(ctx, value)) {
      JS_FreeValue(ctx, key);
      JS_FreeValue(ctx, value);
      JS_FreeAtom(ctx, tab[i].atom);
      continue;
    }
    JSValue pair = JS_NewArray(ctx);
    JS_SetPropertyUint32(ctx, pair, 0, key);
    JS_SetPropertyUint32(ctx, pair, 1, value);
    JS_SetPropertyUint32(ctx, arr, idx++, pair);
    JS_FreeAtom(ctx, tab[i].atom);
  }
  js_free(ctx, tab);
  return arr;
}

// headers.get(name) — returns value or null
static JSValue headers_get_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_NULL;
  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) return JS_NULL;
  // Convert to lowercase for lookup
  size_t nlen = strlen(name);
  char* lower = malloc(nlen + 1);
  if (!lower) { JS_FreeCString(ctx, name); return JS_NULL; }
  for (size_t i = 0; i < nlen; i++) lower[i] = tolower(name[i]);
  lower[nlen] = '\0';
  JS_FreeCString(ctx, name);
  JSValue val = JS_GetPropertyStr(ctx, this_val, lower);
  free(lower);
  if (JS_IsUndefined(val)) return JS_NULL;
  return val;
}

// headers.has(name) — returns bool
static JSValue headers_has_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) return JS_FALSE;
  const char* name = JS_ToCString(ctx, argv[0]);
  if (!name) return JS_FALSE;
  size_t nlen = strlen(name);
  char* lower = malloc(nlen + 1);
  if (!lower) { JS_FreeCString(ctx, name); return JS_FALSE; }
  for (size_t i = 0; i < nlen; i++) lower[i] = tolower(name[i]);
  lower[nlen] = '\0';
  JS_FreeCString(ctx, name);
  JSValue val = JS_GetPropertyStr(ctx, this_val, lower);
  free(lower);
  int has = !JS_IsUndefined(val);
  JS_FreeValue(ctx, val);
  return JS_NewBool(ctx, has);
}

// headers.forEach(callback[, thisArg])
static JSValue headers_foreach_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1 || !JS_IsFunction(ctx, argv[0])) return JS_UNDEFINED;
  JSPropertyEnum* tab;
  uint32_t len;
  if (JS_GetOwnPropertyNames(ctx, &tab, &len, this_val, JS_GPN_STRING_MASK) != 0)
    return JS_UNDEFINED;
  JSValue thisArg = (argc >= 2) ? argv[1] : JS_UNDEFINED;
  for (uint32_t i = 0; i < len; i++) {
    JSValue key = JS_AtomToString(ctx, tab[i].atom);
    JSValue value = JS_GetProperty(ctx, this_val, tab[i].atom);
    if (!JS_IsFunction(ctx, value)) {
      JSValue args[3] = { value, key, this_val };
      JS_FreeValue(ctx, JS_Call(ctx, argv[0], thisArg, 3, args));
    }
    JS_FreeValue(ctx, key);
    JS_FreeValue(ctx, value);
    JS_FreeAtom(ctx, tab[i].atom);
  }
  js_free(ctx, tab);
  return JS_UNDEFINED;
}

// gzip/deflate decompression helper
static char* jsrt_inflate_data(const char* data, size_t data_len, size_t* out_len, int is_gzip) {
  z_stream strm;
  memset(&strm, 0, sizeof(strm));

  int windowBits = is_gzip ? (16 + MAX_WBITS) : MAX_WBITS;
  if (inflateInit2(&strm, windowBits) != Z_OK) {
    if (!is_gzip) {
      if (inflateInit2(&strm, -MAX_WBITS) != Z_OK) return NULL;
    } else {
      return NULL;
    }
  }

  size_t capacity = data_len * 4;
  if (capacity < 8192) capacity = 8192;
  char* output = malloc(capacity);
  if (!output) { inflateEnd(&strm); return NULL; }

  strm.next_in = (Bytef*)data;
  strm.avail_in = data_len;
  strm.next_out = (Bytef*)output;
  strm.avail_out = capacity;

  size_t total_out = 0;
  int result;
  do {
    result = inflate(&strm, Z_NO_FLUSH);
    if (result == Z_STREAM_END) break;
    if (result != Z_OK && result != Z_BUF_ERROR) {
      inflateEnd(&strm);
      free(output);
      return NULL;
    }
    total_out = capacity - strm.avail_out;
    if (strm.avail_out == 0) {
      capacity *= 2;
      char* new_output = realloc(output, capacity);
      if (!new_output) { inflateEnd(&strm); free(output); return NULL; }
      output = new_output;
      strm.next_out = (Bytef*)(output + total_out);
      strm.avail_out = capacity - total_out;
    }
  } while (result == Z_OK);

  total_out = capacity - strm.avail_out;
  inflateEnd(&strm);

  // Safety: if decompression produced 0 bytes, return failure to keep original body
  if (total_out == 0) {
    free(output);
    return NULL;
  }

  *out_len = total_out;
  return output;
}

// Brotli (br) decompression helper
static char* jsrt_brotli_decompress_data(const char* data, size_t data_len, size_t* out_len) {
  BrotliDecoderState* state = BrotliDecoderCreateInstance(NULL, NULL, NULL);
  if (!state) return NULL;

  size_t capacity = data_len * 4;
  if (capacity < 8192) capacity = 8192;
  char* output = malloc(capacity);
  if (!output) {
    BrotliDecoderDestroyInstance(state);
    return NULL;
  }

  const uint8_t* next_in = (const uint8_t*)data;
  size_t available_in = data_len;
  uint8_t* next_out = (uint8_t*)output;
  size_t available_out = capacity;
  size_t total_out = 0;

  BrotliDecoderResult result;
  do {
    result = BrotliDecoderDecompressStream(state, &available_in, &next_in,
                                           &available_out, &next_out, &total_out);
    if (result == BROTLI_DECODER_RESULT_SUCCESS) break;
    if (result == BROTLI_DECODER_RESULT_ERROR) {
      BrotliDecoderDestroyInstance(state);
      free(output);
      return NULL;
    }
    // NEEDS_MORE_OUTPUT: grow buffer
    if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_OUTPUT) {
      size_t written = capacity - available_out;
      capacity *= 2;
      char* new_output = realloc(output, capacity);
      if (!new_output) {
        BrotliDecoderDestroyInstance(state);
        free(output);
        return NULL;
      }
      output = new_output;
      next_out = (uint8_t*)(output + written);
      available_out = capacity - written;
    }
    // NEEDS_MORE_INPUT with no input left is an error (incomplete stream)
    if (result == BROTLI_DECODER_RESULT_NEEDS_MORE_INPUT && available_in == 0) {
      BrotliDecoderDestroyInstance(state);
      free(output);
      return NULL;
    }
  } while (result != BROTLI_DECODER_RESULT_SUCCESS);

  BrotliDecoderDestroyInstance(state);

  if (total_out == 0) {
    free(output);
    return NULL;
  }

  *out_len = total_out;
  return output;
}

/* Public decompression API used by the HTTP/2 client (which does not route
 * through the llhttp response builder). */
uint8_t* jsrt_http_decompress_body(const uint8_t* data, size_t len,
                                   const char* encoding, size_t* out_len) {
  if (!encoding || len == 0) { *out_len = 0; return NULL; }
  size_t out = 0;
  char* result = NULL;
  if (strcasecmp(encoding, "gzip") == 0) {
    result = jsrt_inflate_data((const char*)data, len, &out, 1);
  } else if (strcasecmp(encoding, "deflate") == 0) {
    result = jsrt_inflate_data((const char*)data, len, &out, 0);
  } else if (strcasecmp(encoding, "br") == 0) {
    result = jsrt_brotli_decompress_data((const char*)data, len, &out);
  }
  if (!result) { *out_len = 0; return NULL; }
  *out_len = out;
  return (uint8_t*)result;
}

static JSValue response_text_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Check bodyUsed
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  if (JS_ToBool(ctx, used)) {
    JS_FreeValue(ctx, used);
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (!JS_IsException(promise)) {
      JSValue error = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Body already used"));
      JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
      JS_FreeValue(ctx, error);
      JS_FreeValue(ctx, resolving_funcs[0]);
      JS_FreeValue(ctx, resolving_funcs[1]);
    }
    return promise;
  }
  JS_FreeValue(ctx, used);

  JSValue body = JS_GetPropertyStr(ctx, this_val, "_body");
  if (!JS_IsString(body)) {
    JS_FreeValue(ctx, body);
    // Lazy construction: _body is undefined, build the string from
    // _body_buffer on demand instead of keeping a permanent second copy.
    JSValue body_buf = JS_GetPropertyStr(ctx, this_val, "_body_buffer");
    size_t buf_size = 0;
    uint8_t* buf_data = JS_GetArrayBuffer(ctx, &buf_size, body_buf);
    if (buf_data && buf_size > 0) {
      body = JS_NewStringLen(ctx, (const char*)buf_data, buf_size);
    } else {
      body = JS_NewString(ctx, "");
    }
    JS_FreeValue(ctx, body_buf);
  }

  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (JS_IsException(promise)) {
    JS_FreeValue(ctx, body);
    return promise;
  }

  JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &body);
  JS_FreeValue(ctx, body);
  JS_FreeValue(ctx, resolving_funcs[0]);
  JS_FreeValue(ctx, resolving_funcs[1]);

  JS_SetPropertyStr(ctx, this_val, "_bodyUsed", JS_TRUE);
  return promise;
}

static JSValue response_json_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Check bodyUsed
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  if (JS_ToBool(ctx, used)) {
    JS_FreeValue(ctx, used);
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (!JS_IsException(promise)) {
      JSValue error = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Body already used"));
      JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
      JS_FreeValue(ctx, error);
      JS_FreeValue(ctx, resolving_funcs[0]);
      JS_FreeValue(ctx, resolving_funcs[1]);
    }
    return promise;
  }
  JS_FreeValue(ctx, used);

  JSValue body = JS_GetPropertyStr(ctx, this_val, "_body");
  if (!JS_IsString(body)) {
    JS_FreeValue(ctx, body);
    // Lazy construction: _body is undefined, build the string from
    // _body_buffer on demand instead of keeping a permanent second copy.
    JSValue body_buf = JS_GetPropertyStr(ctx, this_val, "_body_buffer");
    size_t buf_size = 0;
    uint8_t* buf_data = JS_GetArrayBuffer(ctx, &buf_size, body_buf);
    if (buf_data && buf_size > 0) {
      body = JS_NewStringLen(ctx, (const char*)buf_data, buf_size);
    } else {
      body = JS_NewString(ctx, "");
    }
    JS_FreeValue(ctx, body_buf);
  }

  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (JS_IsException(promise)) {
    JS_FreeValue(ctx, body);
    return promise;
  }

  if (JS_IsString(body)) {
    size_t json_len;
    const char* json_str = JS_ToCStringLen(ctx, &json_len, body);
    if (json_str) {
      JSValue parsed = JS_ParseJSON(ctx, json_str, json_len, "<response>");
      if (JS_IsException(parsed)) {
        JSValue error = JS_NewError(ctx);
        JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Invalid JSON"));
        JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
        JS_FreeValue(ctx, error);
        JS_FreeValue(ctx, parsed);
      } else {
        JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &parsed);
        JS_FreeValue(ctx, parsed);
      }
      JS_FreeCString(ctx, json_str);
    } else {
      JSValue error = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Failed to read response body"));
      JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
      JS_FreeValue(ctx, error);
    }
  } else {
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "No response body"));
    JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
    JS_FreeValue(ctx, error);
  }

  JS_FreeValue(ctx, body);
  JS_FreeValue(ctx, resolving_funcs[0]);
  JS_FreeValue(ctx, resolving_funcs[1]);

  // Lock body
  JS_SetPropertyStr(ctx, this_val, "_bodyUsed", JS_TRUE);

  return promise;
}

// Real arrayBuffer() method that returns a proper ArrayBuffer
static JSValue response_arraybuffer_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Check bodyUsed
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  if (JS_ToBool(ctx, used)) {
    JS_FreeValue(ctx, used);
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (!JS_IsException(promise)) {
      JSValue error = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Body already used"));
      JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
      JS_FreeValue(ctx, error);
      JS_FreeValue(ctx, resolving_funcs[0]);
      JS_FreeValue(ctx, resolving_funcs[1]);
    }
    return promise;
  }
  JS_FreeValue(ctx, used);

  JSValue body_buf = JS_GetPropertyStr(ctx, this_val, "_body_buffer");
  if (JS_IsException(body_buf) || JS_IsNull(body_buf) || JS_IsUndefined(body_buf)) {
    JS_FreeValue(ctx, body_buf);
    body_buf = JS_NewArrayBuffer(ctx, NULL, 0, NULL, NULL, 0);
  }

  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (JS_IsException(promise)) {
    JS_FreeValue(ctx, body_buf);
    return promise;
  }

  JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &body_buf);
  JS_FreeValue(ctx, body_buf);
  JS_FreeValue(ctx, resolving_funcs[0]);
  JS_FreeValue(ctx, resolving_funcs[1]);

  JS_SetPropertyStr(ctx, this_val, "_bodyUsed", JS_TRUE);
  return promise;
}

// blob() method that returns { size, type, arrayBuffer(), text() }
static JSValue blob_arraybuffer_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue buf = JS_GetPropertyStr(ctx, this_val, "_buffer");
  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (!JS_IsException(promise)) {
    JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &buf);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);
  }
  JS_FreeValue(ctx, buf);
  return promise;
}

static JSValue response_blob_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Check bodyUsed
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  if (JS_ToBool(ctx, used)) {
    JS_FreeValue(ctx, used);
    JSValue resolving_funcs[2];
    JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
    if (!JS_IsException(promise)) {
      JSValue error = JS_NewError(ctx);
      JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "Body already used"));
      JS_Call(ctx, resolving_funcs[1], JS_UNDEFINED, 1, &error);
      JS_FreeValue(ctx, error);
      JS_FreeValue(ctx, resolving_funcs[0]);
      JS_FreeValue(ctx, resolving_funcs[1]);
    }
    return promise;
  }
  JS_FreeValue(ctx, used);

  JSValue body_buf = JS_GetPropertyStr(ctx, this_val, "_body_buffer");
  if (JS_IsException(body_buf) || JS_IsNull(body_buf) || JS_IsUndefined(body_buf)) {
    JS_FreeValue(ctx, body_buf);
    body_buf = JS_NewArrayBuffer(ctx, NULL, 0, NULL, NULL, 0);
  }

  size_t buf_size = 0;
  uint8_t* buf_data = JS_GetArrayBuffer(ctx, &buf_size, body_buf);

  // Get Content-Type from headers
  JSValue headers = JS_GetPropertyStr(ctx, this_val, "headers");
  JSValue content_type = JS_UNDEFINED;
  if (JS_IsObject(headers)) {
    JSValue get_fn = JS_GetPropertyStr(ctx, headers, "get");
    if (JS_IsFunction(ctx, get_fn)) {
      JSValue ct_arg = JS_NewString(ctx, "content-type");
      content_type = JS_Call(ctx, get_fn, headers, 1, &ct_arg);
      JS_FreeValue(ctx, ct_arg);
    }
    JS_FreeValue(ctx, get_fn);
  }
  JS_FreeValue(ctx, headers);
  if (!JS_IsString(content_type)) {
    JS_FreeValue(ctx, content_type);
    content_type = JS_NewString(ctx, "");
  }

  JSValue blob_obj = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, blob_obj, "size", JS_NewInt32(ctx, (int32_t)buf_size));
  JS_SetPropertyStr(ctx, blob_obj, "type", content_type);
  JS_SetPropertyStr(ctx, blob_obj, "_buffer", JS_DupValue(ctx, body_buf));
  JS_SetPropertyStr(ctx, blob_obj, "arrayBuffer",
    JS_NewCFunction(ctx, blob_arraybuffer_method, "arrayBuffer", 0));

  JSValue resolving_funcs[2];
  JSValue promise = JS_NewPromiseCapability(ctx, resolving_funcs);
  if (!JS_IsException(promise)) {
    JS_Call(ctx, resolving_funcs[0], JS_UNDEFINED, 1, &blob_obj);
    JS_FreeValue(ctx, resolving_funcs[0]);
    JS_FreeValue(ctx, resolving_funcs[1]);
  }
  JS_FreeValue(ctx, blob_obj);
  JS_FreeValue(ctx, body_buf);

  JS_SetPropertyStr(ctx, this_val, "_bodyUsed", JS_TRUE);
  return promise;
}

// Getter for the read-only `bodyUsed` property. Reads the internal
// `_bodyUsed` flag so that it stays in sync after text()/json()/
// arrayBuffer()/blob() consume the body.
static JSValue response_bodyused_getter(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  if (JS_IsException(used) || JS_IsUndefined(used) || JS_IsNull(used)) {
    JS_FreeValue(ctx, used);
    return JS_FALSE;
  }
  return used;
}

// Helper to install the bodyUsed getter on a Response-like object.
static void jsrt_install_bodyused_getter(JSContext* ctx, JSValue obj) {
  JSAtom atom = JS_NewAtom(ctx, "bodyUsed");
  JSValue getter = JS_NewCFunction(ctx, response_bodyused_getter, "get bodyUsed", 0);
  JS_DefinePropertyGetSet(ctx, obj, atom, getter, JS_UNDEFINED,
                          JS_PROP_HAS_GET | JS_PROP_CONFIGURABLE | JS_PROP_ENUMERABLE);
  JS_FreeAtom(ctx, atom);
}

// clone() method — returns a new Response that shares the body buffer
// with the original but has an independent bodyUsed flag. Throws a
// TypeError if the body has already been consumed.
static JSValue response_clone_method(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue used = JS_GetPropertyStr(ctx, this_val, "_bodyUsed");
  int is_used = JS_ToBool(ctx, used);
  JS_FreeValue(ctx, used);
  if (is_used) {
    return JS_ThrowTypeError(ctx, "Cannot clone: body already used");
  }

  JSValue clone = JS_NewObject(ctx);
  if (JS_IsException(clone)) {
    return clone;
  }

  // Copy public scalar properties (transfer ownership from GetPropertyStr).
  const char* props[] = {"status", "ok", "statusText", "url", "type",
                         "redirected", "httpVersion", "method"};
  for (size_t i = 0; i < sizeof(props) / sizeof(props[0]); i++) {
    JSValue val = JS_GetPropertyStr(ctx, this_val, props[i]);
    if (!JS_IsException(val) && !JS_IsUndefined(val)) {
      JS_SetPropertyStr(ctx, clone, props[i], val);  // takes ownership
    } else {
      JS_FreeValue(ctx, val);
    }
  }

  // Share the headers object reference (dup so both objects keep a reference).
  JSValue headers = JS_GetPropertyStr(ctx, this_val, "headers");
  if (!JS_IsException(headers) && !JS_IsUndefined(headers) && !JS_IsNull(headers)) {
    JS_SetPropertyStr(ctx, clone, "headers", JS_DupValue(ctx, headers));
  } else {
    JS_SetPropertyStr(ctx, clone, "headers", JS_NewObject(ctx));
  }
  JS_FreeValue(ctx, headers);

  // Share the body buffer (dup reference). Clone gets a fresh bodyUsed.
  JSValue body_buf = JS_GetPropertyStr(ctx, this_val, "_body_buffer");
  if (!JS_IsException(body_buf) && !JS_IsNull(body_buf) && !JS_IsUndefined(body_buf)) {
    JS_SetPropertyStr(ctx, clone, "_body_buffer", JS_DupValue(ctx, body_buf));
  } else {
    JS_SetPropertyStr(ctx, clone, "_body_buffer", JS_NewArrayBuffer(ctx, NULL, 0, NULL, NULL, 0));
  }
  JS_FreeValue(ctx, body_buf);

  // Fresh body state for the clone.
  JS_SetPropertyStr(ctx, clone, "_body", JS_UNDEFINED);
  JS_SetPropertyStr(ctx, clone, "_bodyUsed", JS_FALSE);

  // Mirror the optional `body` and `trailer` properties if present.
  JSValue body_stream = JS_GetPropertyStr(ctx, this_val, "body");
  if (!JS_IsException(body_stream) && !JS_IsUndefined(body_stream)) {
    JS_SetPropertyStr(ctx, clone, "body", JS_DupValue(ctx, body_stream));
  }
  JS_FreeValue(ctx, body_stream);

  JSValue trailer = JS_GetPropertyStr(ctx, this_val, "trailer");
  if (!JS_IsException(trailer) && !JS_IsUndefined(trailer)) {
    JS_SetPropertyStr(ctx, clone, "trailer", JS_DupValue(ctx, trailer));
  }
  JS_FreeValue(ctx, trailer);

  // Install the same body-reading methods + bodyUsed getter + clone().
  jsrt_install_bodyused_getter(ctx, clone);
  JS_SetPropertyStr(ctx, clone, "text", JS_NewCFunction(ctx, response_text_method, "text", 0));
  JS_SetPropertyStr(ctx, clone, "json", JS_NewCFunction(ctx, response_json_method, "json", 0));
  JS_SetPropertyStr(ctx, clone, "arrayBuffer",
                    JS_NewCFunction(ctx, response_arraybuffer_method, "arrayBuffer", 0));
  JS_SetPropertyStr(ctx, clone, "blob", JS_NewCFunction(ctx, response_blob_method, "blob", 0));
  JS_SetPropertyStr(ctx, clone, "clone", JS_NewCFunction(ctx, response_clone_method, "clone", 0));

  return clone;
}

// Install the standard Response body methods (text, json, arrayBuffer, blob,
// clone) and the read-only `bodyUsed` getter on a Response-like object.
//
// The object is expected to already have:
//   - `_body_buffer` (ArrayBuffer): the response body bytes
//   - `_bodyUsed` (bool): internal body-consumed flag (set to JS_FALSE initially)
//   - `headers`: a Headers-like object with a `get(name)` method
void jsrt_response_install_methods(JSContext* ctx, JSValue obj) {
  if (JS_IsException(obj) || JS_IsNull(obj) || JS_IsUndefined(obj))
    return;
  jsrt_install_bodyused_getter(ctx, obj);
  JS_SetPropertyStr(ctx, obj, "text", JS_NewCFunction(ctx, response_text_method, "text", 0));
  JS_SetPropertyStr(ctx, obj, "json", JS_NewCFunction(ctx, response_json_method, "json", 0));
  JS_SetPropertyStr(ctx, obj, "arrayBuffer",
                    JS_NewCFunction(ctx, response_arraybuffer_method, "arrayBuffer", 0));
  JS_SetPropertyStr(ctx, obj, "blob", JS_NewCFunction(ctx, response_blob_method, "blob", 0));
  JS_SetPropertyStr(ctx, obj, "clone", JS_NewCFunction(ctx, response_clone_method, "clone", 0));
}

/* underlyingSource.start(controller) for buffered response bodies: enqueue
 * the whole body as one Uint8Array chunk, then close. Keeps res.body a real
 * ReadableStream (WHATWG) instead of null so consumers like the axios fetch
 * adapter (res.body.getReader()) work. */
static JSValue jsrt_body_stream_start(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue buf = JS_GetPropertyStr(ctx, this_val, "_buf");
  if (!JS_IsUndefined(buf) && !JS_IsNull(buf)) {
    size_t size = 0;
    uint8_t* data = JS_GetArrayBuffer(ctx, &size, buf);
    if (data && size > 0) {
      JSValue g = JS_GetGlobalObject(ctx);
      JSValue u8 = JS_GetPropertyStr(ctx, g, "Uint8Array");
      if (JS_IsFunction(ctx, u8)) {
        JSValue cargs[1] = {buf};
        JSValue view = JS_CallConstructor(ctx, u8, 1, cargs);
        if (!JS_IsException(view)) {
          JSValue enqueue = JS_GetPropertyStr(ctx, argv[0], "enqueue");
          JSValue eargs[1] = {view};
          JSValue er = JS_Call(ctx, enqueue, argv[0], 1, eargs);
          if (JS_IsException(er)) {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
          }
          JS_FreeValue(ctx, er);
          JS_FreeValue(ctx, enqueue);
          JS_FreeValue(ctx, view);
        } else {
          JSValue exc = JS_GetException(ctx);
          JS_FreeValue(ctx, exc);
        }
      }
      JS_FreeValue(ctx, u8);
      JS_FreeValue(ctx, g);
    }
  }
  JS_FreeValue(ctx, buf);
  JSValue close = JS_GetPropertyStr(ctx, argv[0], "close");
  JSValue cr = JS_Call(ctx, close, argv[0], 0, NULL);
  if (JS_IsException(cr)) {
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
  }
  JS_FreeValue(ctx, cr);
  return JS_UNDEFINED;
}

JSValue jsrt_http_message_to_js(JSContext* ctx, jsrt_http_message_t* message) {
  if (!ctx || !message)
    return JS_NULL;

  JSValue obj = JS_NewObject(ctx);
  if (JS_IsException(obj))
    return obj;

  JS_SetPropertyStr(
      ctx, obj, "httpVersion",
      JS_NewString(ctx, message->major_version == 1 ? (message->minor_version == 1 ? "1.1" : "1.0") : "2.0"));

  if (message->status_code > 0) {
    JS_SetPropertyStr(ctx, obj, "status", JS_NewInt32(ctx, message->status_code));
    JSValue ok = JS_NewBool(ctx, message->status_code >= 200 && message->status_code < 300);
    JS_SetPropertyStr(ctx, obj, "ok", ok);

    if (message->status_message) {
      JS_SetPropertyStr(ctx, obj, "statusText", JS_NewString(ctx, message->status_message));
    }
  }

  if (message->method) {
    JS_SetPropertyStr(ctx, obj, "method", JS_NewString(ctx, message->method));
  }

  if (message->url) {
    JS_SetPropertyStr(ctx, obj, "url", JS_NewString(ctx, message->url));
  }

  // Build headers object with standard methods
  JSValue headers_obj = JS_NewObject(ctx);
  if (!JS_IsException(headers_obj)) {
    jsrt_http_header_t* header = message->headers.first;
    while (header) {
      // Lowercase header name for case-insensitive access
      size_t hlen = strlen(header->name);
      char* lower_name = malloc(hlen + 1);
      if (lower_name) {
        for (size_t i = 0; i < hlen; i++) lower_name[i] = tolower(header->name[i]);
        lower_name[hlen] = '\0';
        JS_SetPropertyStr(ctx, headers_obj, lower_name, JS_NewString(ctx, header->value));
        free(lower_name);
      }
      header = header->next;
    }
    // Add standard Headers methods
    JS_SetPropertyStr(ctx, headers_obj, "get", JS_NewCFunction(ctx, headers_get_method, "get", 1));
    JS_SetPropertyStr(ctx, headers_obj, "has", JS_NewCFunction(ctx, headers_has_method, "has", 1));
    JS_SetPropertyStr(ctx, headers_obj, "entries", JS_NewCFunction(ctx, headers_entries_method, "entries", 0));
    JS_SetPropertyStr(ctx, headers_obj, "forEach", JS_NewCFunction(ctx, headers_foreach_method, "forEach", 1));
    JS_SetPropertyStr(ctx, obj, "headers", headers_obj);
  }

  // Check Content-Encoding and decompress gzip/deflate
  const char* content_encoding = NULL;
  {
    jsrt_http_header_t* h = message->headers.first;
    while (h) {
      if (strcasecmp(h->name, "Content-Encoding") == 0) {
        content_encoding = h->value;
        break;
      }
      h = h->next;
    }
  }
  if (content_encoding && message->body.data && message->body.size > 0) {
    if (strcasecmp(content_encoding, "gzip") == 0) {
      size_t out_len = 0;
      char* decompressed = jsrt_inflate_data(message->body.data, message->body.size, &out_len, 1);
      if (decompressed) {
        free(message->body.data);
        message->body.data = decompressed;
        message->body.size = out_len;
      }
      // If decompression fails, keep original body
    } else if (strcasecmp(content_encoding, "deflate") == 0) {
      size_t out_len = 0;
      char* decompressed = jsrt_inflate_data(message->body.data, message->body.size, &out_len, 0);
      if (decompressed) {
        free(message->body.data);
        message->body.data = decompressed;
        message->body.size = out_len;
      }
    } else if (strcasecmp(content_encoding, "br") == 0) {
      size_t out_len = 0;
      char* decompressed = jsrt_brotli_decompress_data(message->body.data, message->body.size, &out_len);
      if (decompressed) {
        free(message->body.data);
        message->body.data = decompressed;
        message->body.size = out_len;
      }
      // If decompression fails, keep original body
    }
  }

  // Store body as internal properties and add methods.
  // Optimization: only create the ArrayBuffer copy of the body. The _body
  // string is left undefined and lazily constructed from _body_buffer on
  // demand (when text()/json() is called), avoiding a second full copy of
  // every response body. For consumers that only use arrayBuffer()/blob()
  // the string copy is skipped entirely.
  if (message->body.data && message->body.size > 0) {
    JSValue body_ab = JS_NewArrayBufferCopy(ctx, (const uint8_t*)message->body.data, message->body.size);
    JS_SetPropertyStr(ctx, obj, "_body_buffer", body_ab);
  } else {
    JSValue body_ab = JS_NewArrayBufferCopy(ctx, NULL, 0);
    JS_SetPropertyStr(ctx, obj, "_body_buffer", body_ab);
  }
  // _body is lazily constructed from _body_buffer when text()/json() need it.
  JS_SetPropertyStr(ctx, obj, "_body", JS_UNDEFINED);

  // bodyUsed flag (internal). The public `bodyUsed` is a read-only getter
  // installed by jsrt_response_install_methods() below.
  JS_SetPropertyStr(ctx, obj, "_bodyUsed", JS_FALSE);

  // --- WHATWG Fetch Response standard properties ---

  // `type`: "basic" for normal responses. The fetch layer overrides this to
  // "error" for network errors. "opaqueredirect" / "opaque" are not produced
  // by this implementation.
  JS_SetPropertyStr(ctx, obj, "type", JS_NewString(ctx, "basic"));

  // `redirected`: whether the request followed one or more redirects. The
  // fetch layer overrides this to `true` when redirect_count > 0.
  JS_SetPropertyStr(ctx, obj, "redirected", JS_FALSE);

  // `body`: a ReadableStream over the buffered body (single chunk + close).
  // The engine implements ReadableStream (std/streams.c); exposing it keeps
  // WHATWG consumers (res.body.getReader(), axios fetch adapter) working.
  // Falls back to spec-allowed null only if the global is unavailable.
  {
    JSValue g = JS_GetGlobalObject(ctx);
    JSValue rs_ctor = JS_GetPropertyStr(ctx, g, "ReadableStream");
    JSValue body_ab = JS_GetPropertyStr(ctx, obj, "_body_buffer");
    if (JS_IsFunction(ctx, rs_ctor) && !JS_IsException(body_ab) && !JS_IsNull(body_ab)) {
      JSValue src_obj = JS_NewObject(ctx);
      JS_SetPropertyStr(ctx, src_obj, "_buf", JS_DupValue(ctx, body_ab));
      JS_SetPropertyStr(ctx, src_obj, "start", JS_NewCFunction(ctx, jsrt_body_stream_start, "start", 1));
      JSValue cargs[1] = {src_obj};
      JSValue stream = JS_CallConstructor(ctx, rs_ctor, 1, cargs);
      JS_FreeValue(ctx, src_obj);
      if (!JS_IsException(stream)) {
        JS_SetPropertyStr(ctx, obj, "body", stream);
      } else {
        JSValue exc = JS_GetException(ctx);
        JS_FreeValue(ctx, exc);
        JS_SetPropertyStr(ctx, obj, "body", JS_NULL);
      }
    } else {
      JS_SetPropertyStr(ctx, obj, "body", JS_NULL);
    }
    JS_FreeValue(ctx, body_ab);
    JS_FreeValue(ctx, rs_ctor);
    JS_FreeValue(ctx, g);
  }

  // `trailer`: a Promise<Headers> that resolves with the trailer headers.
  // Since this implementation buffers the full response before returning it,
  // the trailer is already available; resolve immediately with an empty
  // Headers-like object.
  {
    JSValue trailer_headers = JS_NewObject(ctx);
    if (!JS_IsException(trailer_headers)) {
      JS_SetPropertyStr(ctx, trailer_headers, "get",
                        JS_NewCFunction(ctx, headers_get_method, "get", 1));
      JS_SetPropertyStr(ctx, trailer_headers, "has",
                        JS_NewCFunction(ctx, headers_has_method, "has", 1));
      JS_SetPropertyStr(ctx, trailer_headers, "entries",
                        JS_NewCFunction(ctx, headers_entries_method, "entries", 0));
      JS_SetPropertyStr(ctx, trailer_headers, "forEach",
                        JS_NewCFunction(ctx, headers_foreach_method, "forEach", 1));
    }
    // 引擎原生构造已兑现的 Promise(trailer_headers)，省全局查找 + JS_Call
    JSValue trailer_promise = JS_NewSettledPromise(ctx, false, trailer_headers);
    JS_SetPropertyStr(ctx, obj, "trailer", trailer_promise);
    JS_FreeValue(ctx, trailer_headers);
  }

  // Install text(), json(), arrayBuffer(), blob(), clone() and the
  // read-only `bodyUsed` getter.
  jsrt_response_install_methods(ctx, obj);

  return obj;
}