// Node.js StringDecoder implementation for QuickJS.
//
// A StringDecoder decodes Buffer chunks written to it into strings, correctly
// buffering incomplete multi-byte UTF-8 sequences that span chunk boundaries.
// This is the core responsibility of StringDecoder (see Node.js docs).
//
// This implementation:
//   - Buffers incomplete UTF-8 trailing bytes across write() calls.
//   - Flushes leftover incomplete bytes as U+FFFD replacement characters in
//     end().
//   - Exposes write(), end(), text() and fillLast() on the prototype.
//   - Uses a registered QuickJS class with a finalizer so all heap allocations
//     (pending buffer + encoding string + struct) are reclaimed on GC.

#include <string.h>
#include <stdbool.h>
#include <stdint.h>

#include "../runtime.h"
#include "../util/debug.h"
#include "../util/jsutils.h"
#include "node_modules.h"

// ---------------------------------------------------------------------------
// Class definition
// ---------------------------------------------------------------------------

typedef struct {
  uint8_t* pending_bytes;   // buffered incomplete trailing bytes (UTF-8)
  size_t pending_length;     // number of valid bytes currently in pending_bytes
  size_t pending_capacity;   // allocated capacity of pending_bytes
  char* encoding;            // owned, normalized encoding name (e.g. "utf8")
  bool is_utf8;              // true when the active encoding is the UTF-8 family
} StringDecoder;

static __thread JSClassID js_string_decoder_class_id;

static void js_string_decoder_finalizer(JSRuntime* rt, JSValue val);
static void jsrt_string_decoder_init_classes(JSContext* ctx);

static JSClassDef js_string_decoder_class_def = {
    "StringDecoder",
    .finalizer = js_string_decoder_finalizer,
};

// ---------------------------------------------------------------------------
// UTF-8 helpers
// ---------------------------------------------------------------------------

// Returns the number of trailing bytes in `data` that form an incomplete
// UTF-8 multi-byte sequence (a leading byte that is not followed by enough
// continuation bytes). Returns 0 when the buffer ends on a complete character
// boundary, i.e. all bytes can be decoded immediately.
//
// UTF-8 leading byte shapes:
//   0xxxxxxx         -> 1 byte  (0x00-0x7F)
//   110xxxxx         -> 2 bytes (0xC0-0xDF), needs 1 continuation
//   1110xxxx         -> 3 bytes (0xE0-0xEF), needs 2 continuations
//   11110xxx         -> 4 bytes (0xF0-0xF7), needs 3 continuations
//   10xxxxxx         -> continuation byte (0x80-0xBF)
static size_t utf8_incomplete_tail(const uint8_t* data, size_t len) {
  if (len == 0) {
    return 0;
  }

  // Walk back at most 4 bytes to find the leading byte of the final character.
  size_t max_back = len < 4 ? len : 4;
  for (size_t back = 1; back <= max_back; back++) {
    uint8_t c = data[len - back];
    if ((c & 0xC0) == 0x80) {
      // continuation byte, keep walking backwards
      continue;
    }
    // Found a leading byte; determine the expected total length.
    size_t expected;
    if ((c & 0x80) == 0) {
      expected = 1;  // 0xxxxxxx
    } else if ((c & 0xE0) == 0xC0) {
      expected = 2;  // 110xxxxx
    } else if ((c & 0xF0) == 0xE0) {
      expected = 3;  // 1110xxxx
    } else if ((c & 0xF8) == 0xF0) {
      expected = 4;  // 11110xxx
    } else {
      // 0xF8+ are invalid lead bytes; do not buffer them.
      return 0;
    }

    if (expected <= back) {
      return 0;  // complete sequence
    }
    return back;  // incomplete: keep the trailing `back` bytes
  }

  // The last up-to-4 bytes are all continuation bytes with no leading byte
  // (orphaned). They are malformed and will be emitted as replacement chars.
  return 0;
}

