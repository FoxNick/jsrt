# 引擎原生 API 深度利用（第五轮）—— 消除自造轮子

## 目标

用户明确要求：铁律是安全底线，不是拒绝优化的理由。凡是能用引擎 API 解决的，就不要自造轮子。
本轮重新审视前几轮"论证后否决"的点，把其中**真正能用引擎原生 API 替代的自造实现**落地，
再做完整编译/测试验证，并产出生产环境 Android arm64 独立二进制。

## 重新审视后的结论

前几轮否决中被本轮推翻的两个（此前判断有误）：

1. **`js_std_dump_error` 手写 shim**（此前否决理由"原生版改变错误格式"）：
   经核实 `libqjs.a`（x86_64 + arm64）均导出原生符号，且原生版（`quickjs-libc.c:4773-4815`）功能**严格更强**：
   `JS_IsError` 判定 + 非 Error 生成 backtrace + 递归 `cause` 链。手写版仅取 stack，连错误名/消息都丢了。
   实测 nextTick 抛错：手写版输出只有 `at ...` 栈，原生版输出 `Error: NT-outer + stack + Caused by: Error: NT-inner-cause`，
   **更贴近 Node 未捕获异常输出**。这是纯增强，落地。

2. **`JS_ThrowPlainError` 替代手写 Error 构造**（此前否决理由"丢 stack"）：
   此前误判。引擎源码（`quickjs.c:8486-8510`）显示 `JS_ThrowPlainError` → `JS_ThrowError`，
   会根据调用上下文智能决定 add_backtrace（从字节码函数调用时自动补 stack）。
   实测 `FileHandle.write()` 关闭后错误：`name=Error msg=File handle is closed hasStack=true`，
   与手写版**逐字节一致**。落地。

仍维持否决的（附新核实）：
- `error_stack.c` 用 `__OriginalError__` 是有意设计（jsrt 替换了全局 Error + prepareStackTrace），非自造。
- `JS_SetHostPromiseRejectionTracker` 属功能补全、改行为，不在"精简/性能"范畴。
- 嵌套 vm 超时"缺陷"、字节码 `JS_ResolveModule` 缺失：均已实测/源码反证为误判（见第三/四轮）。
- compat 层（`JS_NewClassID`/`JS_GetTypedArrayType` 等）是 Bellard→NG 签名桥接，引擎无对应同签名 API，非自造。

## 落地改动（净减 28 行）

| 文件 | 改动 |
|---|---|
| `CMakeLists.txt` | 从 `JSRT_UTIL_FILES` 排除 `src/util/js_std_compat.c`，绑定 `libqjs.a` 原生 `js_std_dump_error`；删除冗余的显式源码条目 |
| `src/node/fs/fs_promises.c` | 14 处 `JS_NewError + JS_SetPropertyStr("message") + JS_Throw` → 一行 `JS_ThrowPlainError`（"File handle is closed"） |
| `src/node/events/event_error_handling.c` | 1 处同上（"Unhandled error event"） |

注：`fs_promises.c` 的 2 处 "Out of memory" 是把 error 传给 reject 回调而非 throw，语义不同，未替换。

## 验证（全部通过）

- **编译**：x86_64 Release（全新构建目录）+ Debug/ASAN 均通过；无 multiple-definition/undefined-reference。
- **符号绑定确认**：`strings jsrt | grep "Caused by:"` = 1，确认链接原生版而非手写版。
- **功能**：
  - 全套回归（r4-func/regress/order2/microstress/vm-transfer/vm-fallback/dom-test/fs-error/nexttick-error）全过；
  - 原生 dump_error 三类错误（Error / cause 链 / 非 Error 抛值）输出正确且不崩；
  - fs 错误 message/name/stack 与基线逐字节一致；
  - **drpy-node 端到端**：3s 启动，`/config?sub=all` 返回 79181 字节 / 261 站点，与基线一致。
- **ASAN A/B**：改动版与基线版在 nexttick-error/fs-error 上泄漏量**逐字节一致**（11401B/15、18827B/22）；
  全测试无 double-free/UAF/越界。
