#ifndef __JSRT_WASM3_RUNTIME_H__
#define __JSRT_WASM3_RUNTIME_H__

#include <stdbool.h>
#include <stdint.h>
#include <wasm3.h>

// Wasm3 runtime context - stores the M3Environment
typedef struct {
  IM3Environment env;
  bool initialized;
} jsrt_wasm3_ctx_t;

// Global wasm3 context (singleton, like the WAMR runtime it replaces)
extern jsrt_wasm3_ctx_t g_wasm3_ctx;

// Initialize wasm3 runtime
int jsrt_wasm3_init(void);

// Cleanup wasm3 runtime
void jsrt_wasm3_cleanup(void);

// Get the wasm3 environment (creates one if not exists)
IM3Environment jsrt_wasm3_get_env(void);

#endif