// Decode `len` bytes as UTF-8, replacing every invalid or incomplete sequence
// with the Unicode replacement character U+FFFD (0xEF 0xBF 0xBD). Returns a
// new JSString. Used both for the complete prefix in write() and for flushing
// the leftover pending bytes in end().
static JSValue utf8_decode_with_replacement(JSContext* ctx, const uint8_t* data, size_t len) {
  if (len == 0) {
    return JS_NewString(ctx, "");
  }

  // Worst case: every byte becomes a 3-byte replacement character.
  size_t cap = len * 3 + 1;
  uint8_t* out = (uint8_t*)js_malloc(ctx, cap);
  if (!out) {
    return JS_ThrowOutOfMemory(ctx);
  }

  static const uint8_t REPL[3] = {0xEF, 0xBF, 0xBD};

  size_t pos = 0;
  size_t i = 0;
  while (i < len) {
    uint8_t c = data[i];
    size_t expected;
    if ((c & 0x80) == 0) {
      expected = 1;
    } else if ((c & 0xE0) == 0xC0) {
      expected = 2;
    } else if ((c & 0xF0) == 0xE0) {
      expected = 3;
    } else if ((c & 0xF8) == 0xF0) {
      expected = 4;
    } else {
      // Invalid lead byte.
      out[pos++] = REPL[0];
      out[pos++] = REPL[1];
      out[pos++] = REPL[2];
      i++;
      continue;
    }

    // Not enough bytes remaining to complete this sequence. Node emits ONE
    // U+FFFD for the whole truncated sequence (not one per byte) and consumes
    // all remaining bytes.
    if (i + expected > len) {
      out[pos++] = REPL[0];
      out[pos++] = REPL[1];
      out[pos++] = REPL[2];
      i = len;
      continue;
    }

    // Validate continuation bytes.
    bool valid = true;
    for (size_t j = 1; j < expected; j++) {
      if ((data[i + j] & 0xC0) != 0x80) {
        valid = false;
        break;
      }
    }
    if (!valid) {
      out[pos++] = REPL[0];
      out[pos++] = REPL[1];
      out[pos++] = REPL[2];
      i++;
      continue;
    }

    // Copy the (structurally) valid sequence verbatim.
    for (size_t j = 0; j < expected; j++) {
      out[pos++] = data[i + j];
    }
    i += expected;
  }

  JSValue result = JS_NewStringLen(ctx, (const char*)out, pos);
  js_free(ctx, out);
  return result;
}

// ---------------------------------------------------------------------------
// Input extraction
// ---------------------------------------------------------------------------

// Extract a readable byte view from `val`. Supports Buffer / Uint8Array
// (via the typed-array view), plain ArrayBuffer, and JS strings (which are
// copied into a js_malloc()'d buffer that the caller must release).
//
// On success returns 0 and sets *out_data / *out_len. When *out_owned is 1 the
// caller owns *out_data and must release it with js_free(ctx, ...).
// On failure returns -1 (no exception is set by this helper; caller throws).
static int js_get_decoder_input(JSContext* ctx, JSValueConst val, const uint8_t** out_data,
                                size_t* out_len, int* out_owned) {
  *out_data = NULL;
  *out_len = 0;
  *out_owned = 0;

  if (JS_IsString(val)) {
    size_t len = 0;
    const char* str = JS_ToCStringLen(ctx, &len, val);
    if (!str) {
      return -1;
    }
    uint8_t* copy = (uint8_t*)js_malloc(ctx, len > 0 ? len : 1);
    if (!copy) {
      JS_FreeCString(ctx, str);
      JS_ThrowOutOfMemory(ctx);
      return -1;
    }
    if (len > 0) {
      memcpy(copy, str, len);
    }
    JS_FreeCString(ctx, str);
    *out_data = copy;
    *out_len = len;
    *out_owned = 1;
    return 0;
  }

  if (!JS_IsObject(val)) {
    return -1;
  }

  // TypedArray / DataView / ArrayBuffer via unified extraction. The helper
  // uses side-effect-free class guards (no lingering TypeError) and folds in
  // byteOffset; it also adds DataView support the old hand-rolled probe missed.
  jsrt_str_t view;
  if (!JS_IsException(jsrt_typed_array_data(ctx, val, &view)) && view.start != NULL) {
    *out_data = view.start;
    *out_len = view.length;
    return 0;
  }

  return -1;
}

// ---------------------------------------------------------------------------
// Pending buffer management
// ---------------------------------------------------------------------------

