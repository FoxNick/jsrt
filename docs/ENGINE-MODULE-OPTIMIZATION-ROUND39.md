# Round 39：node:process 剩余进程级可变状态（并发堆损坏 + exitCode 跨 runtime 泄漏）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 每环境每用法复杂混合代码反复压测

## 范围

R36 把 `node:process` 的 JSValue 状态改为 per-runtime，R37/R38 清扫了 `strtok`。
本轮扫描 `src/node/process/` 与其余模块剩余的**无锁进程级可变静态**，逐项判定归属并修复。

## 缺陷 1（崩溃级）：`process.title` setter 的 free/strdup 竞态

`src/node/process/properties.c` 的 `g_process_title` 是进程级指针，setter 无锁执行
`free(g_process_title); g_process_title = strdup(title);`。两个 worker 线程交错时
会 double-free 或释放后写入。

实测（修复前，8 worker × 20000 轮）：

```
run1 EXIT=134  double free or corruption (fasttop)      SIGABRT
run2 EXIT=134  free(): double free detected in tcache 2 SIGABRT
run3 EXIT=134  malloc(): unaligned fastbin chunk ...    SIGABRT
```

## 缺陷 2：`process.exitCode` 跨 runtime 泄漏

`g_exit_code` / `g_exit_code_set` 是进程级静态。R36 遗漏了它们，导致 worker 设置
`process.exitCode = 42` 会改变**主线程** `process.exit()` 传给 `exit()` 的值。

实测（修复前）：

```
main process.exitCode = 42
LEAKED=true
```

Node 中每个 worker 有自己的 `process` 对象，`exitCode` 是该线程的局部属性，不应外溢。

## 缺陷 3（潜在）：teardown 释放其他 runtime 仍在读的指针

`jsrt_process_cleanup_properties()` 在**每个** runtime 释放时都 `free(g_exec_path)` /
`free(g_process_title)`，包括 worker runtime。`JSRT_RuntimeFree(ws->full_rt)`
（`worker_threads.c:1169`）会走到这里，使主线程后续读 `process.execPath` / `process.title`
成为 use-after-free。当前因 worker runtime 的释放被推迟到 shutdown 而未触发，属定时炸弹。

## 修复

| 状态 | 归属 | 依据 |
|---|---|---|
| `process.execPath` | **进程级 + uv_mutex** | Node 中是进程属性，worker 设置 title 会改整个进程名 |
| `process.title` | **进程级 + uv_mutex** | 同上 |
| `process.exitCode` | **per-runtime**（`JSRTProcessState`） | 每个 worker 有独立 process 对象 |

- `properties.c`：新增 `g_props_mutex` + `uv_once`（与 `platform.c` 的 cwd 缓存同一范式）。
  setter 在锁外 `strdup`，锁内只做指针交换，锁外 `free` 旧值；getter 锁内 `strdup` 副本后解锁。
- `jsrt_process_cleanup_properties()` 不再释放进程级指针（它们存活到进程退出）。
- `JSRTProcessState` 新增 `exit_code` / `exit_code_set`；`jsrt_process_get_exit_code_internal()`
  改为接收 `JSContext*`。

## 验证

### 并发

| 用例 | 修复前 | 修复后 |
|---|---|---|
| `props_conc.cjs` 8×20000 | **3/3 SIGABRT** | **5/5 通过** |
| `props_conc.cjs` 16×40000 | — | **2/2 通过** |
| `props_conc.cjs` 8×3000 短突发 ×6 | — | **6/6 通过** |
| `exitcode_leak.cjs` | `LEAKED=true` | `LEAKED=false`，主线程 `undefined` |
| `conc_all.cjs`（R38 全部 strtok 循环） | 通过 | 通过，8 worker 结果一致 |
| `other_conc.cjs`（stackTraceLimit / ELU / finalization） | 通过 | 通过 |

修复后各 worker 的 `n` 不再相同，这是**正确**语义：`title` 是进程级的，读到的是其他线程刚写入的值。

### 语义

`sem.cjs` 19 项断言全通过（exitCode 的 undefined/null 复位、非整数截断、字符串转换、负值、0；
title 的默认值/覆盖/空串/非 ASCII/长串；execPath 稳定性；**worker 的 exitCode 不污染主线程**）。

### 回归（对照修复前基线二进制，逐字节 diff）

`audit_r19_21`(48)、`audit_r23_24`(11)、`eventloop_order`、`data_consistency`、
`return_type_audit`、`error_audit`、`clone_test`、`linkage_stress`、R38 的 `sem.cjs`(32)
—— **全部 IDENTICAL**。

### 性能（`process.hrtime.bigint()`，30 万次）

| 用例 | 基线 | 修复后 |
|---|---|---|
| `process.exitCode` set+get | 0.512 µs | 0.519 µs |
| `process.title` set+get | 0.966 µs | 1.068 µs |
| `process.execPath` | 0.454 µs | 0.489 µs |
| `process.cwd()` | 0.544 µs | 0.545 µs |

`title` 的 +0.1µs 是一次 `strdup` + 一次 mutex（为消除 double-free 必需）；其余在噪声内。

## 评估后未改动

- `g_stack_trace_limit`（`error_stack.c`）、`g_finalization_next_token`（`stubs.c`）：
  整型原子读写，并发压测 8×20000 结果完全一致，无损坏。
- `metrics_enabled` / `base_idle_ns`（`perf_hooks_ext.c`）、`env_loaded`（`dns_resolve.c`）、
  `seeded`（`crypto_unified.c`）：lazy-init 标志，重复初始化是幂等的。
- `node_buffer.c` 的 `hex_pairs` / `b64_pairs` / `table`：**同值**重复初始化（幂等，无数据竞争后果）。

## 改动文件

`src/node/process/properties.c`、`src/node/process/process_state.h`、
`src/node/process/process.h`、`src/node/process/control.c`。
