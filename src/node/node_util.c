#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "node_modules.h"
#include "node_inspect_js.h"
#include "node_util_extra_js.h"
#include "../util/jsutils.h"

// Forward declarations
static JSValue js_util_inspect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv);

// util.format() implementation - Node.js-compatible formatting with %s, %d, %j placeholders
static JSValue js_util_format(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_NewString(ctx, "");
  }

  const char* format = JS_ToCString(ctx, argv[0]);
  if (!format)
    return JS_EXCEPTION;

  size_t format_len = strlen(format);
  size_t result_capacity = format_len * 2 + 1024;  // Start with generous buffer
  char* result = malloc(result_capacity);
  if (!result) {
    JS_FreeCString(ctx, format);
    JS_ThrowOutOfMemory(ctx);
    return JS_EXCEPTION;
  }

  size_t result_pos = 0;
  int arg_index = 1;

  for (size_t i = 0; i < format_len; i++) {
    if (format[i] == '%' && i + 1 < format_len) {
      char placeholder = format[i + 1];

      // Handle %% escape immediately
      if (placeholder == '%') {
        if (result_pos >= result_capacity - 1) {
          result_capacity *= 2;
          char* grown = realloc(result, result_capacity);
          if (!grown) {
            free(result);
            JS_FreeCString(ctx, format);
            JS_ThrowOutOfMemory(ctx);
            return JS_EXCEPTION;
          }
          result = grown;
        }
        result[result_pos++] = '%';
        i++;  // Skip the second %
        continue;
      }

      // For other placeholders, check if we have arguments
      if (arg_index >= argc) {
        // No more arguments, treat as literal. Ensure room for BOTH chars
        // before writing (the old code wrote '%' before checking capacity).
        if (result_pos + 2 >= result_capacity) {
          result_capacity *= 2;
          char* grown = realloc(result, result_capacity);
          if (!grown) {
            free(result);
            JS_FreeCString(ctx, format);
            JS_ThrowOutOfMemory(ctx);
            return JS_EXCEPTION;
          }
          result = grown;
        }
        result[result_pos++] = '%';
        result[result_pos++] = placeholder;
        i++;
        continue;
      }

      const char* replacement = NULL;
      char* temp_str = NULL;
      bool should_free = false;

      switch (placeholder) {
        case 's': {  // String placeholder
          replacement = JS_ToCString(ctx, argv[arg_index]);
          should_free = true;
          break;
        }
        case 'd':    // Number placeholder (integer)
        case 'i': {  // Integer placeholder (same as %d)
          double num;
          if (JS_ToFloat64(ctx, &num, argv[arg_index]) == 0) {
            temp_str = malloc(32);
            snprintf(temp_str, 32, "%.0f", num);
            replacement = temp_str;
            should_free = true;
          } else {
            replacement = "NaN";
          }
          break;
        }
        case 'f': {  // Floating point placeholder
          double num;
          if (JS_ToFloat64(ctx, &num, argv[arg_index]) == 0) {
            temp_str = malloc(64);
            snprintf(temp_str, 64, "%f", num);
            replacement = temp_str;
            should_free = true;
          } else {
            replacement = "NaN";
          }
          break;
        }
        case 'j': {  // JSON placeholder
          // Engine-native JSON.stringify (no replacer/space), identical to
          // JSON.stringify(value). Avoids global lookups + JS_Call and is
          // immune to monkey-patching of global JSON (Node-internal behavior).
          JSValue json_result = JS_JSONStringify(ctx, argv[arg_index], JS_UNDEFINED, JS_UNDEFINED);
          if (!JS_IsException(json_result)) {
            replacement = JS_ToCString(ctx, json_result);
            should_free = true;
          } else {
            JSValue exc = JS_GetException(ctx);
            JS_FreeValue(ctx, exc);
          }
          JS_FreeValue(ctx, json_result);
          break;
        }
        case 'o':    // Object placeholder (util.inspect without options)
        case 'O': {  // Object placeholder (util.inspect with options)
          // Use util.inspect() for object formatting
          JSValue inspect_args[1] = {argv[arg_index]};
          JSValue inspect_result = js_util_inspect(ctx, JS_UNDEFINED, 1, inspect_args);
          if (!JS_IsException(inspect_result)) {
            replacement = JS_ToCString(ctx, inspect_result);
            should_free = true;
            JS_FreeValue(ctx, inspect_result);
          }
          break;
        }
        default: {
          // Unknown placeholder, treat as literal
          result[result_pos++] = '%';
          result[result_pos++] = placeholder;
          i++;  // Skip the placeholder char
          continue;
        }
      }

      if (replacement) {
        size_t repl_len = strlen(replacement);
        // Ensure we have enough space
        while (result_pos + repl_len >= result_capacity) {
          result_capacity *= 2;
          char* grown = realloc(result, result_capacity);
          if (!grown) {
            free(result);
            if (should_free) {
              if (temp_str)
                free(temp_str);
              else
                JS_FreeCString(ctx, replacement);
            }
            JS_FreeCString(ctx, format);
            JS_ThrowOutOfMemory(ctx);
            return JS_EXCEPTION;
          }
          result = grown;
        }

        strcpy(result + result_pos, replacement);
        result_pos += repl_len;

        if (should_free) {
          if (temp_str) {
            free(temp_str);
          } else {
            JS_FreeCString(ctx, replacement);
          }
        }
      }

      i++;  // Skip the placeholder character
      arg_index++;
    } else {
      // Regular character
      if (result_pos >= result_capacity - 1) {
        result_capacity *= 2;
        char* grown = realloc(result, result_capacity);
        if (!grown) {
          free(result);
          JS_FreeCString(ctx, format);
          JS_ThrowOutOfMemory(ctx);
          return JS_EXCEPTION;
        }
        result = grown;
      }
      result[result_pos++] = format[i];
    }
  }

  // Append any remaining arguments with spaces (Node.js behavior)
  for (int i = arg_index; i < argc; i++) {
    const char* arg_str = JS_ToCString(ctx, argv[i]);
    if (arg_str) {
      size_t arg_len = strlen(arg_str);
      // Ensure space for " " + arg + null terminator
      while (result_pos + arg_len + 2 >= result_capacity) {
        result_capacity *= 2;
        char* grown = realloc(result, result_capacity);
        if (!grown) {
          free(result);
          JS_FreeCString(ctx, arg_str);
          JS_FreeCString(ctx, format);
          JS_ThrowOutOfMemory(ctx);
          return JS_EXCEPTION;
        }
        result = grown;
      }

      result[result_pos++] = ' ';
      strcpy(result + result_pos, arg_str);
      result_pos += arg_len;
      JS_FreeCString(ctx, arg_str);
    }
  }

  result[result_pos] = '\0';

  JSValue ret = JS_NewString(ctx, result);
  free(result);
  JS_FreeCString(ctx, format);
  return ret;
}

