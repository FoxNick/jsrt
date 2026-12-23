# Round 43：清空全项目跨 runtime 全局状态（worker 作用域正确性）

> 延续 R42 报告第 4 节列出的剩余无锁进程级状态。R42 已清零静态 `JSAtom` 与静态 `JSValue`，本轮终检又发现 1 处进程级全局 `JSValue`（`current_once_wrapper`），并系统处理全部持有 runtime 资源或存在并发竞态的状态。

## 1. 架构原则

`worker_threads.c` 通过 `uv_thread_create` 为每个 worker 创建独立 OS 线程 + 独立 `JSRT_Runtime`/`JSContext`/`uv_loop`。因此：
- 任何 `JSValue`/`JSAtom`/`JSRT_Runtime*` 全局变量都是跨 runtime 悬空指针与双重释放源；
- Node 中 `require` 缓存、domain、diagnostics channel、`performance` timeline、HTTPS keep-alive 连接池、EventEmitter `once` 包装器均为 per-isolate 语义，应隔离到线程局部。

项目已有 `src/std/assert.c:41` 的 `__thread JSValue` 先例，本轮统一采用 `__thread` 隔离（无需跨 runtime 锁，无锁竞争，语义更贴近 Node）。

## 2. 本轮改动

| 文件 | 原状态 | 修复 |
|---|---|---|
| `src/node/events/event_helpers.c` + `event_emitter_core.c` + `events_internal.h` | `JSValue current_once_wrapper` 进程级全局（emit 期间保存 once wrapper，worker 并发互相覆写导致跨 runtime `JS_Call`/`JS_GetPropertyStr`） | `__thread JSValue`，3 处声明/定义统一 |
| `src/module/module.c` | `module_cache`（持有 `JSValue exports`）、`global_runtime`、`current_module_path`、`entry_module_path` 6 个进程级无锁静态；`cache_module` 的 `realloc`/`strdup` 无 OOM 检查 | 全部 `__thread`；补 OOM 检查 |
| `src/node/diagnostics_channel.c` | `global_channel_map` 持有 `JSValue subscribers` 数组及 `js_malloc(ctx,...)` 分配，跨 runtime 直接崩溃 | `__thread ChannelMap*` |
| `src/node/domain.c` | `current_domain` 持有 `JSDomain`（内含 `JSValue members/error_handler`） | `__thread JSDomain*` |
| `src/std/performance.c` | `perf_entries[1024]`、`perf_entry_count`、`performance_time_origin*` 进程级无锁（原注释错误假设单 JSContext） | 全部 `__thread`，每 worker 独立时间基准和 timeline |
| `src/node/node_https.c` | `connection_pool`、`max_pool_size` 无锁链表（socket/ssl 跨 runtime 双用） | `__thread` |

## 3. 验证

- 全量构建通过，无新增编译错误。
- **终检**：全项目 `src/` 下非 `__thread` 的全局/静态 `JSValue`/`JSAtom`/`JSRT_Runtime*`/`JSContext*`/`JSRuntime*` 变量 = **0**。
- **语义逐字节 IDENTICAL**（与改动前二进制）：
  - `/tmp/r38/reg/` 8 项全量回归全部 OK
  - `sem_dc.cjs`（diagnostics_channel）逐字节一致
  - `sem_once.cjs`：`ONCE_OK:7:0`
  - `/tmp/r39/ffi_sem.cjs`：13/13 pass
- 已知既有偏差（未改）：worker 结束后主进程不退出；`sem_dc.cjs` 中 unsubscribe 后 `hasSubscribers` 仍为 true。
