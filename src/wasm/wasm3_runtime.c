#include "wasm3_runtime.h"
#include "../util/debug.h"
#include <stdlib.h>

// Global wasm3 context
jsrt_wasm3_ctx_t g_wasm3_ctx = {0};

int jsrt_wasm3_init(void) {
  if (g_wasm3_ctx.initialized) {
    return 0;
  }

  JSRT_Debug("Initializing wasm3 runtime");
  g_wasm3_ctx.env = m3_NewEnvironment();
  if (!g_wasm3_ctx.env) {
    JSRT_Debug("Failed to create wasm3 environment");
    return -1;
  }

  g_wasm3_ctx.initialized = true;
  JSRT_Debug("wasm3 runtime initialized successfully");
  return 0;
}

void jsrt_wasm3_cleanup(void) {
  if (!g_wasm3_ctx.initialized) {
    return;
  }

  JSRT_Debug("Cleaning up wasm3 runtime");
  if (g_wasm3_ctx.env) {
    m3_FreeEnvironment(g_wasm3_ctx.env);
    g_wasm3_ctx.env = NULL;
  }

  g_wasm3_ctx.initialized = false;
}

IM3Environment jsrt_wasm3_get_env(void) {
  if (!g_wasm3_ctx.initialized) {
    jsrt_wasm3_init();
  }
  return g_wasm3_ctx.env;
}
