// JSRT error-compat shim — force-included into every jsrtcore TU via
// `target_compile_options(jsrtcore PRIVATE -include ...)` (CMakeLists.txt).
//
// The quickjs-turbo engine implements JS_ThrowInternalError as an
// *uncatchable* error (quickjs.h: "InternalError cannot be caught by JS
// code"; quickjs.c marks it via js_set_uncatchable_error). jsrt's
// Node-compatible modules use JS_ThrowInternalError for ordinary runtime
// failures (zlib data errors, I/O problems, loader issues, ...). In
// Node.js those surface as catchable Error objects; as uncatchable errors
// they abort the whole script on the first bad payload (e.g. "Inflate
// failed: Data error" escaping a JS try/catch and killing the process).
//
// Node-compat decision: remap JS_ThrowInternalError to the catchable
// JS_ThrowPlainError (plain Error with backtrace) for all jsrt module
// code. The engine itself (deps/) is compiled separately and keeps its
// semantics; only jsrtcore TUs see this macro.

#ifndef JSRT_COMPAT_ERROR_SHIM_H
#define JSRT_COMPAT_ERROR_SHIM_H

#include <stdarg.h>
#include <stdio.h>
#include <quickjs.h>

static inline JSValue jsrt_compat_throw_internal_error(JSContext* ctx, const char* fmt, ...) {
  char buf[512];
  va_list ap;
  va_start(ap, fmt);
  vsnprintf(buf, sizeof(buf), fmt, ap);
  va_end(ap);
  return JS_ThrowPlainError(ctx, "%s", buf);
}

#define JS_ThrowInternalError jsrt_compat_throw_internal_error

#endif // JSRT_COMPAT_ERROR_SHIM_H
