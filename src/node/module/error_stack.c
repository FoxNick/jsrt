/**
 * @file error_stack.c
 * @brief Error stack trace integration with source maps
 */

#include "error_stack.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "module_api.h"
#include "sourcemap.h"
#include "util/debug.h"

// ============================================================================
// Node.js Error.captureStackTrace Implementation
// ============================================================================

// Global stack trace limit configuration
static int32_t g_stack_trace_limit = 10;

// Forward declarations for CallSite methods
static JSValue js_create_callsite_object(JSContext* ctx, const char* file_name, int line_number, int column_number,
                                         const char* function_name);
static JSValue js_callsite_get_file_name(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_callsite_get_line_number(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_callsite_get_column_number(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_callsite_get_function_name(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_callsite_is_eval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static JSValue js_callsite_get_eval_origin(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);
static bool parse_stack_frame(const char* line, char** file_out, int* line_out, int* col_out);

// CallSite object constructor for Node.js compatibility
static JSValue js_create_callsite_object(JSContext* ctx, const char* file_name, int line_number, int column_number,
                                         const char* function_name) {
  JSValue callsite = JS_NewObject(ctx);

  // Add properties and methods to mimic Node.js CallSite object
  JS_SetPropertyStr(ctx, callsite, "fileName", JS_NewString(ctx, file_name ? file_name : "<anonymous>"));
  JS_SetPropertyStr(ctx, callsite, "lineNumber", JS_NewInt32(ctx, line_number));
  JS_SetPropertyStr(ctx, callsite, "columnNumber", JS_NewInt32(ctx, column_number));
  JS_SetPropertyStr(ctx, callsite, "functionName", JS_NewString(ctx, function_name ? function_name : "<anonymous>"));

  // Add methods that depd library expects
  JSValue getFileName_func = JS_NewCFunction(ctx, js_callsite_get_file_name, "getFileName", 0);
  JS_SetPropertyStr(ctx, callsite, "getFileName", getFileName_func);

  JSValue getLineNumber_func = JS_NewCFunction(ctx, js_callsite_get_line_number, "getLineNumber", 0);
  JS_SetPropertyStr(ctx, callsite, "getLineNumber", getLineNumber_func);

  JSValue getColumnNumber_func = JS_NewCFunction(ctx, js_callsite_get_column_number, "getColumnNumber", 0);
  JS_SetPropertyStr(ctx, callsite, "getColumnNumber", getColumnNumber_func);

  JSValue getFunctionName_func = JS_NewCFunction(ctx, js_callsite_get_function_name, "getFunctionName", 0);
  JS_SetPropertyStr(ctx, callsite, "getFunctionName", getFunctionName_func);

  JSValue isEval_func = JS_NewCFunction(ctx, js_callsite_is_eval, "isEval", 0);
  JS_SetPropertyStr(ctx, callsite, "isEval", isEval_func);

  JSValue getEvalOrigin_func = JS_NewCFunction(ctx, js_callsite_get_eval_origin, "getEvalOrigin", 0);
  JS_SetPropertyStr(ctx, callsite, "getEvalOrigin", getEvalOrigin_func);

  return callsite;
}

// CallSite method implementations
static JSValue js_callsite_get_file_name(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue file_name = JS_GetPropertyStr(ctx, this_val, "fileName");
  return file_name;
}

static JSValue js_callsite_get_line_number(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue line_number = JS_GetPropertyStr(ctx, this_val, "lineNumber");
  return line_number;
}

static JSValue js_callsite_get_column_number(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue column_number = JS_GetPropertyStr(ctx, this_val, "columnNumber");
  return column_number;
}

static JSValue js_callsite_get_function_name(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  JSValue function_name = JS_GetPropertyStr(ctx, this_val, "functionName");
  return function_name;
}

static JSValue js_callsite_is_eval(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Simple implementation - return false for now
  return JS_FALSE;
}

static JSValue js_callsite_get_eval_origin(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Simple implementation - return empty string for now
  return JS_NewString(ctx, "");
}

// Error.captureStackTrace(targetObject, constructorOpt)
static JSValue js_error_capture_stack_trace(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_ThrowTypeError(ctx, "captureStackTrace requires at least 1 argument");
  }

  JSValue target_obj = argv[0];
  if (!JS_IsObject(target_obj)) {
    return JS_ThrowTypeError(ctx, "targetObject must be an object");
  }

  JSRT_Debug("Error.captureStackTrace called on target object");

  // 【turbo/NG 适配修复 2026-12-01】
  // Node.js 的 Error.captureStackTrace(target, ctorOpt) 必须给 target 写一个
  // *字符串* stack。旧实现写入 5 个伪造 CallSite 组成的数组，使 err.stack 类型
  // 变成 Array，pino/JSON 序列化后退化为 "[object Object],[object Object],..."
  // —— 这正是真机日志里 stack 全是 [object Object] 的根源。
  // NG/Bellard 引擎原生 Error().stack 本就是正确的字符串，直接复用：
  //   1) 用原始 Error 构造器 new 一个临时对象，取其原生 stack 字符串；
  //   2) 若传入 constructorOpt，截掉该帧及其之上的帧（Node 语义）；
  //   3) 用 defineOwnProperty 写入字符串（绕过 NG 严格的 stack setter）。
  // JS_DefinePropertyValueStr 成功/失败都消费 stack 引用，不可再 free。
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue original_error = JS_GetPropertyStr(ctx, global, "__OriginalError__");
  JS_FreeValue(ctx, global);

  JSValue stack;
  if (JS_IsFunction(ctx, original_error)) {
    JSValue tmp_err = JS_CallConstructor(ctx, original_error, 0, NULL);
    JS_FreeValue(ctx, original_error);
    if (JS_IsException(tmp_err)) return tmp_err;
    stack = JS_GetPropertyStr(ctx, tmp_err, "stack");
    JS_FreeValue(ctx, tmp_err);
  } else {
    JS_FreeValue(ctx, original_error);
    stack = JS_NewString(ctx, "Error");
  }
  if (JS_IsException(stack)) return stack;

  // 兜底：确保 stack 一定是字符串
  if (!JS_IsString(stack)) {
    JS_FreeValue(ctx, stack);
    stack = JS_NewString(ctx, "Error");
  }

  // constructorOpt: 截掉该帧及其以上的栈帧（Node.js 语义）
  if (argc >= 2 && (JS_IsFunction(ctx, argv[1]) || JS_IsObject(argv[1]))) {
    JSValue name_val = JS_GetPropertyStr(ctx, argv[1], "name");
    const char *name = JS_ToCString(ctx, name_val);
    JS_FreeValue(ctx, name_val);
    if (name && name[0]) {
      const char *stack_str = JS_ToCString(ctx, stack);
      if (stack_str) {
        char pat1[512], pat2[512];
        snprintf(pat1, sizeof(pat1), "    at %s ", name);
        snprintf(pat2, sizeof(pat2), "    at new %s ", name);
        char *cut = strstr((char *)stack_str, pat1);
        if (!cut) cut = strstr((char *)stack_str, pat2);
        char *keep = NULL;
        if (cut) {
          char *nl = strchr(cut, '\n');
          if (nl) keep = nl + 1;
        }
        if (keep) {
          JSValue truncated = JS_NewString(ctx, keep);
          JS_FreeValue(ctx, stack);
          stack = truncated;
        }
        JS_FreeCString(ctx, stack_str);
      }
      JS_FreeCString(ctx, name);
    }
  }

  // 【Node V8 兼容】若用户设置了自定义 Error.prepareStackTrace（如 depd /
  // source-map-support 依赖此机制），则把字符串 stack 解析为 CallSite 数组，
  // 调用 prepareStackTrace(target, callsites)，以其返回值作为最终 stack。
  // QuickJS 原生不触发该回调，这里在 captureStackTrace 内主动模拟其效果。
  JSValue global2 = JS_GetGlobalObject(ctx);
  JSValue error_ctor = JS_GetPropertyStr(ctx, global2, "Error");
  JS_FreeValue(ctx, global2);
  JSValue prep = JS_UNDEFINED;
  if (JS_IsObject(error_ctor)) {
    prep = JS_GetPropertyStr(ctx, error_ctor, "prepareStackTrace");
  }
  JS_FreeValue(ctx, error_ctor);

  if (JS_IsFunction(ctx, prep)) {
    const char *stack_c = JS_ToCString(ctx, stack);
    if (stack_c) {
      JSValue callsites = JS_NewArray(ctx);
      int idx = 0;
      char *line_copy = strdup(stack_c);
      if (line_copy) {
        char *saveptr = NULL;
        char *line = strtok_r(line_copy, "\n", &saveptr);
        while (line) {
          // 去掉行首空白与 "at "
          char *p = line;
          while (*p == ' ' || *p == '\t') p++;
          if (strncmp(p, "at ", 3) == 0) p += 3;
          char *fname = NULL; int lineno = 0, colno = 0;
          if (parse_stack_frame(line, &fname, &lineno, &colno)) {
            // 提取函数名：'at ' 之后到 ' (' 之前
            char fn[256] = "<anonymous>";
            char *atpos = strstr(line, "at ");
            if (atpos) {
              char *fstart = atpos + 3;
              char *paren = strchr(fstart, '(');
              size_t fnlen = paren ? (size_t)(paren - fstart) : 0;
              if (fnlen > 0) {
                if (fnlen > sizeof(fn) - 1) fnlen = sizeof(fn) - 1;
                memcpy(fn, fstart, fnlen);
                fn[fnlen] = '\0';
                // 去尾部空格
                while (fnlen > 0 && fn[fnlen - 1] == ' ') fn[--fnlen] = '\0';
              }
            }
            JSValue cs = js_create_callsite_object(ctx, fname, lineno, colno, fn);
            JS_SetPropertyUint32(ctx, callsites, idx++, cs);
            free(fname);
          }
          line = strtok_r(NULL, "\n", &saveptr);
        }
        free(line_copy);
      }
      JS_FreeCString(ctx, stack_c);

      // 调用 prepareStackTrace(target, callsites)
      JSValue argv_prep[2] = { target_obj, callsites };
      JSValue prepared = JS_Call(ctx, prep, JS_UNDEFINED, 2, argv_prep);
      JS_FreeValue(ctx, callsites);
      if (!JS_IsException(prepared)) {
        JS_FreeValue(ctx, stack);
        stack = prepared;  // prepareStackTrace 的返回值作为最终 stack
      } else {
        JS_FreeValue(ctx, prepared);
      }
    }
  }
  JS_FreeValue(ctx, prep);

  // 写入 stack（own data property）。DefineProperty 成功/失败均消费引用。
  if (JS_DefinePropertyValueStr(ctx, target_obj, "stack", stack,
                                JS_PROP_C_W_E) < 0) {
    return JS_EXCEPTION;
  }

  JSRT_Debug("Stack trace captured and set on target object");
  return JS_UNDEFINED;
}

// Global source map cache reference (set during initialization)
static JSRT_SourceMapCache* g_source_map_cache = NULL;

/**
 * Parse a stack frame line and extract file, line, column
 * Format: "    at funcName (file.js:123:45)"
 * or:     "    at file.js:123:45"
 *
 * @param line Stack frame line
 * @param file_out Output: file path (caller must free)
 * @param line_out Output: line number (1-indexed)
 * @param col_out Output: column number (1-indexed)
 * @return true if parsed successfully
 */
static bool parse_stack_frame(const char* line, char** file_out, int* line_out, int* col_out) {
  if (!line || !file_out || !line_out || !col_out) {
    return false;
  }

  *file_out = NULL;
  *line_out = 0;
  *col_out = 0;

  // Find the opening parenthesis or first colon
  const char* paren = strchr(line, '(');
  const char* start;

  if (paren) {
    // Format: "at funcName (file.js:123:45)"
    start = paren + 1;
  } else {
    // Format: "at file.js:123:45" or "at <anonymous>"
    // Skip "    at "
    start = strstr(line, "at ");
    if (!start) {
      return false;
    }
    start += 3;
    // Skip whitespace
    while (*start == ' ') {
      start++;
    }
  }

  // Skip if it's native or anonymous
  if (strncmp(start, "(native)", 8) == 0 || strncmp(start, "<anonymous>", 11) == 0) {
    return false;
  }

  // Find the last colon (column separator)
  const char* last_colon = strrchr(start, ':');
  if (!last_colon) {
    return false;
  }

  // Find the second-to-last colon (line separator)
  const char* second_last_colon = last_colon - 1;
  while (second_last_colon > start && *second_last_colon != ':') {
    second_last_colon--;
  }
  if (*second_last_colon != ':') {
    return false;
  }

  // Extract column (between last_colon and end or ')')
  const char* col_start = last_colon + 1;
  *col_out = atoi(col_start);

  // Extract line (between second_last_colon and last_colon)
  const char* line_start = second_last_colon + 1;
  *line_out = atoi(line_start);

  // Extract file (from start to second_last_colon)
  size_t file_len = second_last_colon - start;
  *file_out = (char*)malloc(file_len + 1);
  if (!*file_out) {
    return false;
  }
  memcpy(*file_out, start, file_len);
  (*file_out)[file_len] = '\0';

  return true;
}

/**
 * Check if a file path should be filtered based on configuration
 *
 * @param cache Source map cache
 * @param file_path File path
 * @return true if should be filtered (skip source mapping)
 */
static bool should_filter_file(JSRT_SourceMapCache* cache, const char* file_path) {
  if (!cache || !file_path) {
    return false;
  }

  bool enabled, node_modules, generated_code;
  jsrt_source_map_cache_get_config(cache, &enabled, &node_modules, &generated_code);

  // Filter node_modules if disabled
  if (!node_modules && strstr(file_path, "node_modules")) {
    return true;
  }

  // Filter eval/Function code if disabled
  if (!generated_code && (strstr(file_path, "<eval>") || strstr(file_path, "<anonymous>"))) {
    return true;
  }

  return false;
}

/**
 * Transform a single stack frame using source maps
 *
 * @param ctx QuickJS context
 * @param cache Source map cache
 * @param line Original stack frame line
 * @return Transformed line or original if no mapping found
 */
static char* transform_stack_frame(JSContext* ctx, JSRT_SourceMapCache* cache, const char* line) {
  if (!ctx || !cache || !line) {
    return strdup(line ? line : "");
  }

  // Parse the stack frame
  char* file = NULL;
  int line_num = 0;
  int col_num = 0;

  if (!parse_stack_frame(line, &file, &line_num, &col_num)) {
    // Cannot parse, return original
    return strdup(line);
  }

  // Check if file should be filtered
  if (should_filter_file(cache, file)) {
    free(file);
    return strdup(line);
  }

  // Look up source map
  JSValue source_map = jsrt_find_source_map(ctx, cache, file);
  if (JS_IsUndefined(source_map)) {
    // No source map found, return original
    free(file);
    return strdup(line);
  }

  // Call findOrigin(line, column)
  JSValue argv[2];
  argv[0] = JS_NewInt32(ctx, line_num);
  argv[1] = JS_NewInt32(ctx, col_num);

  JSValue origin = JS_GetPropertyStr(ctx, source_map, "findOrigin");
  if (JS_IsFunction(ctx, origin)) {
    JSValue result = JS_Call(ctx, origin, source_map, 2, argv);
    JS_FreeValue(ctx, origin);

    if (!JS_IsException(result) && JS_IsObject(result)) {
      // Extract original position
      JSValue file_name_val = JS_GetPropertyStr(ctx, result, "fileName");
      JSValue line_number_val = JS_GetPropertyStr(ctx, result, "lineNumber");
      JSValue column_number_val = JS_GetPropertyStr(ctx, result, "columnNumber");

      const char* original_file = JS_ToCString(ctx, file_name_val);
      int32_t original_line = 0;
      int32_t original_col = 0;
      JS_ToInt32(ctx, &original_line, line_number_val);
      JS_ToInt32(ctx, &original_col, column_number_val);

      // Build transformed line
      // Extract function name from original line
      const char* at_pos = strstr(line, "at ");
      const char* paren_pos = strchr(line, '(');
      char func_name[256] = {0};

      if (at_pos && paren_pos && paren_pos > at_pos) {
        size_t func_len = paren_pos - (at_pos + 3);
        if (func_len > 255) {
          func_len = 255;  // Leave space for null terminator
        }
        memcpy(func_name, at_pos + 3, func_len);
        // Always null-terminate the string
        func_name[func_len] = '\0';
        // Trim trailing space
        while (func_len > 0 && func_name[func_len - 1] == ' ') {
          func_name[--func_len] = '\0';
        }
      }

      // Build new line
      char* new_line = (char*)malloc(1024);
      if (new_line) {
        if (func_name[0]) {
          snprintf(new_line, 1024, "    at %s (%s:%d:%d)", func_name, original_file, original_line, original_col);
        } else {
          snprintf(new_line, 1024, "    at %s:%d:%d", original_file, original_line, original_col);
        }
      }

      JS_FreeCString(ctx, original_file);
      JS_FreeValue(ctx, file_name_val);
      JS_FreeValue(ctx, line_number_val);
      JS_FreeValue(ctx, column_number_val);
      JS_FreeValue(ctx, result);
      JS_FreeValue(ctx, source_map);
      free(file);

      return new_line ? new_line : strdup(line);
    }

    JS_FreeValue(ctx, result);
  } else {
    JS_FreeValue(ctx, origin);
  }

  JS_FreeValue(ctx, source_map);
  free(file);
  return strdup(line);
}

/**
 * Transform error stack trace using source maps
 */
JSValue jsrt_transform_error_stack(JSContext* ctx, JSRT_SourceMapCache* cache, const char* original_stack) {
  if (!ctx || !cache || !original_stack) {
    return JS_NewString(ctx, original_stack ? original_stack : "");
  }

  // Check if source maps are enabled
  bool enabled, node_modules, generated_code;
  jsrt_source_map_cache_get_config(cache, &enabled, &node_modules, &generated_code);

  if (!enabled) {
    return JS_NewString(ctx, original_stack);
  }

  // Split stack into lines
  size_t stack_len = strlen(original_stack);
  char* stack_copy = strdup(original_stack);
  if (!stack_copy) {
    return JS_NewString(ctx, original_stack);
  }

  // Build transformed stack with generous buffer
  size_t result_capacity = stack_len * 4 + 4096;  // Extra space for transformations
  char* result = (char*)malloc(result_capacity);
  if (!result) {
    free(stack_copy);
    return JS_NewString(ctx, original_stack);
  }
  result[0] = '\0';
  size_t result_len = 0;

  // Process each line
  char* saveptr = NULL;
  char* line = strtok_r(stack_copy, "\n", &saveptr);
  while (line) {
    char* to_append = NULL;
    bool should_free = false;

    if (strstr(line, "    at ")) {
      // This is a stack frame line, try to transform it
      to_append = transform_stack_frame(ctx, cache, line);
      should_free = true;
    } else {
      // Not a stack frame (e.g., error message), keep as-is
      to_append = line;
      should_free = false;
    }

    // Append with bounds checking
    if (to_append) {
      size_t append_len = strlen(to_append);
      if (result_len + append_len + 2 < result_capacity) {  // +2 for \n and \0
        memcpy(result + result_len, to_append, append_len);
        result_len += append_len;
        result[result_len++] = '\n';
        result[result_len] = '\0';
      }

      if (should_free) {
        free(to_append);
      }
    }

    line = strtok_r(NULL, "\n", &saveptr);
  }

  free(stack_copy);

  JSValue result_val = JS_NewString(ctx, result);
  free(result);
  return result_val;
}

/**
 * Wrapper Error constructor that transforms stack traces
 * Calls original Error constructor, then transforms the stack using source maps
 */
static JSValue jsrt_error_wrapper(JSContext* ctx, JSValueConst new_target, int argc, JSValueConst* argv) {
  // Get the original Error constructor
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue original_error = JS_GetPropertyStr(ctx, global, "__OriginalError__");
  JS_FreeValue(ctx, global);

  if (!JS_IsFunction(ctx, original_error)) {
    JS_FreeValue(ctx, original_error);
    return JS_ThrowTypeError(ctx, "Original Error constructor not found");
  }

  // Call the original Error constructor, forwarding new.target.  When a
  // subclass does `super()` (e.g. `class DataError extends Error`), new_target
  // is the derived constructor; constructing with the base Error as new.target
  // loses the derived prototype and makes `x instanceof DataError` false.
  // JS_CallConstructor2 preserves new.target so the prototype chain is correct
  // (standard Node behaviour).  When called as a plain function Error(msg),
  // new_target is undefined and we fall back to the normal constructor call.
  JSValue error_obj;
  if (JS_IsUndefined(new_target)) {
    error_obj = JS_CallConstructor(ctx, original_error, argc, argv);
  } else {
    error_obj = JS_CallConstructor2(ctx, original_error, new_target, argc, argv);
  }

  JS_FreeValue(ctx, original_error);

  if (JS_IsException(error_obj)) {
    return error_obj;
  }

  // Transform the stack if source maps are enabled
  if (g_source_map_cache) {
    bool enabled = false, node_modules = false, generated_code = false;
    jsrt_source_map_cache_get_config(g_source_map_cache, &enabled, &node_modules, &generated_code);

    if (enabled) {
      // Get the current stack
      JSValue stack_val = JS_GetPropertyStr(ctx, error_obj, "stack");
      if (!JS_IsUndefined(stack_val) && !JS_IsException(stack_val)) {
        const char* stack_str = JS_ToCString(ctx, stack_val);
        if (stack_str) {
          // Transform the stack
          JSValue transformed = jsrt_transform_error_stack(ctx, g_source_map_cache, stack_str);

          // Replace the stack property
          JS_SetPropertyStr(ctx, error_obj, "stack", transformed);

          JS_FreeCString(ctx, stack_str);
        }
      }
      JS_FreeValue(ctx, stack_val);
    }
  }

  return error_obj;
}

/**
 * Initialize error stack integration
 */
bool jsrt_error_stack_init(JSContext* ctx, JSRT_SourceMapCache* cache) {
  if (!ctx || !cache) {
    return false;
  }

  g_source_map_cache = cache;

  // Get the global object
  JSValue global = JS_GetGlobalObject(ctx);

  // Get the original Error constructor
  JSValue original_error = JS_GetPropertyStr(ctx, global, "Error");
  if (!JS_IsFunction(ctx, original_error)) {
    JS_FreeValue(ctx, original_error);
    JS_FreeValue(ctx, global);
    return false;
  }

  // Save the original Error constructor
  JS_SetPropertyStr(ctx, global, "__OriginalError__", JS_DupValue(ctx, original_error));

  // Create wrapper Error constructor
  JSValue wrapper = JS_NewCFunction2(ctx, jsrt_error_wrapper, "Error", 1, JS_CFUNC_constructor, 0);

  // Copy properties from original Error to wrapper
  JSValue error_proto = JS_GetPropertyStr(ctx, original_error, "prototype");
  JS_SetPropertyStr(ctx, wrapper, "prototype", error_proto);

  // Add missing Node.js Error methods
  JSValue capture_stack_trace_func = JS_NewCFunction(ctx, js_error_capture_stack_trace, "captureStackTrace", 2);
  JS_SetPropertyStr(ctx, wrapper, "captureStackTrace", capture_stack_trace_func);

  JSValue stack_trace_limit_val = JS_NewInt32(ctx, 10);
  JS_SetPropertyStr(ctx, wrapper, "stackTraceLimit", stack_trace_limit_val);
  JS_FreeValue(ctx, stack_trace_limit_val);

  // Replace global Error with wrapper
  JS_SetPropertyStr(ctx, global, "Error", wrapper);

  JS_FreeValue(ctx, original_error);
  JS_FreeValue(ctx, global);

  JSRT_Debug("Error stack integration initialized with source map support");

  return true;
}
