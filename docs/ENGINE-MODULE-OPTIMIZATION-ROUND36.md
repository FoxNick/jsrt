# Round 36：跨 runtime 状态共享导致的内存损坏（worker_threads + process）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 每环境每用法复杂混合代码反复压测

## 缺陷

`node:process` 模块的**所有 runtime 作用域状态都是进程级静态变量**（`src/node/process/*.c`），
但 `worker_threads` 为**每个 worker 线程创建独立的 QuickJS runtime**。于是 worker 直接复用
主线程 runtime 的 JSValue —— **跨 runtime 使用 JS 对象属于未定义行为，导致内存损坏**。

实测（修复前，4 个 worker 并发）：

```
worker 内 process 的属性：["process","WebAssembly.Table","WebAssembly.Module",...,"wasmMemNew",...]
typeof process.nextTick / cwd / pid / emit / env / hrtime === "undefined"
```

worker 的 `process` 属性表被**全局对象**的内部属性覆盖，`nextTick`/`cwd`/`pid`/`emit` 全部丢失；
worker 内 `process.nextTick(...)` 直接抛 `TypeError: not a function`。

同时 teardown 也是错的：任意 runtime 释放时都会跑一遍共享的 `jsrt_process_cleanup()`，
用**该 runtime 的 ctx** 释放**其他 runtime 的 JSValue**，并清空其他 runtime 的 listener 链表。

涉及的进程级静态量：

| 文件 | 静态量 | 性质 |
|---|---|---|
| `module.c` | `g_process_module` | process 对象本身（JSValue） |
| `events.c` | `g_event_listeners` / `g_process_obj_ref` / `g_ctx` / `g_emit_depth` / `g_cleanup_pending` / `g_uncaught_exception_capture` | listener 链表持有 JSValue + ctx |
| `process_node.c` | `next_tick_entries` / `head` / `count` / `capacity` | nextTick 队列持有 JSValue |
| `signals.c` | `g_signal_handlers` / `g_process_obj` / `g_signal_loop` / `g_signal_handler_count` | 回调 JSValue + loop 归属 |
| `process_ipc.c` | `g_ipc_state` | IPC 状态持有 ctx + JSValue |
| `advanced.c` | `g_source_maps_enabled` | 标志位 |

## 修复

沿用项目已有的 per-runtime 迁移先例（`JSRT_Runtime.timers_head`、`node_module_cache`）：

- 新增 `src/node/process/process_state.{h,c}`：`JSRTProcessState` 结构，经
  `JS_GetRuntimeOpaque()` 取用，因此 `node:vm` 在**同一 runtime** 上创建的子 context
  正确共享一份状态（与 Node 一致）；不同 runtime 完全隔离。
- `JSRT_Runtime` 新增 `void* process_state` 槽。
- 6 个 process 文件全部改为读写 per-runtime 状态；`jsrt_process_cleanup()` 只清理
  **自己 runtime** 的状态，不再影响其他 runtime。
- `properties.c`：删除从未读写的 `g_exec_argv`。

### 附带修复：worker 内事件循环顺序

worker 线程原先直接 `uv_run()`，不 drain 微任务，导致 worker 内
`nextTick` 排在 `timer` **之后**（`["timer","nt1","nt2","p1"]`），违反 Node 语义。
改为在每次 `uv_run` 前后调用 `JSRT_RuntimeRunTicket()`，与主线程 `JSRT_RuntimeRun` 一致。

### 未改动（已确认非本次引入）

worker 完成后主进程不退出（`parent_async` 句柄只在 shutdown 时 `uv_close`）。
用**同一构建配置**的基线二进制与旧预编译二进制复测，两者同样不退出，
确认是既有行为，不在本轮范围。**注**：早期 A/B 曾误判为本次回归——原因是
`cmd | tail` 后取 `$?` 读到的是 `tail` 的退出码；改用 `cmd > file; echo $?` 后结论修正。

## 验证

| 检查 | 结果 |
|---|---|
| worker 内 `process` 属性数 | 60（与主线程一致），含 `nextTick`/`cwd`/`pid`/`emit` |
| worker 内全局对象属性泄漏（`wasmMemNew` 等） | 0 |
| 主线程 `process` 是否被 worker 污染 | `MAIN_CORRUPTED=NO` |
| worker 内事件循环顺序 | `nt1 → nt2 → p1 → timer`（Node 语义） |
| 4 worker 并发 + 主线程隔离 | `FAILURES=0` |
| `worker_linkage2.mjs`（8 worker 联动） | `bad: 0` · `RESULT: PASS` |
| `combo_stress.mjs`（150 轮混合负载） | `errors: 0` · `RESULT: PASS` |
| `linkage_stress.mjs`（200 轮） | `errors: 0` · `RESULT: PASS` |
| `error_audit.mjs` / `data_consistency.mjs` / `return_type_audit.mjs` / `clone_test.mjs` | 全 OK，0 FAIL |
| `eventloop_order.mjs`（主线程顺序） | 无退化 |
| process 语义 16 项（pid/cwd/env/argv/nextTick/hrtime/toStringTag/emit/removeListener…） | `FAILURES=0` |

源码 13 文件：`runtime.h`、`runtime.c`、`process_state.{h,c}`（新增）、`module.c`、
`events.c`、`process_node.{c,h}`、`signals.c`、`process_ipc.c`、`properties.c`、
`advanced.c`、`worker_threads.c`。
