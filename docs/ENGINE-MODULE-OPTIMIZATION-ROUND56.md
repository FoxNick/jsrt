# Round 56：异常路由 / 微任务 / VM 层边界 / GC 时效深审计

## 一、审计范围

按用户要求逐项深审计 385 个 C/H 源文件（不含 deps/），聚焦：

- 异常捕捉与处理链路（process 事件监听器 -> uncaughtException -> 延迟打印）
- 事件与微任务流程（nextTick / job queue / promise rejection tracker）
- 线程安全（worker_threads 的 uv_mutex + C11 atomic 使用）
- 数据类型准确性（size_t/int/unsigned long long 转换）
- 不越界（strcpy/strcat/memcpy 缓冲区）
- 不悬空（跨上下文引用、GC finalizer 与显式释放的所有权）
- GC 及时可靠（malloc_gc_threshold、内存上限、析构顺序）
- 引擎与 VM 层无错位偏移（src/node/vm.c 跨上下文 ctx 配对）

## 二、修复清单

### 1. src/node/process/events.c - 事件监听器异常被静默吞掉

emit_event() 中监听器回调抛异常时，原实现直接 js_std_dump_error(ctx)：异常被打印但**永远不会触发 process.uncaughtException**，用户注册的处理器形同虚设。

改为：JS_GetException -> jsrt_process_emit_uncaught_exception(ctx, e)，并按其它路径的约定分流：

- 有处理器 -> 交由处理器处理；
- 无处理器 -> 登记到 JSRT_RuntimeAddExceptionValue，由 JSRT_RuntimeProcessUnhandledExceptionValues 统一打印一次。

### 2. src/runtime.c - exit 阶段异常被丢弃

事件循环内 JSRT_RuntimeProcessUnhandledExceptionValues(rt) 在 while 循环**内部**执行，而 jsrt_process_emit_exit() 在循环**结束后**执行。于是 exit 监听器抛出的异常被登记进 exception_values 后再无人打印——process.on('exit', () => { throw ... }) 静默无输出。

修复：在 jsrt_process_emit_exit() 之后、return true 之前再调用一次 JSRT_RuntimeProcessUnhandledExceptionValues(rt)。

### 3. src/runtime.c - 微任务异常与其它路径输出不一致、且被处理后仍终止进程

JSRT_RuntimeRunTicket() 的 !handled 分支直接 js_std_dump_error_value()，缺少 "Uncaught exception:\n" 前缀，与 timer / immediate / 事件路径格式不一致；同时 handled == true 时仍 return false，导致**已被 uncaughtException 捕获的异常仍然终止整个事件循环**（与 Node 语义相反：Node 中处理器正常返回则进程继续运行）。

修复：

- handled == true -> 释放异常值并 return true，事件循环继续；
- !handled -> 登记到 exception_values，走与其它路径一致的延迟打印，并 return true 保持循环存活。

### 4. src/runtime.c - TLA tracker 产生虚假 unhandledRejection

JSRT_RuntimeAwaitEvalResult() 的 tracker 代码在 p.then(...) 的 reaction job 中执行 globalThis.__tla_error = e / globalThis.__tla_resolved = true。这两个赋值在 C 侧从未被读取（全仓 grep 无消费点），但 reaction job 运行于模块上下文，globalThis 未定义 -> ReferenceError -> 该 ReferenceError 被 promise rejection tracker 捕获 -> 打印**虚假的** (node) UnhandledPromiseRejectionWarning: globalThis is not defined。

实测可稳定复现：

    $ jsrt m5.js
    CAUGHT: qm boom
    (node) UnhandledPromiseRejectionWarning: globalThis is not defined   <-- 虚假

修复：删除两处无用的 globalThis 写入（保留 rejection 的 console.error 上报）。

### 5. src/runtime.c - JSRT_MAX_HEAP_MB 整数溢出

size_t limit = (size_t)mb * 1024u * 1024u; 缺少溢出检查。mb 取自 strtoull 且无上限，用户传入超大值时乘法回绕，得到**远小于预期**的堆上限，运行中表现为莫名的 OOM。32 位平台（armv7）上 mb >= 4096 即溢出。

修复：加入 mb > SIZE_MAX / (1024*1024) 判定，超限则忽略该环境变量（保持引擎默认无限制）。

### 6. src/runtime.c - 数组扩容缺少 OOM 检查 / 处理后指针悬空

