/*
 * fs_opendir_async.c - async fs.opendir(path[, options], callback)
 *
 * libuv has no uv_fs_opendir that yields a POSIX DIR*, so we run the blocking
 * opendir() on the libuv threadpool via uv_queue_work and construct the JS Dir
 * object on the main thread in the completion callback.
 */

#include <stdlib.h>
#include <string.h>
#include <dirent.h>
#include <errno.h>
#include <uv.h>
#include <quickjs.h>
#include "quickjs-compat.h"
#include "../../runtime.h"
#include "fs_common.h"
#include "fs_async_libuv.h"

JSValue js_fs_create_dir_object(JSContext* ctx, const char* path, DIR* dir);

typedef struct {
  uv_work_t req;
  JSContext* ctx;
  JSValue callback;
  char* path;
  DIR* dir;
  int err;
} opendir_work_t;

static void opendir_work(uv_work_t* r) {
  opendir_work_t* w = (opendir_work_t*)r;
  w->dir = opendir(w->path);
  w->err = w->dir ? 0 : errno;
}

static void opendir_after(uv_work_t* r, int status) {
  opendir_work_t* w = (opendir_work_t*)r;
  JSContext* ctx = w->ctx;
  if (status != 0) w->err = status;

  JSValue argv[2];
  int argc = 2;
  if (w->err != 0) {
    JSValue err = create_fs_error(ctx, w->err, "opendir", w->path);
    argv[0] = err;
    argv[1] = JS_UNDEFINED;
  } else {
    argv[0] = JS_NULL;
    argv[1] = js_fs_create_dir_object(ctx, w->path, w->dir);
    w->dir = NULL;  /* ownership transferred */
  }
  JSValue ret = JS_Call(ctx, w->callback, JS_UNDEFINED, argc, argv);
  if (JS_IsException(ret)) JS_FreeValue(ctx, JS_GetException(ctx));
  JS_FreeValue(ctx, ret);
  JS_FreeValue(ctx, argv[0]);
  JS_FreeValue(ctx, argv[1]);

  JS_FreeValue(ctx, w->callback);
  free(w->path);
  free(w);
}

JSValue js_fs_opendir_async(JSContext* ctx, JSValueConst this_val, int argc, JSValueConst* argv) {
  (void)this_val;
  const char* path = NULL;
  JSValue callback = JS_UNDEFINED;
  int idx = 0;
  if (argc > 0 && JS_IsString(argv[0])) { path = JS_ToCString(ctx, argv[0]); idx = 1; }
  /* Skip optional options object. */
  if (idx < argc && JS_IsObject(argv[idx]) && !JS_IsFunction(ctx, argv[idx])) idx++;
  if (idx < argc && JS_IsFunction(ctx, argv[idx])) callback = JS_DupValue(ctx, argv[idx]);
  if (!path) return JS_ThrowTypeError(ctx, "path is required");
  if (JS_IsUndefined(callback)) {
    JS_FreeCString(ctx, path);
    return JS_ThrowTypeError(ctx, "callback is required");
  }

  uv_loop_t* loop = fs_get_uv_loop(ctx);
  if (!loop) {
    JS_FreeCString(ctx, path);
    JS_FreeValue(ctx, callback);
    return JS_ThrowTypeError(ctx, "event loop unavailable");
  }

  opendir_work_t* w = (opendir_work_t*)calloc(1, sizeof(opendir_work_t));
  if (!w) {
    JS_FreeCString(ctx, path);
    JS_FreeValue(ctx, callback);
    return JS_ThrowOutOfMemory(ctx);
  }
  w->ctx = ctx;
  w->callback = callback;
  w->path = strdup(path);
  JS_FreeCString(ctx, path);
  w->req.data = w;

  int r = uv_queue_work(loop, &w->req, opendir_work, opendir_after);
  if (r != 0) {
    JS_FreeValue(ctx, w->callback);
    free(w->path);
    free(w);
    return JS_ThrowInternalError(ctx, "opendir failed: %s", uv_strerror(r));
  }
  return JS_UNDEFINED;
}