// Append new data to the decoder's pending buffer, decode the longest complete
// UTF-8 prefix, and buffer the incomplete trailing bytes for next time.
// Returns the decoded string (or an exception).
static JSValue utf8_write_chunk(JSContext* ctx, StringDecoder* d, const uint8_t* data, size_t len) {
  size_t total = d->pending_length + len;
  if (total == 0) {
    return JS_NewString(ctx, "");
  }

  uint8_t* combined = (uint8_t*)js_malloc(ctx, total);
  if (!combined) {
    return JS_ThrowOutOfMemory(ctx);
  }
  if (d->pending_length > 0) {
    memcpy(combined, d->pending_bytes, d->pending_length);
  }
  if (len > 0) {
    memcpy(combined + d->pending_length, data, len);
  }

  size_t keep = utf8_incomplete_tail(combined, total);
  size_t decode_len = total - keep;

  JSValue result = utf8_decode_with_replacement(ctx, combined, decode_len);

  // Save the incomplete tail as the new pending buffer.
  if (keep > 0) {
    uint8_t* new_pending = (uint8_t*)js_malloc(ctx, keep);
    if (new_pending) {
      memcpy(new_pending, combined + decode_len, keep);
      if (d->pending_bytes) {
        js_free(ctx, d->pending_bytes);
      }
      d->pending_bytes = new_pending;
      d->pending_length = keep;
      d->pending_capacity = keep;
    } else {
      // Allocation failed; drop the pending state (best effort).
      if (d->pending_bytes) {
        js_free(ctx, d->pending_bytes);
      }
      d->pending_bytes = NULL;
      d->pending_length = 0;
      d->pending_capacity = 0;
      // Surface the OOM if decoding did not already throw.
      if (!JS_IsException(result)) {
        JS_FreeValue(ctx, result);
        result = JS_ThrowOutOfMemory(ctx);
      }
    }
  } else {
    if (d->pending_bytes) {
      js_free(ctx, d->pending_bytes);
    }
    d->pending_bytes = NULL;
    d->pending_length = 0;
    d->pending_capacity = 0;
  }

  js_free(ctx, combined);
  return result;
}

// ---------------------------------------------------------------------------
// Encoding normalization
// ---------------------------------------------------------------------------

// Lower-case `enc` into `out` (size out_size) and normalize "utf-8" to "utf8".
// Returns true when the resulting encoding is the UTF-8 family.
static bool normalize_encoding(const char* enc, char* out, size_t out_size) {
  if (out_size == 0) {
    return false;
  }
  size_t i = 0;
  if (enc) {
    for (; enc[i] && i + 1 < out_size; i++) {
      char c = enc[i];
      if (c >= 'A' && c <= 'Z') {
        c = (char)(c + ('a' - 'A'));
      }
      out[i] = c;
    }
  }
  out[i] = '\0';

  if (strcmp(out, "utf-8") == 0) {
    out[4] = '\0';  // "utf8"
  }
  return strcmp(out, "utf8") == 0;
}

// ---------------------------------------------------------------------------
// JS methods
// ---------------------------------------------------------------------------

// Decode Latin-1 bytes to a JS string (JS_NewStringLen expects UTF-8).
static JSValue latin1_to_string(JSContext* ctx, const uint8_t* data, size_t len) {
  size_t utf8_len = len;
  for (size_t i = 0; i < len; i++) if (data[i] >= 0x80) utf8_len++;
  char* buf = (char*)js_malloc(ctx, utf8_len + 1);
  if (!buf) return JS_ThrowOutOfMemory(ctx);
  size_t j = 0;
  for (size_t i = 0; i < len; i++) {
    uint8_t b = data[i];
    if (b < 0x80) buf[j++] = (char)b;
    else { buf[j++] = (char)(0xC0 | (b >> 6)); buf[j++] = (char)(0x80 | (b & 0x3F)); }
  }
  JSValue r = JS_NewStringLen(ctx, buf, j);
  js_free(ctx, buf);
  return r;
}