// util.formatWithOptions() implementation - format with custom inspect options
static JSValue js_util_format_with_options(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_NewString(ctx, "");
  }

  // First argument is the inspectOptions object
  JSValue inspect_options = argv[0];

  // Remaining arguments are passed to format()
  // We need to call format with the remaining arguments
  int format_argc = argc - 1;
  JSValueConst* format_argv = &argv[1];

  // For now, we'll just call the regular format() function
  // In the future, we can pass inspect_options to inspect() when used with %o/%O
  return js_util_format(ctx, this_val, format_argc, format_argv);
}

// util.inspect() implementation - object inspection
static JSValue js_util_inspect(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_NewString(ctx, "undefined");
  }

  // [node-compat] Node-style compact inspect: { a: 1, b: [ 1, 2 ] } (single line,
  // unquoted identifier keys, single-quoted strings). Use embedded JS formatter.
  // Compile once and cache: the previous code re-eval'd this 2KB source on every
  // call, spending ~55us/call mostly in the lexer/parser instead of formatting.
  JSValue fn = jsrt_cached_fn(ctx, "inspect", JSRT_INSPECT_JS,
                              strlen(JSRT_INSPECT_JS), "node:util.inspect");
  if (JS_IsException(fn)) return fn;
  // Forward the options object (2nd arg) so depth / maxArrayLength work.
  int nargs = argc > 1 ? 2 : 1;
  JSValue result = JS_Call(ctx, fn, JS_UNDEFINED, nargs, argv);
  JS_FreeValue(ctx, fn);
  return result;
}

// util.isArray() implementation
static JSValue js_util_is_array(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsArray(ctx, argv[0]));
}

// util.isObject() implementation
static JSValue js_util_is_object(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  JSValue val = argv[0];
  return JS_NewBool(ctx, JS_IsObject(val) && !JS_IsArray(ctx, val) && !JS_IsFunction(ctx, val));
}

// util.isString() implementation
static JSValue js_util_is_string(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsString(argv[0]));
}

// util.isNumber() implementation
static JSValue js_util_is_number(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsNumber(argv[0]));
}

// util.isBoolean() implementation
static JSValue js_util_is_boolean(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsBool(argv[0]));
}

// util.isFunction() implementation
static JSValue js_util_is_function(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsFunction(ctx, argv[0]));
}

// util.isNull() implementation
static JSValue js_util_is_null(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsNull(argv[0]));
}

// util.isUndefined() implementation
static JSValue js_util_is_undefined(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_TRUE;  // No argument means undefined
  }
  return JS_NewBool(ctx, JS_IsUndefined(argv[0]));
}

// util.promisify() implementation - converts callback-style function to promise
static JSValue js_util_promisify(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "util.promisify requires a function argument");
  }

  if (!JS_IsFunction(ctx, argv[0])) {
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "util.promisify argument must be a function");
  }

  // Create wrapper function that returns a Promise
  JSValue original_fn = argv[0];

  // Node.js standard: if the function defines util.promisify.custom
  // (Symbol.for('nodejs.util.promisify.custom')), use that implementation
  // instead of the generic callback wrapper. This is how exec/execFile
  // return { stdout, stderr } instead of a bare [stdout, stderr] array.
  {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue symbol_ctor = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue sym_for = JS_GetPropertyStr(ctx, symbol_ctor, "for");
    if (JS_IsFunction(ctx, sym_for)) {
      JSValue key = JS_NewString(ctx, "nodejs.util.promisify.custom");
      JSValue custom_sym = JS_Call(ctx, sym_for, symbol_ctor, 1, &key);
      JS_FreeValue(ctx, key);
      if (!JS_IsException(custom_sym)) {
        JSAtom custom_atom = JS_ValueToAtom(ctx, custom_sym);
        JSValue custom_fn = JS_GetProperty(ctx, original_fn, custom_atom);
        JS_FreeAtom(ctx, custom_atom);
        JS_FreeValue(ctx, custom_sym);
        if (JS_IsFunction(ctx, custom_fn)) {
          JS_FreeValue(ctx, sym_for);
          JS_FreeValue(ctx, symbol_ctor);
          JS_FreeValue(ctx, global);
          return custom_fn;  // caller takes ownership
        }
        JS_FreeValue(ctx, custom_fn);
      } else {
        JS_FreeValue(ctx, custom_sym);
      }
    }
    JS_FreeValue(ctx, sym_for);
    JS_FreeValue(ctx, symbol_ctor);
    JS_FreeValue(ctx, global);
  }

  // Create a wrapper function using JavaScript
  const char* wrapper_code =
      "(function(original) {"
      "  return function(...args) {"
      "    return new Promise((resolve, reject) => {"
      "      args.push((err, ...results) => {"
      "        if (err) reject(err);"
      "        else resolve(results.length <= 1 ? results[0] : results);"
      "      });"
      "      try {"
      "        original.apply(this, args);"
      "      } catch (e) {"
      "        reject(e);"
      "      }"
      "    });"
      "  };"
      "})";

  JSValue wrapper_factory = jsrt_cached_fn(ctx, "util_promisify", wrapper_code, strlen(wrapper_code), "<util.promisify>");
  if (JS_IsException(wrapper_factory)) {
    return JS_EXCEPTION;
  }

  JSValue wrapper = JS_Call(ctx, wrapper_factory, JS_UNDEFINED, 1, &original_fn);
  JS_FreeValue(ctx, wrapper_factory);

  return wrapper;
}

// util.callbackify() implementation - converts async function to callback style
static JSValue js_util_callbackify(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "util.callbackify requires a function argument");
  }

  if (!JS_IsFunction(ctx, argv[0])) {
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "util.callbackify argument must be a function");
  }

  JSValue original_fn = argv[0];

  // Create a wrapper function using JavaScript
  const char* wrapper_code =
      "(function(original) {"
      "  return function(...args) {"
      "    const callback = args.pop();"
      "    if (typeof callback !== 'function') {"
      "      throw new TypeError('The last argument must be a callback function');"
      "    }"
      "    original.apply(this, args).then("
      "      (result) => callback(null, result),"
      "      (err) => callback(err)"
      "    );"
      "  };"
      "})";

  JSValue wrapper_factory = jsrt_cached_fn(ctx, "util_callbackify", wrapper_code, strlen(wrapper_code), "<util.callbackify>");
  if (JS_IsException(wrapper_factory)) {
    return JS_EXCEPTION;
  }

  JSValue wrapper = JS_Call(ctx, wrapper_factory, JS_UNDEFINED, 1, &original_fn);
  JS_FreeValue(ctx, wrapper_factory);

  return wrapper;
}

