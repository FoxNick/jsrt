# Round 32：libuv 事件循环与微任务逐模块审计

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 数据一致 · 异常能及时正确捕捉 · 提高性能。

## 审计范围

逐模块排查 libuv 事件循环与微任务：
- 主循环 `src/runtime.c`（JSRT_RuntimeRun / RuntimeRunTicket）
- 分散 drain 点：`src/std/timer.c`、`src/node/http/http_incoming.c`、`src/node/http/http_parser.c`、`src/node/vm.c`
- nextTick 队列：`src/node/process/process_node.c`
- 各 uv 使用模块（child_process/fs/net/http/timers/worker/abort）共 48 处 uv 调用

## 发现并修复（1 个真实缺陷）

### nextTick 回调异常未触发 uncaughtException
`src/node/process/process_node.c`：`jsrt_process_execute_next_tick` 中回调抛异常只 `js_std_dump_error` 打印（R30 修了 timer 和 microtask job，遗漏了 nextTick）。
- 修复：异常经 `jsrt_process_emit_uncaught_exception` 派发，未监听时兜底打印。
- 验证：`process.nextTick(()=>{throw ...})` 现触发 `uncaughtException` ✓。

## 确认健康（无需改动）

- **事件循环顺序**：同步 → nextTick（含嵌套）→ Promise → timer → immediate；I/O 回调内 nextTick/Promise 及时执行（http 回调只 schedule nextTick 的场景也正确）。
- **分散 drain 点**：timer/http_incoming/http_parser 的 `while (JS_IsJobPending) { JSRT_RuntimeRunTicket }` 虽外层 while 冗余（内层已排空全部 job），但仅多一次检查，无实质开销；nextTick 由主循环兜底，语义正确。按铁律不改（低收益）。
- **微任务性能基线**（hrtime）：nextTick ~1µs、Promise.then ~1.7µs、setImmediate ~5µs、setTimeout(0) ~7µs，均属合理范围；未发现可安全优化的算法热点。

## 验证
- 16 组行为脚本 + error_audit（25+ 路径）+ 事件循环顺序 + GC 压力 + Nodecat 三源端到端，全绿。
- Android 静态/Bionic 双二进制重编部署（static md5 `7f7f1e26…`、bionic `0602229c…`）。

## 交付
源码 1 文件：`src/node/process/process_node.c`。
文档 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND32.md`。