// Decode UTF-16LE bytes to a JS string. Odd trailing byte is carried in pending.
static JSValue utf16le_write_chunk(JSContext* ctx, StringDecoder* d, const uint8_t* data, size_t len) {
  size_t carry = d->pending_length;  // 0 or 1
  size_t total = carry + len;
  uint8_t* buf = NULL;
  const uint8_t* src = data;
  if (carry > 0) {
    buf = (uint8_t*)js_malloc(ctx, total > 0 ? total : 1);
    if (!buf) return JS_ThrowOutOfMemory(ctx);
    buf[0] = d->pending_bytes[0];
    memcpy(buf + 1, data, len);
    src = buf;
  }
  size_t units = total / 2;
  size_t rem = total % 2;
  // Worst case UTF-8 bytes: 3 per BMP code unit, 4 per surrogate pair.
  char* out = (char*)js_malloc(ctx, units * 3 + 1);
  if (!out) { if (buf) js_free(ctx, buf); return JS_ThrowOutOfMemory(ctx); }
  size_t j = 0;
  for (size_t i = 0; i < units; i++) {
    uint32_t cp = src[i*2] | ((uint32_t)src[i*2+1] << 8);
    if (cp >= 0xD800 && cp <= 0xDBFF && i + 1 < units) {
      uint32_t lo = src[(i+1)*2] | ((uint32_t)src[(i+1)*2+1] << 8);
      if (lo >= 0xDC00 && lo <= 0xDFFF) {
        cp = 0x10000 + ((cp - 0xD800) << 10) + (lo - 0xDC00);
        i++;
      }
    }
    if (cp < 0x80) out[j++] = (char)cp;
    else if (cp < 0x800) { out[j++] = (char)(0xC0 | (cp >> 6)); out[j++] = (char)(0x80 | (cp & 0x3F)); }
    else if (cp < 0x10000) { out[j++] = (char)(0xE0 | (cp >> 12)); out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[j++] = (char)(0x80 | (cp & 0x3F)); }
    else { out[j++] = (char)(0xF0 | (cp >> 18)); out[j++] = (char)(0x80 | ((cp >> 12) & 0x3F)); out[j++] = (char)(0x80 | ((cp >> 6) & 0x3F)); out[j++] = (char)(0x80 | (cp & 0x3F)); }
  }
  if (rem > 0) {
    if (d->pending_capacity < 1) {
      uint8_t* np = (uint8_t*)js_realloc(ctx, d->pending_bytes, 1);
      if (!np) { js_free(ctx, out); if (buf) js_free(ctx, buf); return JS_ThrowOutOfMemory(ctx); }
      d->pending_bytes = np; d->pending_capacity = 1;
    }
    d->pending_bytes[0] = src[total - 1];
    d->pending_length = 1;
  } else {
    d->pending_length = 0;
  }
  JSValue r = JS_NewStringLen(ctx, out, j);
  js_free(ctx, out);
  if (buf) js_free(ctx, buf);
  return r;
}

