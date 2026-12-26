# Round 53：对照 capsid 全补丁栈的深度审计——worker 模块线程值、queuing strategy 全局、主脚本路径真实化、死代码清理

## 一、审计范围与方法

深入对照 capsid 全部 10 个补丁（0001 embedder/hard-unwind、0004 restricted-core/microtasks、0006 EventTarget/fetch、0007 WASI gates、0008/0009 lws 连接池/DNS 预解析、0010 ALS 已于 R52 借鉴）与 `js/node/*.js` 宿主层，逐项核对 jsrt 现状：

| capsid 能力 | jsrt 现状 | 结论 |
|---|---|---|
| hard-unwind 跨 job 终止 | worker_interrupt_handler 已覆盖 busy loop；terminate 后挂起微任务实测安全（rc=0 无崩溃） | 已有等价物 |
| EventTarget / AbortController / CustomEvent / structuredClone / fetch / Headers | 全部存在 | 无缺口 |
| diagnostics_channel（Channel/tracingChannel） | 已有（含 Node 22 facade） | 无缺口 |
| AsyncResource / TracingChannel | 已有 | 无缺口 |
| getBuiltinModule（Node 22.3+） | 已有，行为正确 | 无缺口 |
| DNS 预解析/连接池（0009） | jsrt http/net/dns 裸 `uv_getaddrinfo`，无缓存 | **可选优化，未实施**（当前网络栈经 llhttp 分层，侵入改动风险大于收益，留作后续轮次） |
| queuing strategy 全局类（0006 相邻面） | 缺失 | **本轮补齐** |
| worker 内模块线程值 | **偏差** | **本轮修复** |

## 二、修复 1：worker 内 `require('node:worker_threads')` 返回主线程值（真实 Node 偏差）

`JSRT_InitNodeWorkerThreads` 硬编码 `isMainThread: true` / `parentPort: null` / `threadId: 0`——在 worker 线程内同样如此，导致 Node 最惯用的

```js
const { parentPort } = require('node:worker_threads');
parentPort.on('message', ...);
```

在 worker 内即崩（`cannot read property 'on' of null`）。而 worker 全局已挂有正确命名空间（R51 时已存在），模块 init 却不使用。

修复：worker 运行时（`rt->worker_script_mode`）下从全局 `worker_threads` 命名空间取线程真实值回填模块对象；主线程路径不变。实测：worker 内 `isMainThread=false`、`threadId=1`、`parentPort` 为真对象且与全局一致（`globalMatch=true`）。

顺带修复 Worker 构造器：`{filename: "/path"}` 对象形式的路径此前被当作 eval 源码（`/tmp/...` 被解析为正则字面量报 `invalid regular expression flags`），现在统一按文件读取。

回归资产：`bench/worker-module-surface.cjs` + `worker-module-surface-child.cjs`（eval 模式 + filename 模式 + 主线程值不变，全部通过）。

## 三、修复 2：补 `ByteLengthQueuingStrategy` / `CountQueuingStrategy` 全局类

Node 18+/Web Streams 的标准全局，jsrt 缺失（`stream/web` 模块的导出列表已包含这两个名字，但全局取到 undefined）。按 WHATWG 规范实现：

- `ByteLengthQueuingStrategy.size(chunk)` = `chunk.byteLength`（缺省 0）；
- `CountQueuingStrategy.size(chunk)` = `1`；
- 构造器接受 `{ highWaterMark }`，并透传给既有 streams 实现的 queuingStrategy 读取路径。

实测：构造、`size`、`highWaterMark`、配合 `new ReadableStream(source, strategy)` 全部正确。

## 四、修复 3：主脚本 `__dirname` / `__filename` 真实化

主脚本一直是合成值 `"."` / `"__main__.js"`（Node 为绝对路径），使 `path.join(__dirname, 'child.js')` 解析出不存在路径——本轮 worker 回归测试即被此绊住。修复：`JSRT_CmdRunFile` 在 entry_path 解析成功后，用 `jsrt_cli_dirname(entry_path)` 覆写全局 `__dirname`，`__filename` 设为绝对 entry path。实测 `__dirname=/tmp`、`__filename=/tmp/r53-dir.cjs`。

CommonJS 模块内部的 `__dirname`/`__filename`（module_api.c 的 wrapper 注入）本就正确，不受影响。

## 五、修复 4：死代码清理（代码精简铁律）

- 删除 `src/std/fetch.c`（1539 行）+ `src/std/fetch.h`：`JSRT_RuntimeSetupStdFetch` 全仓库无调用点（runtime.c:300 已注释）、二进制无符号、仅靠 `file(GLOB_RECURSE src/std/*.c)` 被编译。其注释明言被 `src/http/fetch.c`（含 SSL 的 llhttp 版）替代。
- 清理 `src/runtime.c` 的 include 与注释残留调用。
- Android 产物复核：`SetupStdFetch` 符号 0 处。

## 六、审计结果

arm64 主验证二进制（/tmp/audit-arm64）：
- 8 项回归（audit_r19_21 / audit_r23_24 / eventloop_order / data_consistency / return_type_audit / error_audit / clone_test / linkage_stress）全部 IDENTICAL；
- sem 套件：sem_p0 21/21、sem_scheme 44/44、sem_ipv4_host / sem_exceptions / sem_symlink 全 rc=0；
- ALS 专项 7/7、方法专项 8/8；
- worker-recovery 输出与 R51 基线逐字节一致（rc=1 为测试设计拒绝路径）；
- terminate 挂起微任务/定时器场景 rc=0 无崩溃；
- 全局面探测：41 项 Node 全局全部就位（此前缺 2 项 queuing strategy）。

Android arm64（/tmp/r52-android，NDK r30）：
- 358/358 编译成功，PIE、PT_TLS 存在、`ByteLengthQueuingStrategy` 符号链入、死代码符号 0 处。

## 七、未实施 / 后续

- DNS 预解析 + 连接池（capsid 0009）：有价值但侵入当前 llhttp 网络分层，收益需先测（当前无长连接高并发负载证据），留待后续轮次；
- capsid 0001 的 embedder/hard-unwind C API：jsrt 的 worker interrupt handler 已覆盖现有场景，全量 C API 面无直接需求；
- `QJS_ASYNC_LOCAL_STORAGE=OFF` 构建路径仍未构建（交付恒为 ON）。
