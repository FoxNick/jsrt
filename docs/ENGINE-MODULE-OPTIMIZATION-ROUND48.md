# Round 48：P2 worker 崩溃退避/熔断（capsid worker_recovery 适配）

> 依据 `docs/CAPSID-JSRT-CROSS-AUDIT.md` §2.6。capsid 的 `WorkerRecoveryPolicy` 是「代际池 + 自动替换」场景的控制面；jsrt 是线程内多 runtime、显式 `new Worker()` 模型，自动重跑脚本会重复执行用户逻辑，因此本轮只移植**应用触发重启时的失败预算、指数退避、抖动与稳定重置**，不隐式重启。

## 1. 改动

- `src/node/worker_threads.c` / `src/node/worker_threads.h`、`src/runtime.h`、`src/runtime.c`
  - 新增 per-parent-runtime 的 `JSRT_WorkerRecoveryState`（仅 C 时间戳与字符串键，无 `JSValue` / 跨 runtime 状态），由 `jsrt_worker_recovery_free()` 在 runtime 销毁时释放；`JSRT_WORKER_RECOVERY=1` 时按需创建，默认完全保持既有行为。
  - 按任务键（文件路径 + argv，或 eval 源码）维护有界滚动窗口（每脚本最多 65 条事件、每 runtime 最多 128 个脚本，空闲脚本可淘汰），避免不同任务的失败互相影响，也避免任意脚本增长导致内存无界。
  - 只有真实 worker 失败（运行时创建失败 / 顶层异常 / 顶层未处理 rejection）消耗预算；正常退出、主动 `terminate()` 与 shutdown 不计费。失败 `exit` 事件现在带非零退出码与 `error` 事件（同步 / 异步均通过父 runtime 的 `parent_async` 通知）。
  - 触发退避时仅在新 worker 线程内等待，父事件循环保持响应；等待期间可被 `terminate()`/shutdown 中断（`waiting_backoff` 标志避免对未初始化的 async 发信号）。
  - 滚动窗口内失败次数超过 `max_events` 时熔断窗口剩余时间，新实例立即以 `exit(2)` + `error("Worker recovery circuit is open")` 失败；窗口过期后半开恢复。连续稳定时长达到 `stable_reset_ms` 时重置指数退避计数，但保留崩溃预算事件（与 capsid `observe_worker_stability` 一致）。
  - 退避参数经环境变量配置：`JSRT_WORKER_RECOVERY_{MAX_EVENTS,WINDOW_MS,BACKOFF_INITIAL_MS,BACKOFF_MAX_MS,JITTER_BP,STABLE_RESET_MS}`，默认值 5 / 10000ms / 50ms / 2000ms / 1000bp / 30000ms；抖动用脚本内容 + 失败次数的确定性哈希，无跨线程共享 PRNG。
  - 补齐构造器早期失败路径的 mutex / 句柄 / `recovery_key` 释放，避免新增资源泄漏。

## 2. 实测检查

- `bench/worker-recovery-base.cjs`（默认关闭恢复）：正常 `exit(0)`；失败 `exit(1)` + `error("Worker script failed")` —— 通过。
- `bench/worker-recovery.cjs`（`max_events=5, window=5000ms, initial=100ms, max=400ms, jitter=0`）：连续失败进入退避（第 4 次实测延迟 489ms），第 6 次熔断 `exit(2)`，独立脚本不受影响 —— 通过。
- `bench/worker-recovery-boundary.cjs`（`max_events=2, window=100ms`）：窗口过期后半开允许重试；`terminate()` 不计失败预算，后续新实例正常 —— 通过。
- 既有回归 8 项与 `/tmp/r41/sem_p0.cjs` 21/21：全部逐字节 IDENTICAL / 通过。

## 3. 未验证部分

- 未在 Android 真机跑恢复测试（仅宿主 Ubuntu proot arm64 构建与验证；本轮未改 Android 链接配置）。
- 未在 `JSRT_WORKER_RECOVERY=1` 下做长时间并发压力测试；窗口状态的有界性与锁覆盖已按代码审查确认。