// Encode bytes to base64 text, incrementally. `d->pending_bytes`/`pending_length`
// hold the 0-2 trailing bytes that cannot form a full 3-byte quantum yet.
// Returns a newly allocated JS string.
static JSValue base64_write_chunk(JSContext* ctx, StringDecoder* d, const uint8_t* data, size_t len) {
  static const char b64[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  // Combine any carried bytes with the new input.
  size_t carry = d->pending_length;
  size_t total = carry + len;
  uint8_t* buf = NULL;
  const uint8_t* src = data;
  if (carry > 0) {
    buf = (uint8_t*)js_malloc(ctx, total > 0 ? total : 1);
    if (!buf) return JS_ThrowOutOfMemory(ctx);
    memcpy(buf, d->pending_bytes, carry);
    memcpy(buf + carry, data, len);
    src = buf;
  }

  size_t quants = total / 3;
  size_t rem = total % 3;
  size_t out_len = quants * 4;
  char* out = (char*)js_malloc(ctx, out_len + 1);
  if (!out) {
    if (buf) js_free(ctx, buf);
    return JS_ThrowOutOfMemory(ctx);
  }
  for (size_t i = 0; i < quants; i++) {
    uint32_t v = (src[i*3] << 16) | (src[i*3+1] << 8) | src[i*3+2];
    out[i*4+0] = b64[(v >> 18) & 63];
    out[i*4+1] = b64[(v >> 12) & 63];
    out[i*4+2] = b64[(v >> 6) & 63];
    out[i*4+3] = b64[v & 63];
  }

  // Carry the remainder forward for the next write.
  if (rem > 0) {
    if (d->pending_capacity < rem) {
      uint8_t* np = (uint8_t*)js_realloc(ctx, d->pending_bytes, rem);
      if (!np) {
        js_free(ctx, out);
        if (buf) js_free(ctx, buf);
        return JS_ThrowOutOfMemory(ctx);
      }
      d->pending_bytes = np;
      d->pending_capacity = rem;
    }
    memcpy(d->pending_bytes, src + quants * 3, rem);
    d->pending_length = rem;
  } else {
    d->pending_length = 0;
  }

  JSValue result = JS_NewStringLen(ctx, out, out_len);
  js_free(ctx, out);
  if (buf) js_free(ctx, buf);
  return result;
}

// new StringDecoder([encoding])
static JSValue js_string_decoder_ctor(JSContext* ctx, JSValueConst new_target, int argc,
                                       JSValueConst* argv) {
  const char* encoding_arg = "utf8";
  bool need_free_enc = false;

  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    if (JS_IsString(argv[0])) {
      encoding_arg = JS_ToCString(ctx, argv[0]);
      if (!encoding_arg) {
        return JS_EXCEPTION;
      }
      need_free_enc = true;
    } else {
      // Non-string encoding argument; fall back to the default.
      encoding_arg = "utf8";
    }
  }

  char normalized[32];
  bool is_utf8 = normalize_encoding(encoding_arg, normalized, sizeof(normalized));

  if (need_free_enc) {
    JS_FreeCString(ctx, encoding_arg);
  }

  StringDecoder* decoder = (StringDecoder*)js_mallocz(ctx, sizeof(StringDecoder));
  if (!decoder) {
    return JS_ThrowOutOfMemory(ctx);
  }
  decoder->pending_bytes = NULL;
  decoder->pending_length = 0;
  decoder->pending_capacity = 0;
  decoder->is_utf8 = is_utf8;

  // Store a owned copy of the normalized encoding name.
  size_t enc_len = strlen(normalized);
  decoder->encoding = (char*)js_malloc(ctx, enc_len + 1);
  if (!decoder->encoding) {
    js_free(ctx, decoder);
    return JS_ThrowOutOfMemory(ctx);
  }
  memcpy(decoder->encoding, normalized, enc_len + 1);

  // Make sure the class (with its finalizer) is registered.
  jsrt_string_decoder_init_classes(ctx);

  JSValue obj = JS_NewObjectClass(ctx, js_string_decoder_class_id);
  if (JS_IsException(obj)) {
    js_free(ctx, decoder->encoding);
    js_free(ctx, decoder);
    return obj;
  }
  JS_SetOpaque(obj, decoder);

  // Wire the prototype so `instanceof StringDecoder` works and the
  // prototype-defined methods are inherited.
  JSValue proto = JS_GetPropertyStr(ctx, new_target, "prototype");
  if (!JS_IsException(proto) && !JS_IsNull(proto) && JS_IsObject(proto)) {
    JS_SetPrototype(ctx, obj, proto);
  }
  JS_FreeValue(ctx, proto);

  // Expose `encoding` as a readable JS property for compatibility.
  JS_SetPropertyStr(ctx, obj, "encoding", JS_NewString(ctx, decoder->encoding));

  return obj;
}

