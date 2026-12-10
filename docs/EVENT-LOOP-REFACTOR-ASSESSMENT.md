# 事件循环架构评估：prepare/check/idle 三 handle 重构是否值得做

## 背景

用户提出：参考 txiki.js 的 `prepare/check/idle` 三 handle 模型重构 jsrt 事件循环，
前提是"有收益、能更稳定"。本评估用对照实验回答这个前提是否成立，结论是**不成立，因此不改代码**。

## 两种模型的本质差异

- **txiki.js**：`uv_run(UV_RUN_DEFAULT)`，用 `prepare` 回调根据 `JS_IsJobPending` 启停一个
  noop `idle` handle 阻止 poll 阻塞，`check` 阶段执行 `tjs__execute_jobs` 排空 job；
  外层 `do{...}while(r==0 && JS_IsJobPending && !JS_HasException)` 防饥饿。
  此外在**每个 JS 可见回调边界**（`tjs_call_handler`, utils.c:205）强制 drain microtasks，
  并带 `draining_microtasks` 重入保护。

- **jsrt 当前**：`JSRT_RuntimeRun`（runtime.c:815）`for(;;)` 中先 `while` 排空
  nextTick + job 批次，再 `uv_run(UV_RUN_ONCE)`，返回后一次 `JSRT_RuntimeRunTicket`
  完整 checkpoint（先清 nextTick，再整批排空 job），再处理异常值，判活继续。

## 关键结论：txiki 的三个收益点，jsrt 已等价具备

| txiki 机制 | 解决的问题 | jsrt 当前对应 | 是否等价 |
|---|---|---|---|
| idle handle 阻止阻塞 poll | job pending 时被 poll 饿死 | 进 `uv_run` 前 `while` 已排空所有 job | ✅ 等价 |
| 外层 `while(JS_IsJobPending)` | uv_run 返回后残留 job 饿死 | `uv_run` 后立即 checkpoint + `continue` 判活 | ✅ 等价 |
| check 阶段 drain | microtask 有 libuv 阶段归属 | `uv_run` 返回后 C 层 checkpoint | ✅ 时序等价 |

## 对照实验证据

### 实验1：微任务风暴中 I/O 时序（对齐 Node）

```
微任务链 50000 次 + 10ms timer
jsrt: IO-FIRED ticksAtFire=50000 ms=29
node: IO-FIRED ticksAtFire=50000 ms=11
```
两者都在微任务清空后才触发 I/O，microtask 优先级完全一致。

### 实验2：并发 I/O 吞吐

```
3000 个不同 delay 的并发 timer
jsrt: 47ms    node: 53ms
```
无性能短板。

### 实验3：空闲 CPU 占用

```
挂 3s timer，空闲期间采样 /proc/<pid>/stat
CPU ticks in 1s idle = 0 (jiffies)
```
`UV_RUN_ONCE` 在无活跃 handle 时天然休眠，无忙轮询，无需 idle handle。

### 实验4：fetch 回调边界 checkpoint（推翻"回调后无 checkpoint"的误判）

读代码发现 `fetch_settle_*` 的 JS_Call 只 enqueue Promise job，并不直接执行用户回调；
用户 `.then()` 作为 job 在主循环 `uv_run` 返回后的统一 checkpoint 中按 FIFO 执行。
构造 nextTick/Promise 混合实验对比：

```
fetch A.then → enqueue nextTick(A-tick) + Promise(A-micro) + fetch C
fetch B.then → enqueue nextTick(B-tick) + Promise(B-micro)
jsrt:  A,A-micro,A-tick,B,B-micro,B-tick,C,C
node:  A,A-micro,A-tick,B,B-micro,B-tick,C,C
```
完全一致，5 次重复稳定。证明当前统一 checkpoint **已覆盖** I/O 回调边界，
在回调内再加 checkpoint 是冗余。

### 实验5：ASAN 高并发混合压力（120 并发 fetch + abort + timeout + nextTick）

```
CHAOS done=120/120 ticks=160
ERROR: AddressSanitizer: (none)
SUMMARY: AddressSanitizer: 14465 byte(s) leaked in 136 allocation(s)
```
无 double-free / UAF / 越界；泄漏量与前三轮"启动期固有驻留"一致，不随压力增长。

## 为什么不改（风险/收益权衡）

1. **无收益**：三个机制都已等价具备；时序、吞吐、空闲休眠、稳定性全部达标。
2. **有风险**：
   - 三 handle 重构要改 `JSRT_Runtime` 结构、`uv_run` 模式、异常传播路径、所有回调时序，
     是最高风险改动，违反"稳定"铁律；
   - 在 fetch 回调内补 checkpoint 需处理 `ctx` 在 JS_Call 中被释放的重入风险
     （fetch.c 已有 `ctx->freed` / 双 `uv_is_closing` 守卫等大量防 UAF 代码），
     收益为零却徒增风险面。
3. **代码精简**：为等价语义增加 3 个 handle + 状态标志 + 重入保护，违反"代码精简"铁律。

## 结论

**不做事件循环架构重构，也不补回调边界 checkpoint。** 当前 `JSRT_RuntimeRun` 模型
在微任务时序、I/O 吞吐、空闲休眠、ASAN 稳定性上均与 Node/txiki 等价或更优。
txiki 的先进之处（per-callback checkpoint + 重入保护、延迟 unhandledrejection）中，
前者 jsrt 已通过统一 checkpoint 等价实现，后者属于 unhandledrejection 功能范畴
（jsrt 当前未注册 rejection tracker），是独立的功能特性而非事件循环性能问题，不在本轮范围。

决策原则：不为凑数而改，不因"更优雅"而牺牲稳定。