- JSRT_RuntimeAddDisposeValue() / JSRT_RuntimeAddExceptionValue()：realloc 未检查返回值，失败时会覆盖旧指针并写入 NULL（悬垂指针 + 立即崩溃）。改为临时 grown 指针，失败时恢复 capacity 并释放该 JSValue（不泄漏）。
- JSRT_RuntimeProcessUnhandledExceptionValues()：遍历后未释放 exception_values 数组、未清零指针与 capacity（指针悬空）。已补齐释放与清零。

### 7. src/runtime.c + src/node/process/* - 未处理异常未设置退出码

Node 在未处理的 uncaughtException 后以**退出码 1** 结束。jsrt 之前只打印异常，退出码仍为 0。

新增 `jsrt_process_set_exit_code_internal()`（src/node/process/properties.c + process.h），在四条未处理异常路径上调用：
微任务（JSRT_RuntimeRunTicket）、timer（src/std/timer.c）、immediate（src/node/node_timers.c）、
process 事件监听器（src/node/process/events.c）。

用户显式设置的 `process.exitCode = N` 优先于隐式的 1（与 Node 一致）。
另外 JSRT_RuntimeRun() 在 `jsrt_process_emit_exit()` **之后**重新读取退出码，
使 exit 监听器自身抛出的未处理异常能反映到进程状态。

### 8. src/node/stream/readable.c - 'pipe' 事件发错了对象

`pipe()` 把 'pipe' 事件发到了**目标**流上，导致 `source.on('pipe')` 永不触发。
Node 在**源**流上触发 'pipe'，参数为**目标**流。

修复：`stream_emit(ctx, this_val /* source */, "pipe", 1, &dest)`。

### 9. src/node/stream/event_emitter.c + readable.c - on('data') 的延迟 resume 覆盖显式 pause()

`on('data')` 通过 process.nextTick 延迟调用 `resume()` 以进入 flowing 模式。
若用户在这期间显式调用 `pause()`，延迟的 resume 仍会把 flowing 置回 true 并派发缓冲数据，
违反 Node 语义（Node 中 on('data') 的 resume 是同步的，随后的 pause() 必定生效）。

修复：stream 对象上新增 `__jsrt_data_resume_pending` 标记
（定义于 src/node/stream/stream_internal.h）：
- `js_stream_on` 的 'data' 分支与 `pipe()` 路径置为 true；
- `js_readable_pause()` 置为 false（显式暂停取消待执行的 resume）；
- `js_stream_deferred_resume()` 检查该标记，为 false 则跳过 resume。

### 10. test/node/stream/test_readable_piping.js - 断言与 Node 语义不符

该用例断言 `'pipe'` 事件的参数是**源**流，而 Node 文档明确参数为**目标**流。
按项目"严格按 Node.js 标准"的铁律修正断言为 destination。

## 三、已核查确认无问题的项

| 方向 | 结论 |
|---|---|
| src/node/vm.c 跨上下文 ctx 配对 | JS_GetProperty/JS_GetOwnPropertyNames/JS_AtomToString/JS_ToCString 一律用 src_ctx；JS_NewObject/JS_SetProperty/JS_ReadObject/JS_ParseJSON 一律用 dst_ctx。**无错位** |
| child_ctx 释放所有权 | 成功路径由 js_vm_context_finalizer -> js_vm_defer_context_free 唯一释放；错误路径在 vmctx->child_ctx 赋值前 JS_FreeContext。**无双释放** |
| JSVMCrossFn finalizer / gc_mark 配对 | finalizer free(data)、gc_mark 标记 func/vmctx_ref，配对正确；JS_NewContext(rt) 使父子 context 共享同一 JSRuntime，JS_FreeValueRT 不存在跨 runtime 释放 |
| js_vm_cleanup_deferred 与 uv_walk | libuv uv__finish_close 不释放 handle 内存（内存归 embedder），free(st->timer) 合法，uv_is_closing 保护有效。**无 double-free** |
| 引擎 job queue | JS_EnqueueJob 用 js_dup 接管 argv，JS_ExecutePendingJob 执行后逐个 JS_FreeValue。与 src/std/microtask.c 的约定一致 |
| src/std/microtask.c | 回调异常不再被吞掉，经 JSRT_RuntimeRunTicket 路由到 uncaughtException |
| worker_threads.c 线程安全 | 全部共享状态用 uv_mutex_t 或 C11 atomic_*；g_workers_mutex 有 uv_once 保护 |
| strcpy/strcat 缓冲区 | module.c 的 path_join/try_extensions、http/module_loader.c、jsrt.c 路径拼接、esm_loader.c 导出串、minimal_readline.c 历史记录，缓冲区长度均已正确计算（含 NUL）；MAX_HISTORY 边界检查完整 |
| GC 时效 | 引擎 malloc_gc_threshold（默认 256KB）自动触发 GC；JSRT_MAX_HEAP_MB 提供堆上限；JSRT_RuntimeFree() 中先释放 dispose/exception 值再 JS_RunGC 触发 finalizer，顺序正确 |
| Android 平台分支 | child_process_spawn.c 的 linker64 路径、fs_sync_fd.c 的 API<24 preadv/pwritev 声明、navigator.c 的 platform 字符串，均正确 |

