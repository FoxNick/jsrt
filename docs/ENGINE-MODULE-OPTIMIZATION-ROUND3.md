# 引擎与模块深度优化 · 第三轮（事件循环 / nextTick / 定时器）

> 基线：`opt/engine-modules` 分支 tip `f4da883`（第二轮优化后）
> 铁律：严格 Node.js 标准、代码精简、无崩溃、无泄漏、运行稳定
> 参照：`saghul/txiki.js`（vm.c/timers.c/utils.c）事件循环模型，只借鉴有真实收益且低风险的部分

## 一、本轮核心：nextTick 队列 O(n²) → O(1) + 执行顺序对齐 Node

### 1.1 性能缺陷
`src/node/process/process_node.c` 原实现每次出队用 `memmove` 前移整个数组，单次入队 N 个 nextTick 的总出队成本为 O(N²)。
A/B 实测（x86_64 Release，同一脚本 `/tmp/jsrt-bench/nexttick.js`）：

| N | 基线 | 优化 | 变化 |
|---:|---:|---:|---|
| 5000 | 5ms | 2ms | -60% |
| 20000 | 63ms | 7ms | -89% |
| 50000 | 423ms | 13ms | **约 32 倍** |

**改法**：引入 `next_tick_head` 头索引，出队 O(1) 且不搬移元素；消费槽位清零避免悬挂 JSValue 引用；队列耗尽时双指针归零复用底层数组；扩容前若 `head>0` 先把有效区间紧凑到头部再 realloc（摊还 O(1)）。

### 1.2 语义缺陷（Node 一致性）
原 `JSRT_RuntimeRunTicket` 是「一个 Promise job → 一个 nextTick」交替，实测顺序为 `P1,N1,P2,N2`，而 Node 标准是 nextTick 队列优先全部清空、再跑 Promise 批次：

```
基线: promise 1, nextTick 1, promise 2, nextTick 2
优化: nextTick 1, nextTick 2, promise 1, promise 2  (= Node)
```

**改法**：把 `JSRT_RuntimeRunTicket` 定义为**一次标准的 microtask checkpoint**：
1. 先 `while (has_next_tick)` 清空整个 nextTick 队列（含回调内新入队的 nextTick）；
2. 再 `while (JS_ExecutePendingJob(...) > 0)` 把 Promise/microtask 队列作为一个批次排空。

job 内入队的 nextTick 留到下一个 checkpoint 处理，与 Node「Promise reaction 不抢占当前 job 批次」一致。四场景（基本顺序、nextTick 内嵌 nextTick、Promise 内入队 nextTick、混合）逐行比对，输出与 Node 完全一致。

### 1.3 泄漏加固
`jsrt_process_node_cleanup` 负责释放 nextTick 全局数组中残留的 JSValue，但**全仓无调用点**（运行时析构 `jsrt_process_cleanup` 未覆盖它）。在 `JSRT_RuntimeFree` 的 `jsrt_process_cleanup` 之后补上调用——此刻 runtime 仍存活，`JS_FreeValueRT` 有效。正常退出时队列通常已空，此为防御性修复（异常退出/队列残留场景）。

## 二、定时器：immediates 数组只增不减修复

`src/node/node_timers.c` 的 `remove_immediate` 原仅把槽位置 NULL，`immediate_count` 永不递减，反复 `setImmediate`/`clearImmediate` 会让数组无界增长，且查找/删除线性扫描含大量 NULL 槽位。改为 **swap-with-last**：O(1) 删除、`count--`、无空洞。纯数据结构改动，不改语义。

## 三、引擎原生 API 替换（补齐前两轮遗漏）

| 位置 | 手写实现 | 改为 | 理由 |
|---|---|---|---|
| `src/node/module/sourcemap.c` 2 处外部 `.map` 解析 | 全局 `JSON.parse` + 临时 JS 字符串 + `JS_Call` | `JS_ParseJSON(ctx, buf, len, ...)` | 免临时字符串/全局查找、不受 monkey-patch 影响；`read_file_contents` 保证零终止，满足 API 约束 |
| `src/runtime.c` TLA 返回值检测 | 探测 `then` 属性 + `JS_IsFunction` | `JS_IsPromise`（引擎 brand） | 零查找；**修复语义 bug**：导出名为 `then` 的函数原本会被误判为 Promise |

`JS_NewSettledPromise`/`JS_JSONStringify` 在 fetch/parser/clone 的既有路径已是原生实现，不动。

## 四、主循环精简

`src/runtime.c` `JSRT_RuntimeRun` 中 `has_pending` 在 while 排空后恒为 false，`UV_RUN_NOWAIT` 分支从未触发（死代码）；`counter` 自增但未使用。删除两者，固定 `uv_run(UV_RUN_ONCE)`。无行为变化。

## 五、txiki.js 调研结论（借鉴与不借鉴）

借鉴：完整 microtask checkpoint 模型（本轮 1.2）、定时器 O(1) 索引思路（本轮二）。
不借鉴（理由充分）：
- **prepare/check/idle 三 handle 精确阶段桥接**：需重构事件循环架构，风险高，违反"稳定"铁律；jsrt 现有循环已借鉴过 txiki 思路。
- **回调边界强制 drain**：jsrt 已在 timer/http 回调内 drain，本轮完整 checkpoint 已覆盖。
- **uthash 定时器 / worker 线程 / mimalloc 统一分配器**：单 runtime 场景收益低或架构不适用。
- **txiki 的模块加载**：全同步且无磁盘字节码缓存，jsrt 的 `compile_cache.c`（LRU/版本校验）更完整，**反向更优**。

## 六、验证结果

- **功能**：nextTick 四场景顺序与 Node 逐行一致；微任务混合压力 20000+20000 全对；sourcemap 外部 `.map` 加载正常；TLA（default=7）与导出 `then` 模块正常；util.format `%j`、structuredClone、timers/promises、Promise 异常传播均与基线一致。
- **端到端**：drpy-node 71ms 启动，`/config?sub=all` 返回 79182 字节/261 站点，多源并发链路正常。日志中的 `must be called with new`（Python 守护）经 A/B 确认为**基线既有**问题，与本轮无关。
- **稳定性（ASAN）**：无任何 `ERROR: AddressSanitizer`（无 double-free/UAF/越界）；泄漏量恒定——空启动/5万压力/混合压力均为 14KB 量级/17-19 allocs，3 次重复完全一致，不随压力增长；泄漏栈全部指向引擎 `arena_malloc_large`/`js_realloc_rt` 固有驻留（前两轮结论一致）。

## 七、改动文件清单

```
src/node/process/process_node.c   nextTick 头索引 O(1) 出队 + 扩容紧凑 + cleanup 区间 + 状态复位
src/runtime.c                     Microtask checkpoint 顺序 + nextTick cleanup 调用 + JS_IsPromise + 主循环精简
src/node/node_timers.c            immediates swap-remove O(1)
src/node/module/sourcemap.c       2 处 JSON.parse -> JS_ParseJSON
```
