# 引擎原生 API 深度利用（第四轮）

## 目标与原则

用户要求：深度利用 quickjs-turbo 引擎已有的接口/方法/特性（异常捕捉、模块回调、中断、JSON 导入等），
在精简代码的同时提高性能。铁律不变：严格 Node 标准、代码精简、无崩溃、无泄漏、稳定。

本轮对两路深度审计（异常/中断、模块/JSON）给出的候选点**逐条亲自核实**，
凡行为改变、stack 语义差异、或不可复现者一律否决，只落地有真实收益且语义等价的改动。

## 已落地改动（4 处，净减 44 行）

| # | 文件 | 改动 | 收益 |
|---|---|---|---|
| 1 | `src/node/node_util.c` | `util.types.isTypedArray` 从"JS_GetTypedArrayBuffer + 捕获异常"改为引擎原生 `JS_IsTypedArray`（即 `JS_GetTypedArrayType>=0`） | **40 万次检测 140ms→42ms，约 3.3 倍**；消除非 typed array 路径的异常抛出/捕获 |
| 2 | `src/node/node_util.c` | `util.format('%j')` 从"全局查找 JSON.stringify + JS_Call"改为引擎 `JS_JSONStringify` | 10 万次 26ms→19ms（约 27%）；省 4 次属性查找 + 1 次 JS_Call；不受全局 JSON 篡改 |
| 3 | `src/node/vm.c` | 跨 context 结构化克隆的 JSON fallback（2 处）改用 `JS_JSONStringify`/`JS_ParseJSON` | 省约 12 次 API 调用 + 2 次 JS_Call；用引擎内部 JSON，不受 monkey-patch，更符合 Node primordials |
| 4 | `src/std/dom.c` | DOMException 的 stack 模板从"取全局 Error 构造器 + JS_CallConstructor"改为原生 `JS_NewError` | 省 5 次 API 调用；免疫全局 Error 被篡改；更稳定 |

## 否决的候选点（附核实证据）

| 候选 | 来源 | 否决理由 |
|---|---|---|
| 删除手写 `js_std_dump_error`，改用库内原生版 | 审计 A1 | 原生版（`quickjs-libc.c:4773-4815`）会输出 `JS_IsError` 判定、`Caused by:` cause 链、非 Error backtrace，**改变全部 26 处错误输出格式**，影响 drpy-node 日志解析，违反稳定铁律 |
| `fs_promises.c` 14 处 + `event_error_handling.c` 用 `JS_ThrowPlainError` | 审计 C1 | 引擎 `JS_MakeError2`（`quickjs.c:8414`）中 `JS_PLAIN_ERROR` **不调用 build_backtrace**，会丢失 stack；原 `JS_NewError` 保留 stack 是正确行为，替换违反 Node 标准 |
| `std/dom.c` 用 JS_NewError 替代（已做，但 `error_stack.c` 同类未做） | 审计 C2 | `error_stack.c` 用 `__OriginalError__` 是**有意设计**：jsrt 替换了全局 Error（含 prepareStackTrace），必须用保存的原始构造器生成干净 stack；替换语义敏感 |
| 嵌套 vm 超时 handler 被清零导致父超时失效 | 审计 B1 | **实测不可复现**：内层 `runInNewContext(timeout=100)` 退出后，外层死循环仍被 100ms timeout 正确中断（两版一致）。基于不可复现判断不改 |
| `runtime.c` 异常字符串化改用 `JS_ToCString(e)` + 动态拼串 | 审计 A2 | 含 Node 特有 MODULE_NOT_FOUND/requireStack 逻辑，改输出格式须全面回归，收益不足 |
| 注册 `JS_SetHostPromiseRejectionTracker` | 独立发现 | 属功能补全而非精简/性能；jsrt 现有 `emit_unhandled_rejection`/`rejectionHandled` 为死代码（定义了无调用），接通会改变行为，风险高，不在本轮范围 |
| `vm.c` timeout setup/restore 抽 helper | 审计 B1 | 内部重构，非引擎 API 替换；收益微小，不动关键路径 |
| 动态 import 改用 `JS_SetDynamicImportFunc`/`JS_FinishDynamicImport` | 审计 | 需在 C 侧重做 Promise/错误/hook 语义，涉及事件循环，高风险 |

## 验证

- **编译**：x86_64 Release + Debug/ASAN 均通过。
- **功能**：`util.types.isTypedArray` 全类型覆盖（Uint8Array/DataView/ArrayBuffer/primitive/null 等）断言通过；
  `%j` 格式化（含混合格式、BigInt 异常吞掉不崩）通过；vm 跨 ctx 传输 + JSON fallback 冷路径通过；
  DOMException stack + 防全局 Error 篡改通过；nextTick/Promise 顺序、微任务压力、structuredClone 全部回归通过。
- **ASAN A/B**：改动版与基线版在 vm-transfer/vm-fallback 上泄漏量**逐字节一致**（40923B/45、52483B/59），
  证明这些是 vm 多 context 固有驻留，非本轮引入；无 double-free/UAF/越界。
- **端到端**：drpy-node 7s 启动，`/config?sub=all` 返回 79182 字节 / 261 站点，与基线一致。

## 结论

引擎原生 API 在前三轮已被深度集成，本轮可落地的新增点有限。所有落地改动均语义等价或更贴合 Node 标准，
并附量化收益；所有被否决点均给出可核实的技术证据。坚持"不为凑数而改、稳定优先"。