// util.deprecate() implementation - mark function as deprecated
static JSValue js_util_deprecate(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  // Node allows util.deprecate(fn) with an omitted/empty message.
  if (argc < 1) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "util.deprecate requires a function argument");
  }

  if (!JS_IsFunction(ctx, argv[0])) {
    return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "First argument must be a function");
  }

  JSValue original_fn = argv[0];
  const char* message = (argc >= 2) ? JS_ToCString(ctx, argv[1]) : NULL;
  int message_owned = (message != NULL);
  if (!message) {
    message = "Deprecated";  // static literal: must NOT be JS_FreeCString'd
  }

  // Create deprecation code (extract code parameter if provided)
  const char* code = "DEP0000";
  if (argc > 2 && JS_IsString(argv[2])) {
    code = JS_ToCString(ctx, argv[2]);
  }

  // Create wrapper that emits warning on first call
  char wrapper_code[1024];
  snprintf(wrapper_code, sizeof(wrapper_code),
           "(function(fn, msg, code) {"
           "  let warned = false;"
           "  return function(...args) {"
           "    if (!warned) {"
           "      warned = true;"
           "      console.warn('[' + code + '] DeprecationWarning: ' + msg);"
           "    }"
           "    return fn.apply(this, args);"
           "  };"
           "})");

  JSValue wrapper_factory = jsrt_cached_fn(ctx, "util_deprecate", wrapper_code, strlen(wrapper_code), "<util.deprecate>");
  if (JS_IsException(wrapper_factory)) {
    if (message_owned) JS_FreeCString(ctx, message);
    if (argc > 2)
      JS_FreeCString(ctx, code);
    return JS_EXCEPTION;
  }

  JSValue msg_val = JS_NewString(ctx, message);
  JSValue args[3] = {original_fn, msg_val, JS_NewString(ctx, code)};
  JSValue wrapper = JS_Call(ctx, wrapper_factory, JS_UNDEFINED, 3, args);
  JS_FreeValue(ctx, msg_val);

  JS_FreeValue(ctx, wrapper_factory);
  JS_FreeValue(ctx, args[2]);
  if (message_owned) JS_FreeCString(ctx, message);
  if (argc > 2)
    JS_FreeCString(ctx, code);

  return wrapper;
}

// util.debuglog() implementation - conditional debug logging
static JSValue js_util_debuglog(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "util.debuglog requires a section argument");
  }

  const char* section = JS_ToCString(ctx, argv[0]);
  if (!section) {
    return JS_EXCEPTION;
  }

  // Check NODE_DEBUG environment variable
  // For simplicity, create a no-op function by default
  const char* debug_code =
      "(function(section) {"
      "  const enabled = false;"  // TODO: Check NODE_DEBUG env var
      "  const fn = function(...args) {"
      "    if (enabled) {"
      "      console.error(section + ':', ...args);"
      "    }"
      "  };"
      "  fn.enabled = enabled;"
      "  return fn;"
      "})";

  JSValue factory = jsrt_cached_fn(ctx, "util_debuglog", debug_code, strlen(debug_code), "<util.debuglog>");
  if (JS_IsException(factory)) {
    JS_FreeCString(ctx, section);
    return JS_EXCEPTION;
  }

  JSValue debug_fn = JS_Call(ctx, factory, JS_UNDEFINED, 1, argv);
  JS_FreeValue(ctx, factory);
  JS_FreeCString(ctx, section);

  return debug_fn;
}

// util.inherits() implementation - prototypal inheritance (legacy)
static JSValue js_util_inherits(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return node_throw_error(ctx, NODE_ERR_MISSING_ARGS, "util.inherits requires constructor and superConstructor");
  }

  JSValue ctor = argv[0];
  JSValue super_ctor = argv[1];

  // Node.js compatible validation - be more permissive to handle circular dependencies
  // and edge cases that legitimate npm packages use

  // Get prototypes for both constructors
  JSValue ctor_proto = JS_GetPropertyStr(ctx, ctor, "prototype");
  JSValue super_proto = JS_GetPropertyStr(ctx, super_ctor, "prototype");

  // Enhanced validation with multiple fallback strategies
  bool ctor_valid = false;
  bool super_valid = false;

  // Strategy 1: Check if both are functions (ideal case)
  if (JS_IsFunction(ctx, ctor) && JS_IsFunction(ctx, super_ctor)) {
    ctor_valid = true;
    super_valid = true;
  }
  // Strategy 2: Check if they have prototype properties (objects or null)
  else {
    // For constructor: accept function OR object with prototype property
    if (JS_IsFunction(ctx, ctor)) {
      ctor_valid = true;
    } else if (!JS_IsException(ctor_proto) && (JS_IsObject(ctor_proto) || JS_IsNull(ctor_proto))) {
      ctor_valid = true;
    }

    // For super constructor: accept function OR object with prototype property
    if (JS_IsFunction(ctx, super_ctor)) {
      super_valid = true;
    } else if (!JS_IsException(super_proto) && (JS_IsObject(super_proto) || JS_IsNull(super_proto))) {
      super_valid = true;
    }
  }

  // Cleanup prototype references
  JS_FreeValue(ctx, ctor_proto);
  JS_FreeValue(ctx, super_proto);

  // Final validation - be very permissive for npm compatibility
  if (!ctor_valid || !super_valid) {
    // Last resort: accept any non-null/undefined objects as constructors
    if (JS_IsNull(ctor) || JS_IsUndefined(ctor) || JS_IsNull(super_ctor) || JS_IsUndefined(super_ctor)) {
      // Special case: allow undefined constructor (for hoisting patterns)
      // Many packages use util.inherits before function definitions
      if (!JS_IsUndefined(ctor)) {
        return JS_UNDEFINED;  // Silently succeed for forward references
      }
      return node_throw_error(ctx, NODE_ERR_INVALID_ARG_TYPE, "util.inherits: arguments cannot be null or undefined");
    }
    // Log warning but continue - npm packages depend on this flexibility
    // In production, we might want to silently accept these cases
  }

  // Handle forward references - if constructor is undefined, skip inheritance setup
  if (JS_IsUndefined(ctor)) {
    // Forward reference case - just return without error
    // The real inheritance will happen when the constructor is defined
    return JS_UNDEFINED;
  }

  // Handle undefined super constructor (Stream.Stream case)
  if (JS_IsUndefined(super_ctor)) {
    // No super constructor - just set basic prototype
    JSValue new_proto = JS_NewObject(ctx);
    if (JS_IsException(new_proto)) {
      return JS_EXCEPTION;
    }

    // Set constructor property on the prototype
    JS_SetPropertyStr(ctx, new_proto, "constructor", JS_DupValue(ctx, ctor));

    // Set the constructor's prototype
    JS_SetPropertyStr(ctx, ctor, "prototype", new_proto);

    // Set super_ property to undefined for Node.js compatibility
    JS_SetPropertyStr(ctx, ctor, "super_", JS_UNDEFINED);

    return JS_UNDEFINED;
  }

  // Get superConstructor.prototype (refresh after potential circular dependency)
  super_proto = JS_GetPropertyStr(ctx, super_ctor, "prototype");
  if (JS_IsException(super_proto)) {
    return JS_EXCEPTION;
  }

  // Handle various prototype states for robustness
  if (JS_IsNull(super_proto) || JS_IsUndefined(super_proto)) {
    // null or undefined prototype - create new object as prototype
    JS_FreeValue(ctx, super_proto);
    super_proto = JS_NewObject(ctx);
  } else if (!JS_IsObject(super_proto)) {
    // non-object prototype (primitive) - replace with object
    JS_FreeValue(ctx, super_proto);
    super_proto = JS_NewObject(ctx);
  }

  // Create new prototype chain using JS_NewObjectProto for reliability
  JSValue new_proto = JS_NewObjectProto(ctx, super_proto);
  JS_FreeValue(ctx, super_proto);

  if (JS_IsException(new_proto)) {
    return JS_EXCEPTION;
  }

  // Set constructor property on the prototype
  JS_SetPropertyStr(ctx, new_proto, "constructor", JS_DupValue(ctx, ctor));

  // Set the constructor's prototype
  JS_SetPropertyStr(ctx, ctor, "prototype", new_proto);

  // Set super_ property for Node.js compatibility (important for many packages)
  JS_SetPropertyStr(ctx, ctor, "super_", JS_DupValue(ctx, super_ctor));

  return JS_UNDEFINED;
}