// StringDecoder.prototype.write(buffer[, start[, end]])
static JSValue js_string_decoder_write(JSContext* ctx, JSValueConst this_val, int argc,
                                       JSValueConst* argv) {
  StringDecoder* decoder = (StringDecoder*)JS_GetOpaque2(ctx, this_val, js_string_decoder_class_id);
  if (!decoder) {
    return JS_EXCEPTION;  // JS_GetOpaque2 already threw
  }

  if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
    return JS_NewString(ctx, "");
  }

  const uint8_t* input = NULL;
  size_t input_len = 0;
  int owned = 0;
  if (js_get_decoder_input(ctx, argv[0], &input, &input_len, &owned) != 0 || !input) {
    return JS_ThrowTypeError(ctx, "The \"buffer\" argument must be an instance of Buffer, Uint8Array, or string");
  }

  // Apply optional start/end slicing.
  int32_t start = 0;
  int32_t end = (int32_t)input_len;
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    JS_ToInt32(ctx, &start, argv[1]);
  }
  if (argc > 2 && !JS_IsUndefined(argv[2])) {
    JS_ToInt32(ctx, &end, argv[2]);
  }
  if (start < 0) {
    start = 0;
  }
  if (end < 0) {
    end = 0;
  }
  if ((size_t)start > input_len) {
    start = (int32_t)input_len;
  }
  if ((size_t)end > input_len) {
    end = (int32_t)input_len;
  }
  if (start > end) {
    start = end;
  }

  const uint8_t* data = input + start;
  size_t len = (size_t)(end - start);

  JSValue result;
  if (decoder->is_utf8) {
    result = utf8_write_chunk(ctx, decoder, data, len);
  } else if (strcmp(decoder->encoding, "base64") == 0) {
    // Node's base64 StringDecoder encodes bytes to base64 text incrementally.
    result = base64_write_chunk(ctx, decoder, data, len);
  } else if (strcmp(decoder->encoding, "hex") == 0) {
    static const char hexd[] = "0123456789abcdef";
    char* out = (char*)js_malloc(ctx, len * 2 + 1);
    if (!out) return JS_ThrowOutOfMemory(ctx);
    for (size_t i = 0; i < len; i++) {
      out[i*2] = hexd[(data[i] >> 4) & 15];
      out[i*2+1] = hexd[data[i] & 15];
    }
    result = JS_NewStringLen(ctx, out, len * 2);
    js_free(ctx, out);
  } else if (strcmp(decoder->encoding, "utf16le") == 0 || strcmp(decoder->encoding, "utf-16le") == 0 || strcmp(decoder->encoding, "ucs2") == 0 || strcmp(decoder->encoding, "ucs-2") == 0) {
    result = utf16le_write_chunk(ctx, decoder, data, len);
  } else if (strcmp(decoder->encoding, "latin1") == 0 || strcmp(decoder->encoding, "binary") == 0) {
    result = latin1_to_string(ctx, data, len);
  } else {
    // ascii: byte-to-char (masked to 7 bits).
    result = JS_NewStringLen(ctx, (const char*)data, len);
  }

  if (owned) {
    js_free(ctx, (void*)input);
  }
  return result;
}

// StringDecoder.prototype.end([buffer])
static JSValue js_string_decoder_end(JSContext* ctx, JSValueConst this_val, int argc,
                                     JSValueConst* argv) {
  StringDecoder* decoder = (StringDecoder*)JS_GetOpaque2(ctx, this_val, js_string_decoder_class_id);
  if (!decoder) {
    return JS_EXCEPTION;
  }

  // If a buffer is supplied, decode it (with normal buffering) first.
  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    JSValue written = js_string_decoder_write(ctx, this_val, argc, argv);
    if (JS_IsException(written)) {
      return written;
    }
    JS_FreeValue(ctx, written);
    // After write(), decoder->pending may still hold an incomplete sequence.
  }

  // Flush any remaining incomplete bytes as replacement characters.
  JSValue result;
  if (decoder->is_utf8) {
    result = utf8_decode_with_replacement(ctx, decoder->pending_bytes, decoder->pending_length);
  } else if (strcmp(decoder->encoding, "base64") == 0 && decoder->pending_length > 0) {
    static const char b64e[] = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
    const uint8_t* p = decoder->pending_bytes;
    char out[4] = {0, 0, '=', '='};
    if (decoder->pending_length == 1) {
      uint32_t v = p[0] << 16;
      out[0] = b64e[(v >> 18) & 63]; out[1] = b64e[(v >> 12) & 63];
    } else {  // 2 bytes
      uint32_t v = (p[0] << 16) | (p[1] << 8);
      out[0] = b64e[(v >> 18) & 63]; out[1] = b64e[(v >> 12) & 63];
      out[2] = b64e[(v >> 6) & 63]; out[3] = '=';
    }
    result = JS_NewStringLen(ctx, out, 4);
  } else if (decoder->pending_bytes && decoder->pending_length > 0) {
    result = JS_NewStringLen(ctx, (const char*)decoder->pending_bytes, decoder->pending_length);
  } else {
    result = JS_NewString(ctx, "");
  }

  // Clear the pending buffer.
  if (decoder->pending_bytes) {
    js_free(ctx, decoder->pending_bytes);
  }
  decoder->pending_bytes = NULL;
  decoder->pending_length = 0;
  decoder->pending_capacity = 0;

  return result;
}

