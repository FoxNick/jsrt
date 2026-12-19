#ifndef __JSRT_NODE_PERF_HOOKS_EXT_H__
#define __JSRT_NODE_PERF_HOOKS_EXT_H__

#include <quickjs.h>

#ifdef __cplusplus
extern "C" {
#endif

void JSRT_InitPerfHooksExt(JSContext* ctx, JSValue module);

#ifdef __cplusplus
}
#endif

#endif
