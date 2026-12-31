# jsrt 结合引擎原生能力的模块优化报告

**日期**：2026-12-10
**分支**：`opt/engine-modules`
**基线**：tip `ba82ce7`（turbo.11 合并版）
**铁律**：严格按 Node.js 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 已验证编译脚本不得随意修改（见 `docs/BUILD-TOOLCHAIN-CONTRACT.md`）· 每次优化修改验证后必须同步合并提交到主线（见 `docs/BRANCH-AUDIT.md`）· 按各平台最高性能修正代码逻辑（热路径逐项基准化，O(n) 数据结构改 O(1)，重复全局查找收敛为共享助手；改动必须以实测数字证明不劣化）

---

## 1. 优化原则

不重写引擎、不引入 V8/Octane 等外部参照，只做两类改动：

1. **把 jsrt 模块里手写的、可被引擎原生 API 替代的实现，改用引擎能力**（更快、更精简、更不易被用户代码篡改）。
2. **修复确定性的稳定性隐患**（分配器不匹配、引用计数错误、异常 context 取错），这些直接服务于"无崩溃/无泄漏"铁律。

turbo 运行时选项（property_ic/warmup/hybrid_gc）经基准验证：默认值已是最优区间，显式调优无可验证收益，且环境可变性不构成正确性问题，故**不改**，避免无依据的调整与回退风险。

---

## 2. 引擎原生 API 替换（性能 + 精简）

| 模块 | 文件 | 改动 | 收益 |
|---|---|---|---|
| structuredClone Date | `src/std/clone.c` | `getTime()`+全局 `Date` 构造（2 次属性查找 + 2 次 JS 调用）→ `QJS_GetDateValue` 读内部槽 + `JS_NewDate` 原生构造 | 中位数 122ms→114ms（约 6%），且不受 monkey-patch 影响，符合 Node |
| Response.json | `src/http/fetch.c` | 全局 `JSON.stringify` 查找 + `JS_Call` → `JS_JSONStringify` | 18-21ms→16-17ms（约 10-20%），不受全局 JSON 篡改影响 |
| resolved Promise | `src/http/fetch.c` `jsrt_resolved_promise` | 全局 `Promise`+`resolve` 查找 + `JS_Call` → `JS_NewSettledPromise` | 每次请求省 2 次查找 + 1 次调用，语义一致 |
| Response.trailer | `src/http/parser.c` | 同上 Promise 样板 → `JS_NewSettledPromise` | 同上，并精简代码 |
| sourcemap 解析 | `src/node/module/sourcemap.c` | `JS_NewStringLen`+全局 `JSON.parse`+`JS_Call` → `JS_ParseJSON`（带长度直传） | 省临时字符串与 3 次查找/调用，不受篡改影响 |
| sourcemap base64 | `src/node/module/sourcemap.c` | 每字符 `strchr` 线性查找（O(n·64)）→ 静态 256 项查表（O(n)） | 模块加载路径确定性加速，语义完全一致 |

**Node 标准一致性**：structuredClone 的 Date、Response.json、Promise.resolve 全部走引擎内部构造，语义与 Node/WinterCG 一致；`Response.json` 与 `JSON.parse` 不受全局对象篡改影响（与 Node 内部实现行为一致）。

---

## 3. 稳定性铁律修复

### 3.1 分配器不匹配（崩溃隐患）
`JS_WriteObject` 经 `js_dbuf_init` → `js_realloc_rt` 分配，必须用同 runtime 的 `js_free_rt` 释放。原代码用 libc `free()`：
- `src/runtime.c` `JSRT_CompileResultFree`：给 `JSRT_CompileResult` 加 `rt` 字段，改 `js_free_rt(result->rt, data)`；无 rt 时保留 `free` 兜底。
- `src/node/module/compile_cache.c`：`js_free_rt(JS_GetRuntime(ctx), bytecode_data)`。

默认分配器下二者都是 libc malloc/free 所以平时不崩，但 turbo 的 hybrid_gc/arena 分配器下 `free()` 会 double-free/泄漏。修复后彻底消除。

### 3.2 microtask 双重释放 + 泄漏（崩溃隐患）
`src/std/microtask.c`：
- 原 `js_queue_microtask` 先 `JS_DupValue(argv[0])` 再入队，而 `JS_EnqueueJob` 内部已 `js_dup`，多出一份引用从不释放；
- 原 `microtask_job_func` 又手动 `JS_FreeValue(argv[0])`，而 `JS_ExecutePendingJob` 执行后也会 Free 同一 JSValue → **double-free**。
- 修复：入队直接传 `argv[0]`（引擎自dup），job 内不再 Free argv[0]；异常路径用 `JS_GetException` 消费异常避免悬挂。

### 3.3 fetch settle 返回值泄漏
`src/http/fetch.c` `fetch_settle_reject/resolve`：`JS_Call` 返回值未释放，每次请求 settle 泄漏一个 JSValue，并可能留下未消费异常。修复为保存返回值、消费异常、`JS_FreeValue(ret)`。

### 3.4 异常 context 取错
`src/runtime.c` `JSRT_RuntimeRunTicket`：`JS_ExecutePendingJob` 通过 `ctx1` 返回异常所属 context（可能是 VM 子上下文），原代码用 `rt->ctx` 取异常会取错/丢失。改用 `ctx1 ? ctx1 : rt->ctx`。

---

## 4. 验证结果

### 功能（Node 语义）
综合回归 ALL_PASS：structuredClone（Date/循环引用/数组）、Response.json（含全局篡改场景）、Headers、Date monkey-patch 场景、queueMicrotask 顺序与异常隔离、sourcemap inline 解码。

### 稳定性（ASAN，x86_64 Debug + ENABLE_ASAN）
- 优化版泄漏量与**原始基线完全一致**（41248 字节/34 次分配），证明零新增泄漏。该泄漏为启动期一次性全局对象（process streams/navigator/arena），不随运行增长。
- 10 万次 `queueMicrotask` 压力：无 double-free、无累积泄漏（38326 字节，低于基线）。
- 5 万次 `structuredClone` 压力：无错误、无累积泄漏（39334 字节）。
- 全部 ASAN 报告调用栈中无本次改动函数。

### 性能（x86_64 Release，中位数）
| 指标 | 原始 | 优化 | 变化 |
|---|---:|---:|---|
| clone-date-obj (20000) | 122ms | 114ms | 约 -6% |
| response-json (5000) | 18-21ms | 16-17ms | 约 -10~20% |
| promise-resolve (50000) | 3-6ms | 3-4ms | 持平/略优 |
| objprop (纯引擎基准) | 144ms | 141ms | 噪声内 |

### 平台
x86_64 编译/功能/ASAN 全通过；Android arm64 用改动后源码重新编译成功，`ELF64/AArch64/PIE/linker64`，NEEDED 仅 libdl/libm/libc，产物已更新到 `/workspace/jsrt-turbo11-android-arm64/`。

---

## 5. 改动文件清单

```
src/std/clone.c                     Date 用 QJS_GetDateValue + JS_NewDate
src/std/microtask.c                 修正 refcount double-free + 异常消费
src/http/fetch.c                    Response.json/JS_JSONStringify、resolved Promise、
                                    settle 返回值释放
src/http/parser.c                   trailer Promise 用 JS_NewSettledPromise
src/node/module/sourcemap.c         base64 查表 + JS_ParseJSON
src/node/module/compile_cache.c     js_free_rt 分配器匹配
src/runtime.c                       CompileResultFree 分配器匹配、RunTicket 异常 ctx
src/runtime.h                       CompileResult 增加 rt 字段
```
