#include "fs_common.h"
#include "../../util/jsutils.h"

// Binary input extraction for Buffer / TypedArray / DataView / ArrayBuffer is
// handled by the shared jsrt_typed_array_data helper (src/util/jsutils.c),
// which correctly honours byteOffset. The previous local get_buffer_data_fs
// helper already handled byteOffset but is replaced here for consistency.

// fs.readFileSync(path[, options])
JSValue js_fs_read_file_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "path is required");
  }

  const char* path = JS_ToCString(ctx, argv[0]);
  if (!path) {
    return JS_EXCEPTION;
  }

  FILE* file = fopen(path, "rb");
  if (!file) {
    JSValue error = create_fs_error(ctx, errno, "open", path);
    JS_FreeCString(ctx, path);
    return JS_Throw(ctx, error);
  }

  // Get file size
  fseek(file, 0, SEEK_END);
  long size = ftell(file);
  fseek(file, 0, SEEK_SET);

  if (size < 0) {
    fclose(file);
    JSValue error = create_fs_error(ctx, errno, "stat", path);
    JS_FreeCString(ctx, path);
    return JS_Throw(ctx, error);
  }
  /* Guard against a corrupted/huge ftell result overflowing size+1 and
   * triggering a giant malloc (ASan allocation-size-too-big / OOM abort).
   * Cap at 2 GiB, well above any file this embedder reasonably reads; larger
   * files get a clean EFBIG error instead of a crash. */
  if (size > 2147483647L) {
    fclose(file);
    JS_FreeCString(ctx, path);
    JSValue error = JS_NewError(ctx);
    JS_SetPropertyStr(ctx, error, "message", JS_NewString(ctx, "file too large"));
    JS_SetPropertyStr(ctx, error, "code", JS_NewString(ctx, "EFBIG"));
    return JS_Throw(ctx, error);
  }

  /*
   * Read the content.
   *
   * ftell() is not a reliable length for pseudo-files: /proc/self/status and
   * friends report st_size == 0 even though they stream real content, so a
   * straight fread(buffer, 1, size) returned an empty file. Node reads until
   * EOF in that case. Read in chunks until EOF so both regular files and
   * size-0 pseudo-files come back with their real contents.
   */
  char* buffer = NULL;
  size_t read_size = 0;
  size_t capacity = 0;

  if (size > 0) {
    capacity = (size_t)size + 1;
    buffer = malloc(capacity);
    if (!buffer) {
      fclose(file);
      JS_FreeCString(ctx, path);
      return JS_ThrowOutOfMemory(ctx);
    }
    read_size = fread(buffer, 1, (size_t)size, file);
    if (read_size != (size_t)size) {
      free(buffer);
      JSValue error = create_fs_error(ctx, errno, "read", path);
      JS_FreeCString(ctx, path);
      return JS_Throw(ctx, error);
    }
  }

  /*
   * Content beyond the reported size (pseudo-files) is drained by this loop.
   * For a regular file the first fread already consumed everything, so the
   * loop exits immediately on the EOF read.
   */
  for (;;) {
    if (read_size + 4096 + 1 > capacity) {
      size_t new_capacity = capacity ? capacity * 2 : 4096 + 1;
      while (new_capacity < read_size + 4096 + 1) new_capacity *= 2;
      char* grown = realloc(buffer, new_capacity);
      if (!grown) {
        free(buffer);
        fclose(file);
        JS_FreeCString(ctx, path);
        return JS_ThrowOutOfMemory(ctx);
      }
      buffer = grown;
      capacity = new_capacity;
    }
    size_t chunk = fread(buffer + read_size, 1, 4096, file);
    read_size += chunk;
    if (chunk < 4096) {
      if (ferror(file)) {
        free(buffer);
        fclose(file);
        JSValue error = create_fs_error(ctx, errno, "read", path);
        JS_FreeCString(ctx, path);
        return JS_Throw(ctx, error);
      }
      break;
    }
  }
  fclose(file);

  if (!buffer) {
    /* Empty file: allocate one byte so the NUL terminator below is valid. */
    buffer = malloc(1);
    if (!buffer) {
      JS_FreeCString(ctx, path);
      return JS_ThrowOutOfMemory(ctx);
    }
  }
  buffer[read_size] = '\0';
  size = (long)read_size;

  // Check encoding option - default is to return Buffer
  bool return_string = false;
  if (argc >= 2 && JS_IsObject(argv[1]) && !JS_IsNull(argv[1])) {
    JSValue encoding = JS_GetPropertyStr(ctx, argv[1], "encoding");
    if (!JS_IsUndefined(encoding) && !JS_IsNull(encoding)) {
      const char* encoding_str = JS_ToCString(ctx, encoding);
      if (encoding_str) {
        // Normalize: accept utf8, utf-8, UTF8, UTF-8, etc.
        if (strcasecmp(encoding_str, "utf8") == 0 || strcasecmp(encoding_str, "utf-8") == 0) {
          return_string = true;
        }
        JS_FreeCString(ctx, encoding_str);
      }
    }
    JS_FreeValue(ctx, encoding);
  } else if (argc >= 2 && JS_IsString(argv[1])) {
    // Second argument is encoding string directly
    const char* encoding_str = JS_ToCString(ctx, argv[1]);
    if (encoding_str) {
      if (strcasecmp(encoding_str, "utf8") == 0 || strcasecmp(encoding_str, "utf-8") == 0) {
        return_string = true;
      }
      JS_FreeCString(ctx, encoding_str);
    }
  }

  JS_FreeCString(ctx, path);

  JSValue result;
  if (return_string) {
    result = JS_NewString(ctx, buffer);
  } else {
    // Default: return Buffer
    result = create_buffer_from_data(ctx, (const uint8_t*)buffer, size);
  }

  free(buffer);
  return result;
}