// StringDecoder.prototype.text([buffer[, start[, end]]])
//
// Non-destructively returns the decoded text of the current pending bytes
// combined with `buffer` (when provided). Unlike write()/end() this does not
// modify the pending state.
static JSValue js_string_decoder_text(JSContext* ctx, JSValueConst this_val, int argc,
                                      JSValueConst* argv) {
  StringDecoder* decoder = (StringDecoder*)JS_GetOpaque2(ctx, this_val, js_string_decoder_class_id);
  if (!decoder) {
    return JS_EXCEPTION;
  }

  // No buffer argument: return the decoded pending content (non-destructive).
  if (argc < 1 || JS_IsUndefined(argv[0]) || JS_IsNull(argv[0])) {
    if (decoder->is_utf8) {
      return utf8_decode_with_replacement(ctx, decoder->pending_bytes, decoder->pending_length);
    }
    if (decoder->pending_bytes && decoder->pending_length > 0) {
      return JS_NewStringLen(ctx, (const char*)decoder->pending_bytes, decoder->pending_length);
    }
    return JS_NewString(ctx, "");
  }

  const uint8_t* input = NULL;
  size_t input_len = 0;
  int owned = 0;
  if (js_get_decoder_input(ctx, argv[0], &input, &input_len, &owned) != 0 || !input) {
    return JS_ThrowTypeError(ctx, "The \"buffer\" argument must be an instance of Buffer, Uint8Array, or string");
  }

  int32_t start = 0;
  int32_t end = (int32_t)input_len;
  if (argc > 1 && !JS_IsUndefined(argv[1])) {
    JS_ToInt32(ctx, &start, argv[1]);
  }
  if (argc > 2 && !JS_IsUndefined(argv[2])) {
    JS_ToInt32(ctx, &end, argv[2]);
  }
  if (start < 0) {
    start = 0;
  }
  if (end < 0) {
    end = 0;
  }
  if ((size_t)start > input_len) {
    start = (int32_t)input_len;
  }
  if ((size_t)end > input_len) {
    end = (int32_t)input_len;
  }
  if (start > end) {
    start = end;
  }

  const uint8_t* data = input + start;
  size_t len = (size_t)(end - start);

  JSValue result;
  size_t total = decoder->pending_length + len;
  if (total == 0) {
    result = JS_NewString(ctx, "");
  } else {
    uint8_t* combined = (uint8_t*)js_malloc(ctx, total);
    if (!combined) {
      if (owned) {
        js_free(ctx, (void*)input);
      }
      return JS_ThrowOutOfMemory(ctx);
    }
    if (decoder->pending_length > 0) {
      memcpy(combined, decoder->pending_bytes, decoder->pending_length);
    }
    if (len > 0) {
      memcpy(combined + decoder->pending_length, data, len);
    }
    if (decoder->is_utf8) {
      result = utf8_decode_with_replacement(ctx, combined, total);
    } else {
      result = JS_NewStringLen(ctx, (const char*)combined, total);
    }
    js_free(ctx, combined);
  }

  if (owned) {
    js_free(ctx, (void*)input);
  }
  return result;
}

// StringDecoder.prototype.fillLast(buffer)
//
// Treats `buffer` as the final chunk: combines it with any pending bytes and
// returns the fully decoded text (with replacement chars for incomplete
// sequences), clearing the pending state. This mirrors Node.js semantics where
// fillLast() is used to complete the trailing partial character.
static JSValue js_string_decoder_fillLast(JSContext* ctx, JSValueConst this_val, int argc,
                                           JSValueConst* argv) {
  StringDecoder* decoder = (StringDecoder*)JS_GetOpaque2(ctx, this_val, js_string_decoder_class_id);
  if (!decoder) {
    return JS_EXCEPTION;
  }

  const uint8_t* input = NULL;
  size_t input_len = 0;
  int owned = 0;

  if (argc > 0 && !JS_IsUndefined(argv[0]) && !JS_IsNull(argv[0])) {
    if (js_get_decoder_input(ctx, argv[0], &input, &input_len, &owned) != 0 || !input) {
      return JS_ThrowTypeError(ctx, "The \"buffer\" argument must be an instance of Buffer, Uint8Array, or string");
    }
  }

  size_t total = decoder->pending_length + input_len;
  JSValue result;
  if (total == 0) {
    result = JS_NewString(ctx, "");
  } else {
    uint8_t* combined = (uint8_t*)js_malloc(ctx, total);
    if (!combined) {
      if (owned) {
        js_free(ctx, (void*)input);
      }
      return JS_ThrowOutOfMemory(ctx);
    }
    if (decoder->pending_length > 0) {
      memcpy(combined, decoder->pending_bytes, decoder->pending_length);
    }
    if (input_len > 0) {
      memcpy(combined + decoder->pending_length, input, input_len);
    }
    if (decoder->is_utf8) {
      result = utf8_decode_with_replacement(ctx, combined, total);
    } else {
      result = JS_NewStringLen(ctx, (const char*)combined, total);
    }
    js_free(ctx, combined);
  }

  if (owned) {
    js_free(ctx, (void*)input);
  }

  // Clear pending now that the last fragment has been emitted.
  if (decoder->pending_bytes) {
    js_free(ctx, decoder->pending_bytes);
  }
  decoder->pending_bytes = NULL;
  decoder->pending_length = 0;
  decoder->pending_capacity = 0;

  return result;
}

