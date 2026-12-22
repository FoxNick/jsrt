# Round 30：错误处理与返回类型全面审计

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 数据一致 · 异常能及时正确捕捉。

## 方法

构造 `error_audit.mjs`（25+ 错误路径）逐模块验证三件事：① 抛异常而非静默返回 ② 异常类型正确 ③ 可 try/catch 捕捉。另加异步异常捕捉测试（timer/microtask/rejection）。

## 发现并修复（6 个真实缺陷）

### 1. node_throw_error 一律抛普通 Error（系统性）
`src/node/node_modules.c`：所有 `NODE_ERR_*` 都用 `JS_NewError`，导致 `path.basename(123)` 抛 Error 而非 TypeError。
- 修复：按 code 选择构造器——INVALID_ARG_TYPE/MISSING_ARGS/INVALID_CALLBACK → TypeError，OUT_OF_RANGE → RangeError，其余 → Error；保留 code 属性。

### 2. path.join / path.resolve 非字符串参数静默转换
`src/node/node_path.c`：用 `JS_ToCString` 把数字 123 转成 "123"，Node 要求抛 TypeError。
- 修复：两处循环加 `JS_IsString` 检查，非 string 抛 `NODE_ERR_INVALID_ARG_TYPE`（resolve 路径先 free(resolved)）。

### 3. assert 抛的异常 instanceof AssertionError 为 false
`src/std/assert.c`：`create_assertion_error` 只设 `name` 属性，prototype 仍是 Error。
- 修复：缓存 AssertionError 构造器（per-thread），用它构造异常；`e instanceof assert.AssertionError` 现为 true，constructor.name 正确。

### 4. timer 回调异常未触发 uncaughtException
`src/std/timer.c`：异常只进 JSRT_RuntimeAddExceptionValue 打印队列。
- 修复：先调用 `jsrt_process_emit_uncaught_exception`，handled 则不再进打印队列；否则走原路径。

### 5. microtask job 异常未触发 uncaughtException
`src/runtime.c`：`JS_ExecutePendingJob` 返回 <0 时只 fprintf 堆栈。
- 修复：先 emit uncaughtException，未处理才打印。

### 6. unhandledRejection / rejectionHandled 从未触发
`src/runtime.c`：引擎有 `JS_SetHostPromiseRejectionTracker` 但 jsrt 未注册。
- 修复：注册 tracker——is_handled=false 调 `jsrt_process_emit_unhandled_rejection`，true 调 `jsrt_process_emit_rejection_handled`。
- 附带修复 `src/node/process/events.c` 默认 warning 用 `js_std_dump_error` 打印 "[uninitialized]" 的问题：改为从 reason.message 取文本。

## 验证

- error_audit 25+ 路径：全部 OK（Buffer/URL/JSON/zlib/crypto/fs/path/assert 错误类型与可捕获性）。
- 异步异常：timer throw → uncaughtException 触发；Promise.reject → unhandledRejection 触发；Promise.then throw → 正确 warning 带消息。
- 16 组行为脚本 + GC 压力 + worker 联动 + 综合联动 150 轮，全绿。
- Android 静态/Bionic 双二进制重编部署（static md5 `28ae6e56…`、bionic `12e3e306…`），error_audit 与 unhandledRejection 在 Android 上同样通过；Nodecat 三源端到端通过。

## 交付
源码 6 文件：`src/node/node_modules.c`、`src/node/node_path.c`、`src/std/assert.c`、`src/std/timer.c`、`src/runtime.c`、`src/node/process/events.c`。
文档 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND30.md`。