// util.types.isDate() implementation - check if value is a Date object
static JSValue js_util_types_is_date(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue date_ctor = JS_GetPropertyStr(ctx, global, "Date");
  int is_date = JS_IsInstanceOf(ctx, argv[0], date_ctor);

  JS_FreeValue(ctx, date_ctor);
  JS_FreeValue(ctx, global);

  return JS_NewBool(ctx, is_date > 0);
}

// util.types.isPromise() implementation - check if value is a Promise object
static JSValue js_util_types_is_promise(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue promise_ctor = JS_GetPropertyStr(ctx, global, "Promise");
  int is_promise = JS_IsInstanceOf(ctx, argv[0], promise_ctor);

  JS_FreeValue(ctx, promise_ctor);
  JS_FreeValue(ctx, global);

  return JS_NewBool(ctx, is_promise > 0);
}

// util.types.isRegExp() implementation - check if value is a RegExp object
static JSValue js_util_types_is_regexp(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue regexp_ctor = JS_GetPropertyStr(ctx, global, "RegExp");
  int is_regexp = JS_IsInstanceOf(ctx, argv[0], regexp_ctor);

  JS_FreeValue(ctx, regexp_ctor);
  JS_FreeValue(ctx, global);

  return JS_NewBool(ctx, is_regexp > 0);
}

// util.types.isArrayBuffer() implementation - check if value is an ArrayBuffer object
static JSValue js_util_types_is_array_buffer(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }

  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ab_ctor = JS_GetPropertyStr(ctx, global, "ArrayBuffer");
  int is_ab = JS_IsInstanceOf(ctx, argv[0], ab_ctor);

  JS_FreeValue(ctx, ab_ctor);
  JS_FreeValue(ctx, global);

  return JS_NewBool(ctx, is_ab > 0);
}

// ---------------------------------------------------------------------------
// util.types helper functions
// ---------------------------------------------------------------------------

// Generic instanceof check against a global constructor by name.
// Returns false (not an error) if val is not an object, the constructor
// is missing, or instanceof throws internally.
static bool js_types_instanceof_global(JSContext* ctx, JSValueConst val, const char* ctor_name) {
  if (!JS_IsObject(val)) {
    return false;
  }
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue ctor = JS_GetPropertyStr(ctx, global, ctor_name);
  bool result = false;
  if (JS_IsFunction(ctx, ctor)) {
    int r = JS_IsInstanceOf(ctx, val, ctor);
    if (r < 0) {
      // Clear any pending exception from instanceof
      JSValue exc = JS_GetException(ctx);
      JS_FreeValue(ctx, exc);
    } else {
      result = (r > 0);
    }
  }
  JS_FreeValue(ctx, ctor);
  JS_FreeValue(ctx, global);
  return result;
}

// Check whether val is any kind of TypedArray.
// Use the engine-native JS_IsTypedArray predicate (JS_GetTypedArrayType >= 0):
// it is O(1) and never touches the exception path. The previous approach called
// JS_GetTypedArrayBuffer and discarded a thrown exception for every non-typed
// array, which is expensive on the cold (negative) path.
static bool js_types_is_typed_array_val(JSContext* ctx, JSValueConst val) {
  (void)ctx;
  return JS_IsTypedArray(val) != 0;
}

// Compare Object.prototype.toString.call(val) to an expected tag string
// such as "[object Map Iterator]" or "[object AsyncFunction]".
static bool js_types_to_string_tag_is(JSContext* ctx, JSValueConst val, const char* expected) {
  if (!JS_IsObject(val) && !JS_IsFunction(ctx, val)) {
    return false;
  }
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue object_ctor = JS_GetPropertyStr(ctx, global, "Object");
  JSValue object_proto = JS_GetPropertyStr(ctx, object_ctor, "prototype");
  JSValue to_string = JS_GetPropertyStr(ctx, object_proto, "toString");
  JSValue tag = JS_Call(ctx, to_string, val, 0, NULL);
  JS_FreeValue(ctx, to_string);
  JS_FreeValue(ctx, object_proto);
  JS_FreeValue(ctx, object_ctor);
  JS_FreeValue(ctx, global);

  bool result = false;
  if (!JS_IsException(tag) && JS_IsString(tag)) {
    const char* tag_str = JS_ToCString(ctx, tag);
    if (tag_str) {
      result = (strcmp(tag_str, expected) == 0);
      JS_FreeCString(ctx, tag_str);
    }
  }
  if (JS_IsException(tag)) {
    JSValue exc = JS_GetException(ctx);
    JS_FreeValue(ctx, exc);
  }
  JS_FreeValue(ctx, tag);
  return result;
}

// ---------------------------------------------------------------------------
// util.types individual type-check functions
// ---------------------------------------------------------------------------

// util.types.isAsyncFunction(val)
static JSValue js_util_types_is_async_function(JSContext* ctx, JSValueConst this_val, int argc,
                                                JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_to_string_tag_is(ctx, argv[0], "[object AsyncFunction]"));
}

// util.types.isAsyncGeneratorFunction(val)
static JSValue js_util_types_is_async_generator_function(JSContext* ctx, JSValueConst this_val, int argc,
                                                          JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_to_string_tag_is(ctx, argv[0], "[object AsyncGeneratorFunction]"));
}