// ---------------------------------------------------------------------------
// Finalizer & class registration
// ---------------------------------------------------------------------------

static void js_string_decoder_finalizer(JSRuntime* rt, JSValue val) {
  StringDecoder* decoder = (StringDecoder*)JS_GetOpaque(val, js_string_decoder_class_id);
  if (!decoder) {
    return;
  }
  JS_SetOpaque(val, NULL);
  if (decoder->pending_bytes) {
    js_free_rt(rt, decoder->pending_bytes);
  }
  if (decoder->encoding) {
    js_free_rt(rt, decoder->encoding);
  }
  js_free_rt(rt, decoder);
}

static void jsrt_string_decoder_init_classes(JSContext* ctx) {
  static bool initialized = false;
  if (initialized) {
    return;
  }
  JS_NewClassID(&js_string_decoder_class_id);
  JS_NewClass(JS_GetRuntime(ctx), js_string_decoder_class_id, &js_string_decoder_class_def);
  initialized = true;
}

// ---------------------------------------------------------------------------
// Module initialization (CommonJS + ESM)
// ---------------------------------------------------------------------------

// CommonJS module factory
JSValue JSRT_InitNodeStringDecoder(JSContext* ctx) {
  // Ensure the class (with its finalizer) is registered before any instance
  // is constructed.
  jsrt_string_decoder_init_classes(ctx);

  JSValue ctor =
      JS_NewCFunction2(ctx, (JSCFunction*)js_string_decoder_ctor, "StringDecoder", 1,
                       JS_CFUNC_constructor, 0);

  JSValue proto = JS_NewObject(ctx);
  JS_SetPropertyStr(ctx, proto, "write", JS_NewCFunction(ctx, js_string_decoder_write, "write", 3));
  JS_SetPropertyStr(ctx, proto, "end", JS_NewCFunction(ctx, js_string_decoder_end, "end", 1));
  JS_SetPropertyStr(ctx, proto, "text", JS_NewCFunction(ctx, js_string_decoder_text, "text", 3));
  JS_SetPropertyStr(ctx, proto, "fillLast", JS_NewCFunction(ctx, js_string_decoder_fillLast, "fillLast", 1));

  // ctor.prototype = proto (ctor takes ownership of proto).
  JS_SetPropertyStr(ctx, ctor, "prototype", proto);
  // The class also uses proto so that instances created via JS_NewObjectClass
  // inherit the methods even when bypassing the JS constructor.
  JS_SetClassProto(ctx, js_string_decoder_class_id, JS_DupValue(ctx, proto));


  // Node.js: require('string_decoder') is the StringDecoder constructor itself,
  // with a self-referential `.StringDecoder` property so both
  // `new require('string_decoder')()` and
  // `new require('string_decoder').StringDecoder()` work.
  JS_SetPropertyStr(ctx, ctor, "StringDecoder", JS_DupValue(ctx, ctor));
  return ctor;
}

// ES module initialization
int js_node_string_decoder_init(JSContext* ctx, JSModuleDef* m) {
  JSValue decoder = JSRT_InitNodeStringDecoder(ctx);

  JS_SetModuleExport(ctx, m, "StringDecoder", JS_DupValue(ctx, decoder));
  // Node's ESM default export for a CJS module is module.exports (the ctor).
  JS_SetModuleExport(ctx, m, "default", decoder);

  return 0;
}
