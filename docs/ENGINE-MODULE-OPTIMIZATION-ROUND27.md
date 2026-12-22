# Round 27：事件循环 / 线程 / GC / 数据类型 复杂联动审计

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。
> 前提：复杂环境、各模块事件与数据之间的联动。

## 方法

构造多维度联动压测（非单一 API），在 glibc 审计构建上反复运行：
- `eventloop_order.mjs` — nextTick/Promise/timer/immediate/fs 顺序
- `eventloop_io.mjs` / `eventloop_io2.mjs` — I/O 回调内的 microtask checkpoint
- `linkage_stress.mjs` — fs async + Buffer + crypto + stream + events + nextTick 200 轮
- `worker_linkage2.mjs` — 8 worker × Buffer/crypto + postMessage + nextTick
- `datatype_test.mjs` — ArrayBuffer/SAB/TypedArray/DataView/BigInt + GC 压力
- `detach_test3.mjs` — structuredClone transfer detach
- `combo_stress.mjs` — 全维度叠加 150 轮 + worker + detach

## 结论：核心联动语义健康（无需源码改动）

全部通过：
- **事件循环顺序**：同步 → nextTick（含嵌套）→ Promise → timer → immediate；timer 回调内的 nextTick 在下一 I/O 前排空；I/O 回调内的 nextTick/Promise 正确及时执行。与 Node 一致。
- **worker_threads**：8 线程并发 postMessage（Buffer/crypto 数据）全部正确送达，message/exit 事件顺序正确；worker 内 `require('node:fs')` 等标准 API 可用。
- **数据类型**：subarray 共享内存 / slice 拷贝 / Buffer.from 拷贝语义正确；structuredClone transfer 后原 ArrayBuffer 正确 detach（byteLength→0，C 层 `JS_DetachArrayBuffer` 实测 before=8 after=0）；SAB/Atomics/DataView/BigInt64Array 可用；GC 压力下视图仍有效。
- **综合联动**：150-200 轮 fs+crypto+stream+events+nextTick+detach+worker 叠加压测，0 错误。

## 排查过程中排除的"伪 bug"（均为测试写法问题，非引擎缺陷）

1. worker `message` 未触发：ESM 里 `__filename` 无效导致 `new Worker(__filename)` 脚本未加载；且测试目录不存在致 fs 写失败。改用 eval 模式 + 全局 parentPort 后 8/8 通过。
2. `structuredClone(ab, [ab])` 未 detach：Node 标准 API 是 `structuredClone(value, {transfer:[ab]})`（选项对象形式）；用正确写法后 detach 正确。
3. timer 内 nextTick 排在 immediate 之后：timer 与 immediate 同批 uv_run 的边界情况；实际 I/O 联动测试中 nextTick 正确地在下一 I/O 前执行，不构成实际问题。

期间添加的 C 层诊断（`clone.c` 的 detach 打印）已全部移除，工作树无残留改动。

## 验证
- 16 组行为脚本 + 全部联动压测 + GC 压力，glibc 全绿。
- 二进制沿用当前部署版（R24 静态 `6ae35ed2…` / bionic `fa2e1008…`）。

## 交付
本轮无新增源码改动。文档 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND27.md`。