// util.types.isBooleanObject(val)
static JSValue js_util_types_is_boolean_object(JSContext* ctx, JSValueConst this_val, int argc,
                                                JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Boolean"));
}

// util.types.isNumberObject(val)
static JSValue js_util_types_is_number_object(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Number"));
}

// util.types.isStringObject(val)
static JSValue js_util_types_is_string_object(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "String"));
}

// util.types.isSymbolObject(val)
static JSValue js_util_types_is_symbol_object(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Symbol"));
}

// util.types.isBigIntObject(val)
static JSValue js_util_types_is_bigint_object(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "BigInt"));
}

// util.types.isBoxedPrimitive(val) — true for Boolean/Number/String/Symbol/BigInt objects
static JSValue js_util_types_is_boxed_primitive(JSContext* ctx, JSValueConst this_val, int argc,
                                                  JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  JSValueConst val = argv[0];
  bool result = js_types_instanceof_global(ctx, val, "Boolean") ||
                js_types_instanceof_global(ctx, val, "Number") ||
                js_types_instanceof_global(ctx, val, "String") ||
                js_types_instanceof_global(ctx, val, "Symbol") ||
                js_types_instanceof_global(ctx, val, "BigInt");
  return JS_NewBool(ctx, result);
}

// util.types.isDataView(val)
static JSValue js_util_types_is_data_view(JSContext* ctx, JSValueConst this_val, int argc,
                                           JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "DataView"));
}

// util.types.isFloat32Array(val)
static JSValue js_util_types_is_float32_array(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Float32Array"));
}

// util.types.isFloat64Array(val)
static JSValue js_util_types_is_float64_array(JSContext* ctx, JSValueConst this_val, int argc,
                                               JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Float64Array"));
}

// util.types.isInt8Array(val)
static JSValue js_util_types_is_int8_array(JSContext* ctx, JSValueConst this_val, int argc,
                                            JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Int8Array"));
}

// util.types.isInt16Array(val)
static JSValue js_util_types_is_int16_array(JSContext* ctx, JSValueConst this_val, int argc,
                                             JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Int16Array"));
}

// util.types.isInt32Array(val)
static JSValue js_util_types_is_int32_array(JSContext* ctx, JSValueConst this_val, int argc,
                                             JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Int32Array"));
}

// util.types.isUint8Array(val)
static JSValue js_util_types_is_uint8_array(JSContext* ctx, JSValueConst this_val, int argc,
                                             JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Uint8Array"));
}

// util.types.isUint8ClampedArray(val)
static JSValue js_util_types_is_uint8_clamped_array(JSContext* ctx, JSValueConst this_val, int argc,
                                                     JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Uint8ClampedArray"));
}

// util.types.isUint16Array(val)
static JSValue js_util_types_is_uint16_array(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Uint16Array"));
}

// util.types.isUint32Array(val)
static JSValue js_util_types_is_uint32_array(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Uint32Array"));
}

// util.types.isBigInt64Array(val)
static JSValue js_util_types_is_bigint64_array(JSContext* ctx, JSValueConst this_val, int argc,
                                                JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "BigInt64Array"));
}

// util.types.isBigUint64Array(val)
static JSValue js_util_types_is_biguint64_array(JSContext* ctx, JSValueConst this_val, int argc,
                                                 JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "BigUint64Array"));
}

// util.types.isTypedArray(val) — any TypedArray variant
static JSValue js_util_types_is_typed_array(JSContext* ctx, JSValueConst this_val, int argc,
                                            JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_is_typed_array_val(ctx, argv[0]));
}

// util.types.isMap(val)
static JSValue js_util_types_is_map(JSContext* ctx, JSValueConst this_val, int argc,
                                     JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Map"));
}

// util.types.isMapIterator(val)
static JSValue js_util_types_is_map_iterator(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_to_string_tag_is(ctx, argv[0], "[object Map Iterator]"));
}

// util.types.isSet(val)
static JSValue js_util_types_is_set(JSContext* ctx, JSValueConst this_val, int argc,
                                     JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Set"));
}

// util.types.isSetIterator(val)
static JSValue js_util_types_is_set_iterator(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_to_string_tag_is(ctx, argv[0], "[object Set Iterator]"));
}

// util.types.isWeakMap(val)
static JSValue js_util_types_is_weak_map(JSContext* ctx, JSValueConst this_val, int argc,
                                         JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "WeakMap"));
}

// util.types.isWeakSet(val)
static JSValue js_util_types_is_weak_set(JSContext* ctx, JSValueConst this_val, int argc,
                                         JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "WeakSet"));
}

// util.types.isFloat16Array(val) — Node22 exposes the predicate even though the
// Float16Array global is not yet shipped; use instanceof so ordinary values are
// false (Node22-compatible) while engine-provided Float16Array instances are true.
static JSValue js_util_types_is_float16_array(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv) {
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Float16Array"));
}

// util.types.isProxy(val) — detect Proxy objects via engine-native API.
static JSValue js_util_types_is_proxy(JSContext* ctx, JSValueConst this_val, int argc,
                                       JSValueConst* argv) {
  if (argc < 1 || !JS_IsObject(argv[0])) {
    return JS_FALSE;
  }
  return JS_NewBool(ctx, JS_IsProxy(argv[0]));
}

// util.types.isNativeError(val) — any native Error or subclass
static JSValue js_util_types_is_native_error(JSContext* ctx, JSValueConst this_val, int argc,
                                              JSValueConst* argv) {
  if (argc < 1) {
    return JS_FALSE;
  }
  if (!JS_IsObject(argv[0])) {
    return JS_FALSE;
  }
  // JS_IsError returns true for Error and all built-in subclasses
  if (JS_IsError(ctx, argv[0])) {
    return JS_TRUE;
  }
  // Fallback: instanceof Error for custom subclasses
  return JS_NewBool(ctx, js_types_instanceof_global(ctx, argv[0], "Error"));
}

// util.isDeepStrictEqual() implementation - deep equality check
static JSValue js_util_is_deep_strict_equal(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  if (argc < 2) {
    return JS_FALSE;
  }

  // Use JavaScript implementation for simplicity
  const char* equal_code =
      "(function(a, b) {"
      "  if (a === b) return true;"
      "  if (a == null || b == null) return false;"
      "  if (typeof a !== 'object' || typeof b !== 'object') return false;"
      "  const keysA = Object.keys(a);"
      "  const keysB = Object.keys(b);"
      "  if (keysA.length !== keysB.length) return false;"
      "  for (const key of keysA) {"
      "    if (!keysB.includes(key)) return false;"
      "    if (!arguments.callee(a[key], b[key])) return false;"
      "  }"
      "  return true;"
      "})";

  JSValue equal_fn = jsrt_cached_fn(ctx, "isDeepStrictEqual", equal_code,
                                    strlen(equal_code), "<util.isDeepStrictEqual>");
  if (JS_IsException(equal_fn)) {
    return JS_EXCEPTION;
  }

  JSValue result = JS_Call(ctx, equal_fn, JS_UNDEFINED, 2, argv);
  JS_FreeValue(ctx, equal_fn);

  return result;
}