### 11. test/node/child_process/* - 用例的平台兼容性

修正异常处理后，异步回调里抛出的异常会正确地让进程以非零状态结束，
这暴露了两个依赖"异常被吞掉"才能通过的用例：

- `test_exec.js` 用 `/bin/sh`（Windows 上不存在）：在 Windows 上跳过，
  与 `test_spawn_shell.js` / `test_spawn_env.js` 的既有做法一致；
- `test_spawn_cwd.js` 把 `/tmp` 写死为 spawn 的 cwd：改用 `os.tmpdir()`，
  并在该目录不存在时跳过（Windows 用 %TEMP%，Android 没有 /tmp）。

## 四、验证

针对性脚本（Linux arm64 glibc 构建）：

| 用例 | 期望 | 结果 |
|---|---|---|
| t1 exit 监听器抛错、无处理器 | 打印 Uncaught exception: + 堆栈 | OK |
| t2 exit 监听器抛错、有处理器 | CAPTURED: listener boom | OK |
| t3 timer 抛错、无处理器 | 打印一次（无重复） | OK |
| t4 timer 抛错、有处理器 | CAPTURED timer: | OK |
| m3/m5 queueMicrotask 抛错 + uncaughtException | 捕获成功、**进程继续**、无虚假 rejection | OK |
| m4 queueMicrotask 抛错、无处理器 | Uncaught exception: 前缀 + 堆栈 | OK |
| m6/m7 正常 promise rejection | unhandledRejection 事件 / 默认警告 | OK |

全量 node 测试套件（180 例）：

- 本地 proot 环境：**179 PASS / 1 FAIL**（net_test_error_handling.js 的 "socket emits error on invalid hostname"）。
- 该失败经基线二进制复现，根因为**当前 proot 环境的 DNS 服务器对任意域名返回通配地址 2.0.0.0**（getaddrinfo 成功而非 ENOTFOUND），非代码回归；GitHub CI 与 Android 真机为真实 DNS，不受影响。

Android arm64 真机（180 例，真机 shell 同步分批顺序执行）：

- **175 个真实用例中 174 个通过**；唯一失败是 `dns/test_basic.js`。
  根因已用独立探针证实**与 jsrt 无关**：Android 二进制是动态链接 libc.so
  （`readelf -d` 显示 NEEDED libc.so），libuv 的 `uv__getaddrinfo_work()`
  直接调用动态 libc 的 `getaddrinfo()`。在同一台真机上用一个只调用
  libc `getaddrinfo()` 的独立小程序复现出完全相同的结果
  （`getaddrinfo -> 0 (ok)`，`addr=28.0.0.29`），
  说明该真机所在网络的 DNS 对任意域名做泛化解析，返回的并非 ENOTFOUND。
  jsrt 的 dns.lookup 与 libc 结果一致，实现正确；用例期望 ENOTFOUND，
  属于该网络环境下的预期差异（GitHub CI 为真实 DNS，不受影响）。
- 其余非零退出的文件均非测试用例：3 个聚合 runner
  （`constants/run-tests.js`、`querystring/run_all_tests.js`，其子测试单独跑全部通过）、
  1 个子进程 fixture（`fixtures/ipc_child.js`）、
  以及需要专用参数的 `compact/test_compact_node_disabled.js`
  （加 `--no-compact-node` 后 rc=0，`compact/test_compact_node_esm.mjs` 加 `--compact-node` 后 rc=0）。