// fs.writeFileSync(file, data[, options])
JSValue js_fs_write_file_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "file and data are required");
  }

  const char* file_path = JS_ToCString(ctx, argv[0]);
  if (!file_path) {
    return JS_EXCEPTION;
  }

  // Get data to write
  size_t data_size;
  const char* data;
  bool is_string = false;

  if (JS_IsString(argv[1])) {
    data = JS_ToCStringLen(ctx, &data_size, argv[1]);
    if (!data) {
      JS_FreeCString(ctx, file_path);
      return JS_EXCEPTION;
    }
    is_string = true;
  } else {
    // Try to get as Buffer or TypedArray
    jsrt_str_t buf_view;
    if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &buf_view))) {
      JS_FreeCString(ctx, file_path);
      return JS_ThrowTypeError(ctx, "data must be string, Buffer, or TypedArray");
    }
    data_size = buf_view.length;
    data = (const char*)buf_view.start;
  }

  FILE* file = fopen(file_path, "wb");
  if (!file) {
    JSValue error = create_fs_error(ctx, errno, "open", file_path);
    JS_FreeCString(ctx, file_path);
    if (is_string) {
      JS_FreeCString(ctx, data);
    }
    return JS_Throw(ctx, error);
  }

  size_t written = fwrite(data, 1, data_size, file);
  fclose(file);

  if (written != data_size) {
    JSValue error = create_fs_error(ctx, errno, "write", file_path);
    JS_FreeCString(ctx, file_path);
    if (is_string) {
      JS_FreeCString(ctx, data);
    }
    return JS_Throw(ctx, error);
  }

  JS_FreeCString(ctx, file_path);
  if (is_string) {
    JS_FreeCString(ctx, data);
  }

  return JS_UNDEFINED;
}

// fs.appendFileSync(path, data[, options])
JSValue js_fs_append_file_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_ThrowTypeError(ctx, "path and data are required");
  }

  const char* path = JS_ToCString(ctx, argv[0]);
  if (!path) {
    return JS_EXCEPTION;
  }

  // Get data to append
  size_t data_size;
  const char* data;
  bool is_string = false;

  if (JS_IsString(argv[1])) {
    data = JS_ToCStringLen(ctx, &data_size, argv[1]);
    if (!data) {
      JS_FreeCString(ctx, path);
      return JS_EXCEPTION;
    }
    is_string = true;
  } else {
    // Try to get as Buffer or TypedArray
    jsrt_str_t buf_view;
    if (JS_IsException(jsrt_typed_array_data(ctx, argv[1], &buf_view))) {
      JS_FreeCString(ctx, path);
      return JS_ThrowTypeError(ctx, "data must be string, Buffer, or TypedArray");
    }
    data_size = buf_view.length;
    data = (const char*)buf_view.start;
  }

  FILE* file = fopen(path, "ab");
  if (!file) {
    JSValue error = create_fs_error(ctx, errno, "open", path);
    JS_FreeCString(ctx, path);
    if (is_string) {
      JS_FreeCString(ctx, data);
    }
    return JS_Throw(ctx, error);
  }

  size_t written = fwrite(data, 1, data_size, file);
  fclose(file);

  if (written != data_size) {
    JSValue error = create_fs_error(ctx, errno, "write", path);
    JS_FreeCString(ctx, path);
    if (is_string) {
      JS_FreeCString(ctx, data);
    }
    return JS_Throw(ctx, error);
  }

  JS_FreeCString(ctx, path);
  if (is_string) {
    JS_FreeCString(ctx, data);
  }

  return JS_UNDEFINED;
}

// fs.existsSync(path)
JSValue js_fs_exists_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "path is required");
  }

  const char* path = JS_ToCString(ctx, argv[0]);
  if (!path) {
    return JS_EXCEPTION;
  }

  int result = access(path, F_OK);
  JS_FreeCString(ctx, path);

  return JS_NewBool(ctx, result == 0);
}

// fs.exists(path, callback) — deprecated callback API, always calls back with a boolean.
JSValue js_fs_exists(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue cb = (argc > 1) ? argv[1] : JS_UNDEFINED;
  if (!JS_IsFunction(ctx, cb)) return JS_UNDEFINED;
  int exists = 0;
  if (argc >= 1) {
    const char* path = JS_ToCString(ctx, argv[0]);
    if (path) { exists = (access(path, F_OK) == 0); JS_FreeCString(ctx, path); }
  }
  JSValue arg = JS_NewBool(ctx, exists);
  JSValue ret = JS_Call(ctx, cb, JS_UNDEFINED, 1, &arg);
  JS_FreeValue(ctx, ret);
  JS_FreeValue(ctx, arg);
  return JS_UNDEFINED;
}

// fs.unlinkSync(path)
JSValue js_fs_unlink_sync(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "path is required");
  }

  const char* path = JS_ToCString(ctx, argv[0]);
  if (!path) {
    return JS_EXCEPTION;
  }

  if (unlink(path) < 0) {
    JSValue error = create_fs_error(ctx, errno, "unlink", path);
    JS_FreeCString(ctx, path);
    return JS_Throw(ctx, error);
  }

  JS_FreeCString(ctx, path);
  return JS_UNDEFINED;
}