// Initialize node:util module for CommonJS
JSValue JSRT_InitNodeUtil(JSContext* ctx) {
  JSValue util_obj = JS_NewObject(ctx);

  // Add utility functions
  JS_SetPropertyStr(ctx, util_obj, "format", JS_NewCFunction(ctx, js_util_format, "format", 0));
  JS_SetPropertyStr(ctx, util_obj, "formatWithOptions",
                    JS_NewCFunction(ctx, js_util_format_with_options, "formatWithOptions", 2));
  JS_SetPropertyStr(ctx, util_obj, "inspect", JS_NewCFunction(ctx, js_util_inspect, "inspect", 1));

  // Type checking functions
  JS_SetPropertyStr(ctx, util_obj, "isArray", JS_NewCFunction(ctx, js_util_is_array, "isArray", 1));
  JS_SetPropertyStr(ctx, util_obj, "isObject", JS_NewCFunction(ctx, js_util_is_object, "isObject", 1));
  JS_SetPropertyStr(ctx, util_obj, "isString", JS_NewCFunction(ctx, js_util_is_string, "isString", 1));
  JS_SetPropertyStr(ctx, util_obj, "isNumber", JS_NewCFunction(ctx, js_util_is_number, "isNumber", 1));
  JS_SetPropertyStr(ctx, util_obj, "isBoolean", JS_NewCFunction(ctx, js_util_is_boolean, "isBoolean", 1));
  JS_SetPropertyStr(ctx, util_obj, "isFunction", JS_NewCFunction(ctx, js_util_is_function, "isFunction", 1));
  JS_SetPropertyStr(ctx, util_obj, "isNull", JS_NewCFunction(ctx, js_util_is_null, "isNull", 1));
  JS_SetPropertyStr(ctx, util_obj, "isUndefined", JS_NewCFunction(ctx, js_util_is_undefined, "isUndefined", 1));

  // Promise utilities
  JSValue promisify_fn = JS_NewCFunction(ctx, js_util_promisify, "promisify", 1);
  // Node.js exposes util.promisify.custom = Symbol.for('nodejs.util.promisify.custom').
  // Functions that want custom promisification define this symbol on themselves.
  {
    JSValue global = JS_GetGlobalObject(ctx);
    JSValue symbol_ctor = JS_GetPropertyStr(ctx, global, "Symbol");
    JSValue sym_for = JS_GetPropertyStr(ctx, symbol_ctor, "for");
    if (JS_IsFunction(ctx, sym_for)) {
      JSValue key = JS_NewString(ctx, "nodejs.util.promisify.custom");
      JSValue custom_sym = JS_Call(ctx, sym_for, symbol_ctor, 1, &key);
      JS_FreeValue(ctx, key);
      if (!JS_IsException(custom_sym)) {
        // util.promisify.custom points to the symbol itself (Node convention)
        JSAtom custom_atom = JS_ValueToAtom(ctx, custom_sym);
        JS_SetProperty(ctx, promisify_fn, custom_atom, JS_DupValue(ctx, custom_sym));
        JS_FreeAtom(ctx, custom_atom);
        JS_FreeValue(ctx, custom_sym);
      } else {
        JS_FreeValue(ctx, custom_sym);
      }
    }
    JS_FreeValue(ctx, sym_for);
    JS_FreeValue(ctx, symbol_ctor);
    JS_FreeValue(ctx, global);
  }
  JS_SetPropertyStr(ctx, util_obj, "promisify", promisify_fn);
  JS_SetPropertyStr(ctx, util_obj, "callbackify", JS_NewCFunction(ctx, js_util_callbackify, "callbackify", 1));

  // util.abortable(signal[, options]) -> AsyncIterator (Node 22+)
  // Yields once on each abort event; when throwIfAborted is set, next() rejects
  // with the signal's reason instead of completing.
  {
    static const char abortable_js[] =
      "(function(util){"
      "  util.abortable = function abortable(signal, opts){"
      "    if (!signal) throw new TypeError('signal is required');"
      "    opts = opts || {};"
      "    var throwIf = !!opts.throwIfAborted;"
      "    var done = false;"
      "    return {"
      "      next: function(){"
      "        if (signal.aborted) {"
      "          if (done) return Promise.resolve({value: undefined, done: true});"
      "          done = true;"
      "          if (throwIf) return Promise.reject(signal.reason !== undefined ? signal.reason : new Error('aborted'));"
      "          return Promise.resolve({value: undefined, done: false});"
      "        }"
      "        return new Promise(function(resolve){"
      "          function onAbort(){"
      "            signal.removeEventListener('abort', onAbort);"
      "            if (done) return resolve({value: undefined, done: true});"
      "            done = true;"
      "            if (throwIf) resolve({__reject: signal.reason});"
      "            else resolve({value: undefined, done: false});"
      "          }"
      "          signal.addEventListener('abort', onAbort, {once: true});"
      "        }).then(function(r){"
      "          if (r && r.__reject !== undefined) throw r.__reject;"
      "          return r;"
      "        });"
      "      },"
      "      return: function(){ done = true; return Promise.resolve({value: undefined, done: true}); },"
      "      throw: function(e){ done = true; return Promise.reject(e); },"
      "      [Symbol.asyncIterator]: function(){ return this; }"
      "    };"
      "  };"
      "  return util;"
      "})";
    JSValue fn = JS_Eval(ctx, abortable_js, strlen(abortable_js) - 1, "<util-abortable>", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(fn)) {
      JSValue r = JS_Call(ctx, fn, JS_UNDEFINED, 1, &util_obj);
      if (JS_IsException(r)) JS_FreeValue(ctx, JS_GetException(ctx));
      JS_FreeValue(ctx, r);
    } else {
      JS_FreeValue(ctx, JS_GetException(ctx));
    }
    JS_FreeValue(ctx, fn);
  }

  // Deprecation and debugging
  JS_SetPropertyStr(ctx, util_obj, "deprecate", JS_NewCFunction(ctx, js_util_deprecate, "deprecate", 2));
  JS_SetPropertyStr(ctx, util_obj, "debuglog", JS_NewCFunction(ctx, js_util_debuglog, "debuglog", 1));

  // Legacy and additional utilities
  JS_SetPropertyStr(ctx, util_obj, "inherits", JS_NewCFunction(ctx, js_util_inherits, "inherits", 2));
  JS_SetPropertyStr(ctx, util_obj, "isDeepStrictEqual",
                    JS_NewCFunction(ctx, js_util_is_deep_strict_equal, "isDeepStrictEqual", 2));

  // util.types namespace - modern type checking API
  JSValue types_obj = JS_NewObject(ctx);

  // Proper type checkers using JS_IsInstanceOf()
  JS_SetPropertyStr(ctx, types_obj, "isDate", JS_NewCFunction(ctx, js_util_types_is_date, "isDate", 1));
  JS_SetPropertyStr(ctx, types_obj, "isPromise", JS_NewCFunction(ctx, js_util_types_is_promise, "isPromise", 1));
  JS_SetPropertyStr(ctx, types_obj, "isRegExp", JS_NewCFunction(ctx, js_util_types_is_regexp, "isRegExp", 1));
  JS_SetPropertyStr(ctx, types_obj, "isArrayBuffer",
                    JS_NewCFunction(ctx, js_util_types_is_array_buffer, "isArrayBuffer", 1));

  // Async / generator functions
  JS_SetPropertyStr(ctx, types_obj, "isAsyncFunction",
                    JS_NewCFunction(ctx, js_util_types_is_async_function, "isAsyncFunction", 1));
  JS_SetPropertyStr(ctx, types_obj, "isAsyncGeneratorFunction",
                    JS_NewCFunction(ctx, js_util_types_is_async_generator_function, "isAsyncGeneratorFunction", 1));

  // Boxed primitives
  JS_SetPropertyStr(ctx, types_obj, "isBooleanObject",
                    JS_NewCFunction(ctx, js_util_types_is_boolean_object, "isBooleanObject", 1));
  JS_SetPropertyStr(ctx, types_obj, "isNumberObject",
                    JS_NewCFunction(ctx, js_util_types_is_number_object, "isNumberObject", 1));
  JS_SetPropertyStr(ctx, types_obj, "isStringObject",
                    JS_NewCFunction(ctx, js_util_types_is_string_object, "isStringObject", 1));
  JS_SetPropertyStr(ctx, types_obj, "isSymbolObject",
                    JS_NewCFunction(ctx, js_util_types_is_symbol_object, "isSymbolObject", 1));
  JS_SetPropertyStr(ctx, types_obj, "isBigIntObject",
                    JS_NewCFunction(ctx, js_util_types_is_bigint_object, "isBigIntObject", 1));
  JS_SetPropertyStr(ctx, types_obj, "isBoxedPrimitive",
                    JS_NewCFunction(ctx, js_util_types_is_boxed_primitive, "isBoxedPrimitive", 1));

  // DataView
  JS_SetPropertyStr(ctx, types_obj, "isDataView",
                    JS_NewCFunction(ctx, js_util_types_is_data_view, "isDataView", 1));

  // TypedArray variants
  JS_SetPropertyStr(ctx, types_obj, "isFloat32Array",
                    JS_NewCFunction(ctx, js_util_types_is_float32_array, "isFloat32Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isFloat64Array",
                    JS_NewCFunction(ctx, js_util_types_is_float64_array, "isFloat64Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isInt8Array",
                    JS_NewCFunction(ctx, js_util_types_is_int8_array, "isInt8Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isInt16Array",
                    JS_NewCFunction(ctx, js_util_types_is_int16_array, "isInt16Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isInt32Array",
                    JS_NewCFunction(ctx, js_util_types_is_int32_array, "isInt32Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isUint8Array",
                    JS_NewCFunction(ctx, js_util_types_is_uint8_array, "isUint8Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isUint8ClampedArray",
                    JS_NewCFunction(ctx, js_util_types_is_uint8_clamped_array, "isUint8ClampedArray", 1));
  JS_SetPropertyStr(ctx, types_obj, "isUint16Array",
                    JS_NewCFunction(ctx, js_util_types_is_uint16_array, "isUint16Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isUint32Array",
                    JS_NewCFunction(ctx, js_util_types_is_uint32_array, "isUint32Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isBigInt64Array",
                    JS_NewCFunction(ctx, js_util_types_is_bigint64_array, "isBigInt64Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isBigUint64Array",
                    JS_NewCFunction(ctx, js_util_types_is_biguint64_array, "isBigUint64Array", 1));
  JS_SetPropertyStr(ctx, types_obj, "isTypedArray",
                    JS_NewCFunction(ctx, js_util_types_is_typed_array, "isTypedArray", 1));

  // Map / Set / WeakMap / WeakSet
  JS_SetPropertyStr(ctx, types_obj, "isMap",
                    JS_NewCFunction(ctx, js_util_types_is_map, "isMap", 1));
  JS_SetPropertyStr(ctx, types_obj, "isMapIterator",
                    JS_NewCFunction(ctx, js_util_types_is_map_iterator, "isMapIterator", 1));
  JS_SetPropertyStr(ctx, types_obj, "isSet",
                    JS_NewCFunction(ctx, js_util_types_is_set, "isSet", 1));
  JS_SetPropertyStr(ctx, types_obj, "isSetIterator",
                    JS_NewCFunction(ctx, js_util_types_is_set_iterator, "isSetIterator", 1));
  JS_SetPropertyStr(ctx, types_obj, "isWeakMap",
                    JS_NewCFunction(ctx, js_util_types_is_weak_map, "isWeakMap", 1));
  JS_SetPropertyStr(ctx, types_obj, "isWeakSet",
                    JS_NewCFunction(ctx, js_util_types_is_weak_set, "isWeakSet", 1));

  // Native Error
  JS_SetPropertyStr(ctx, types_obj, "isNativeError",
                    JS_NewCFunction(ctx, js_util_types_is_native_error, "isNativeError", 1));

  // Proxy (engine-native detection)
  JS_SetPropertyStr(ctx, types_obj, "isProxy",
                    JS_NewCFunction(ctx, js_util_types_is_proxy, "isProxy", 1));
  JS_SetPropertyStr(ctx, types_obj, "isFloat16Array",
                    JS_NewCFunction(ctx, js_util_types_is_float16_array, "isFloat16Array", 1));

  JS_SetPropertyStr(ctx, util_obj, "types", types_obj);

  // TextEncoder and TextDecoder - export from global scope
  JSValue global = JS_GetGlobalObject(ctx);
  JSValue text_encoder = JS_GetPropertyStr(ctx, global, "TextEncoder");
  JSValue text_decoder = JS_GetPropertyStr(ctx, global, "TextDecoder");

  JS_SetPropertyStr(ctx, util_obj, "TextEncoder", JS_DupValue(ctx, text_encoder));
  JS_SetPropertyStr(ctx, util_obj, "TextDecoder", JS_DupValue(ctx, text_decoder));

  JS_FreeValue(ctx, text_encoder);
  JS_FreeValue(ctx, text_decoder);
  JS_FreeValue(ctx, global);

  // Merge additional Node util APIs (isBuffer/isDate/parseArgs/styleText/...) from JS impl.
  {
    JSValue extra = JS_Eval(ctx, JSRT_UTIL_EXTRA_JS, strlen(JSRT_UTIL_EXTRA_JS), "node:util-extra", JS_EVAL_TYPE_GLOBAL);
    if (!JS_IsException(extra)) {
      JSValue g = JS_GetGlobalObject(ctx);
      JSValue object_ctor = JS_GetPropertyStr(ctx, g, "Object");
      JSValue assign = JS_GetPropertyStr(ctx, object_ctor, "assign");
      if (JS_IsFunction(ctx, assign)) {
        JSValue args[2] = { JS_DupValue(ctx, util_obj), JS_DupValue(ctx, extra) };
        JSValue merged = JS_Call(ctx, assign, object_ctor, 2, args);
        JS_FreeValue(ctx, merged);
        JS_FreeValue(ctx, args[0]);
        JS_FreeValue(ctx, args[1]);
      }
      JS_FreeValue(ctx, assign);
      JS_FreeValue(ctx, object_ctor);
      JS_FreeValue(ctx, g);
      JS_FreeValue(ctx, extra);
    } else {
      JS_FreeValue(ctx, extra);
    }
  }

  return util_obj;
}

// Initialize node:util module for ES modules
int js_node_util_init(JSContext* ctx, JSModuleDef* m) {
  JSValue util_module = JSRT_InitNodeUtil(ctx);

  // Export as default
  JS_SetModuleExport(ctx, m, "default", JS_DupValue(ctx, util_module));

  // Export individual functions
  JSValue format = JS_GetPropertyStr(ctx, util_module, "format");
  JS_SetModuleExport(ctx, m, "format", JS_DupValue(ctx, format));
  JS_FreeValue(ctx, format);

  JSValue formatWithOptions = JS_GetPropertyStr(ctx, util_module, "formatWithOptions");
  JS_SetModuleExport(ctx, m, "formatWithOptions", JS_DupValue(ctx, formatWithOptions));
  JS_FreeValue(ctx, formatWithOptions);

  JSValue inspect = JS_GetPropertyStr(ctx, util_module, "inspect");
  JS_SetModuleExport(ctx, m, "inspect", JS_DupValue(ctx, inspect));
  JS_FreeValue(ctx, inspect);

  JSValue isArray = JS_GetPropertyStr(ctx, util_module, "isArray");
  JS_SetModuleExport(ctx, m, "isArray", JS_DupValue(ctx, isArray));
  JS_FreeValue(ctx, isArray);

  JSValue isObject = JS_GetPropertyStr(ctx, util_module, "isObject");
  JS_SetModuleExport(ctx, m, "isObject", JS_DupValue(ctx, isObject));
  JS_FreeValue(ctx, isObject);

  JSValue isString = JS_GetPropertyStr(ctx, util_module, "isString");
  JS_SetModuleExport(ctx, m, "isString", JS_DupValue(ctx, isString));
  JS_FreeValue(ctx, isString);

  JSValue isNumber = JS_GetPropertyStr(ctx, util_module, "isNumber");
  JS_SetModuleExport(ctx, m, "isNumber", JS_DupValue(ctx, isNumber));
  JS_FreeValue(ctx, isNumber);

  JSValue isBoolean = JS_GetPropertyStr(ctx, util_module, "isBoolean");
  JS_SetModuleExport(ctx, m, "isBoolean", JS_DupValue(ctx, isBoolean));
  JS_FreeValue(ctx, isBoolean);

  JSValue isFunction = JS_GetPropertyStr(ctx, util_module, "isFunction");
  JS_SetModuleExport(ctx, m, "isFunction", JS_DupValue(ctx, isFunction));
  JS_FreeValue(ctx, isFunction);

  JSValue isNull = JS_GetPropertyStr(ctx, util_module, "isNull");
  JS_SetModuleExport(ctx, m, "isNull", JS_DupValue(ctx, isNull));
  JS_FreeValue(ctx, isNull);

  JSValue isUndefined = JS_GetPropertyStr(ctx, util_module, "isUndefined");
  JS_SetModuleExport(ctx, m, "isUndefined", JS_DupValue(ctx, isUndefined));
  JS_FreeValue(ctx, isUndefined);

  JSValue promisify = JS_GetPropertyStr(ctx, util_module, "promisify");
  JS_SetModuleExport(ctx, m, "promisify", JS_DupValue(ctx, promisify));
  JS_FreeValue(ctx, promisify);

  JSValue callbackify = JS_GetPropertyStr(ctx, util_module, "callbackify");
  JS_SetModuleExport(ctx, m, "callbackify", JS_DupValue(ctx, callbackify));
  JS_FreeValue(ctx, callbackify);

  JSValue deprecate = JS_GetPropertyStr(ctx, util_module, "deprecate");
  JS_SetModuleExport(ctx, m, "deprecate", JS_DupValue(ctx, deprecate));
  JS_FreeValue(ctx, deprecate);

  JSValue debuglog = JS_GetPropertyStr(ctx, util_module, "debuglog");
  JS_SetModuleExport(ctx, m, "debuglog", JS_DupValue(ctx, debuglog));
  JS_FreeValue(ctx, debuglog);

  JSValue inherits = JS_GetPropertyStr(ctx, util_module, "inherits");
  JS_SetModuleExport(ctx, m, "inherits", JS_DupValue(ctx, inherits));
  JS_FreeValue(ctx, inherits);

  JSValue isDeepStrictEqual = JS_GetPropertyStr(ctx, util_module, "isDeepStrictEqual");
  JS_SetModuleExport(ctx, m, "isDeepStrictEqual", JS_DupValue(ctx, isDeepStrictEqual));
  JS_FreeValue(ctx, isDeepStrictEqual);

  JSValue types = JS_GetPropertyStr(ctx, util_module, "types");
  JS_SetModuleExport(ctx, m, "types", JS_DupValue(ctx, types));
  JS_FreeValue(ctx, types);

  // Export TextEncoder and TextDecoder
  JSValue textEncoder = JS_GetPropertyStr(ctx, util_module, "TextEncoder");
  JS_SetModuleExport(ctx, m, "TextEncoder", JS_DupValue(ctx, textEncoder));
  JS_FreeValue(ctx, textEncoder);

  JSValue textDecoder = JS_GetPropertyStr(ctx, util_module, "TextDecoder");
  JS_SetModuleExport(ctx, m, "TextDecoder", JS_DupValue(ctx, textDecoder));
  JS_FreeValue(ctx, textDecoder);

  JS_FreeValue(ctx, util_module);
  return 0;
}