# Round 31：数据一致性 — EventEmitter 异常中断语义

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 数据一致 · 异常能及时正确捕捉。

## 发现并修复

### EventEmitter.emit 中 listener 抛异常后仍继续执行后续 listener
`src/node/events/event_emitter_core.c`：原实现在 listener throw 后取异常、尝试 emit 'error'，但**不中断循环**，继续调用后续 listener。
- 后果：数据一致性被破坏——收集器/状态机在第一个 listener 已失败后仍被后续 listener 修改；异常被替换为 error 事件（Node 标准是异常直接冒泡给 emit 调用者）。
- 修复：listener 抛异常时立即 `return JS_Throw(ctx, exception)`，释放 listener/events_obj/event_name 后中断，不再执行后续 listener，也不转发为 error 事件。
- 验证：`data_consistency.mjs` 的 emit throw 从 2（两个 listener 都执行）变为 1（Node 正确）；未监听 error 仍抛错、已监听 error 仍正常、once 抛错后仍正确移除。

## 返回类型一致性审计（无问题）

`return_type_audit.mjs` 覆盖 26 个方法：Buffer 系列全返回 Buffer、crypto.digest 依编码返回 Buffer/string、path 系列返回 string、Object.keys/values/entries 返回 array、Array 方法、find 未命中返回 undefined、fs 同步方法类型一致 —— 全部符合 Node 标准。

## 数据一致性边界审计（无问题）

`data_consistency.mjs`：Buffer 部分写入失败原数据不变、JSON reviver 抛错正确传播、URL 赋值失败 href 不变、Buffer.from 失败原数据不变、sort 比较器抛错数组不变、structuredClone 失败原对象完整、循环引用 clone 正确 —— 除 emit（已修）外全部通过。

## 验证
- 16 组行为脚本 + error_audit（25+ 路径）+ GC 压力 + worker 联动，全绿。
- Android 静态/Bionic 双二进制重编部署（static md5 `a4324b82…`、bionic `ab2ed6c6…`），emit 语义与 Nodecat 三源端到端通过。

## 交付
源码 1 文件：`src/node/events/event_emitter_core.c`。
文档 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND31.md`。
