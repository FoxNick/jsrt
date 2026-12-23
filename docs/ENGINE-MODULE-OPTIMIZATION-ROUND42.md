# Round 42：全项目严格审计（无泄漏 / 无崩溃 / 无悬空指针 / 运行时作用域 / 异常正确）

> R41 的性能优化集中在 URL 模块，用户指出应覆盖整个项目。本轮对 `src/` 全部 251 个 C 文件 / 137153 行做**分类全量扫描**，按铁律逐类定位并修复实证缺陷，不局限于单一模块。

## 1. 全项目分类扫描结果

| 审计项 | 扫描方式 | 结论 |
|---|---|---|
| `strtok` 线程安全 | 全项目 `strtok(` | 0 处实际调用（R38 已清零，仅剩注释） |
| `gets` / `alloca` | 全项目 | 0 处 |
| 静态 `JSAtom` | `static +JSAtom` | 原 5 处 → **清零**（跨 runtime atom 表索引错乱） |
| 静态 `JSValue` | `^static +JSValue +var` | 原 2 处 → **改为 `__thread`**（跨 runtime 句柄/引用计数损坏） |
| `sprintf` | 全项目 9 处 | 7 处缓冲充足；2 处 `node_crypto_dh.c` 堆溢出 → 修复 |
| `strcpy`/`strcat` | 全项目 86 处 | 逐处核对分配长度，无溢出 |
| 静态可变状态 | 219 处全量枚举 | 覆盖 console/node_timers 等 worker 可触达路径 |
| 异常字符串生命周期 | `JSRT_RuntimeGetExceptionString` 10 个调用点 | 1 处返回栈缓冲被 `free` → 修复 |

## 2. 已修复缺陷（按铁律分类）

### 2.1 悬空指针 / 内存泄漏
- **`src/runtime.c:495` `JSRT_RuntimeGetExceptionString`**：`JS_IsUninitialized(e)` 分支返回栈上 `char str[2048]`，而所有 10 个调用方都 `free()` 返回值 → 释放栈内存（未定义行为/崩溃）。改为 `strdup("Uninitialized exception")`。
- **`src/std/console.c` 4 处（time/timeEnd/count/countReset）**：末尾 `if (argc > 0 && label != JS_ToCString(ctx, argv[0])) JS_FreeCString(ctx, label);` 每次都会二次调用 `JS_ToCString` 并总是释放旧 `label`，导致：① 第二次分配的字符串泄漏；② 当首次 `JS_ToCString` 失败时用字面量 `"default"` 调用 `JS_FreeCString`（对非堆指针 free → 堆损坏）。改为 `bool label_needs_free` 精确记录首次分配。

### 2.2 跨 runtime / 线程作用域（worker 并发）
- **`src/node/vm.c:152` `js_vm_dont_contextify_val`** 与 **`src/node/node_buffer.c:12` `js_buffer_native_fill`**：进程级静态 `JSValue` 持有 runtime 内句柄，worker 间共享会交叉释放/引用错误 runtime 对象。按项目既有惯例（`src/std/assert.c:41`）改为 `__thread JSValue`（并显式初始化 `JS_UNDEFINED`）。
- **`src/node/events/event_error_handling.c`**：3 个只写不读的静态 `JSAtom` 改为空实现；`handle_async_rejection` 中 `JS_ValueToAtom` 返回值未 `JS_FreeAtom` 的泄漏一并修复。
- **`src/node/http/http_response.c` `__jsrtResPtr`** 与 **`src/node/stream/stream.c` `__jsrt_stream_impl`**：进程级静态 `JSAtom` 在 worker 各自 atom 表索引不一致时读写错误属性。改为每次 `JS_NewAtom(ctx, ...)` + `JS_FreeAtom(ctx, ...)` 成对局部使用；全项目静态 `JSAtom` 清零。
- **`src/node/node_timers.c`**：`immediates`/`immediate_count`/`next_immediate_id` 等 4 个进程级无锁静态改为 `__thread`（每 worker 独立 `uv_loop`），并补全 `malloc`/`realloc` 失败时的 OOM 检查与 `uv_close` 清理路径，消除空指针解引用。
- **`src/std/console.c`**：`timers`/`counters`/`group_level` 9 个无锁静态加 `uv_once_t` + `uv_mutex_t` 保护，临界区仅覆盖数组查改与缩进快照，不在持锁时做 I/O；补全 `realloc`/`strdup` 的 OOM 检查。

### 2.3 堆溢出
- **`src/node/crypto/node_crypto_dh.c:782/798`**：`js_malloc(ctx, 8)` 后用 `sprintf(buf, "%d", g)` 写 int32（最长 11 字节含 NUL），`g = -2147483648` 等输入堆溢出 3 字节。改为 16 字节 + `snprintf`。

## 3. 验证

- clean-first 全量重建通过，改动文件无新增编译告警。
- **语义逐字节 IDENTICAL**（与各自优化前二进制 A/B）：
  - `/tmp/r38/reg/` 8 项全量回归（audit_r19_21、audit_r23_24、eventloop_order、data_consistency、return_type_audit、error_audit、clone_test、linkage_stress）
  - `sem_scheme.cjs` 44 项、`sem_ipv4_host.cjs` 38 项、`sem_console.cjs`、Buffer/VM 专项
  - `/tmp/r39/ffi_sem.cjs` 13/13、R39 并发套件（props_conc、exitcode_leak、uaf、ffi_conc、other_conc）
- **排查但确认非本轮缺陷的既有偏差**（记录、不误改）：
  - worker 内 `console` 是 `worker_threads.c:565` 的最小对象（仅 `log`），无 `time`/`count`/`group`；`console.time` 在 worker 抛 `not a function` 属既有语义。
  - worker 结束后主进程不退出（既有）。
  - `require('worker_threads')` 无效，须 `require('node:worker_threads')`。

## 4. 仍存留的无锁进程级状态（未修改，超出已实证可触达范围）

`module.c` 的 `module_cache`/`global_runtime`、`node_https.c` 的 `connection_pool`、`domain.c` 的 `current_domain`、`diagnostics_channel.c` 的 `global_channel_map`、`node_timers.c` 之外的 `console`/`tty` 等仍有进程级静态状态；它们未在本轮复现出崩溃，且改造涉及接口/生命周期设计，不做猜测性改动。
