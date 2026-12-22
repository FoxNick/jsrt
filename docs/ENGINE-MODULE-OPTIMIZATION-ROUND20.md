# Round 20：cwd 缓存 — 平台最优方案（最大热点，~100-470×）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 按平台最优方案增强性能。
> 新增铁律：每次审计都要模拟各种环境、各种用法和复杂混合代码，进行逐个方法反复压测。

## 本轮方法

沿用 Round 19 建立的 `process.hrtime.bigint()` 精确压测框架，逐模块扫描剩余热点。
`bench_suite2.mjs` 里 `path.resolve(abs)` 用绝对路径只有 0.3µs（已优化过），但补测**相对路径**用法后发现大热点。

## 根因

`path.resolve(相对路径)` 每次调用 `getcwd()` syscall；`process.cwd()` 同样是裸 `getcwd()`。
C 微测试证明：此环境（proot/Android）`getcwd()` 本身约 276µs/call——这是平台 syscall 成本，Node.js 自身在进程内缓存 cwd、只在 `chdir()` 时刷新。jsrt 之前没有缓存。

## 修复（3 个 C 文件）

1. `src/node/process/platform.c`：
   - 新增 thread-local cwd 缓存 `s_cwd_cache[4096]`（空串表示未缓存，合法 cwd 非空）。
   - `jsrt_process_getcwd()` 优先从缓存返回；缓存未命中才 syscall 并填充缓存（含 Android `/proc/self/cwd` fallback 与空串兜底，行为不变）。
   - `jsrt_process_chdir()` 成功后失效缓存。
   - 新增 `jsrt_process_invalidate_cwd_cache()` 统一失效入口。
2. `src/node/process/process_platform.c`：第二套 `jsrt_chdir()`（process_fs.c 使用）的两平台分支也调用失效函数，避免死代码复活时缓存陈旧。
3. `src/node/node_path.c`：两处直接用 `getcwd()` 的地方（`js_path_resolve` 相对路径补齐、`js_path_relative` 按需 cwd）改为 `jsrt_process_getcwd()`，使 path 模块也走缓存。
4. 头文件 `process.h` / `process_platform.h` 声明失效函数。

## 实测收益（hrtime，多环境）

| 方法 | 优化前 | 优化后 | 倍率 |
|---|---:|---:|---:|
| `process.cwd()` (glibc) | 291µs | 0.75µs | **~388×** |
| `path.resolve('a/b')` (glibc) | 273µs | 2.7-3.6µs | **~90×** |
| `path.resolve('a','b/c')` (glibc) | 300µs | 0.8-1.0µs | **~330×** |
| `path.resolve('.')` (glibc) | 297µs | 0.63µs | **~470×** |
| `path.resolve('a/b')` (Android静态) | ~250µs | 2.78µs | **~90×** |

绝对路径 resolve 不受影响（仍 0.3µs，本来就不调 getcwd）。

## 各种环境/用法压测（新铁律）

- 正确性脚本 `cwd_test.mjs`：初始 cwd、cwd()==resolve('.')、resolve 相对路径、mkdir+chdir 后缓存失效、resolve('.')/resolve('x') 用新 cwd、chdir 回原目录、path.relative —— 全部通过。
- 双 chdir 路径：主 `jsrt_process_chdir` 与第二套 `jsrt_chdir` 都失效缓存。
- 线程隔离：缓存为 `__thread`，worker 线程各自独立。
- 18 组行为脚本 + URL 回归 + GC 压力 `GC_STRESS_OK` + 混合负载（43µs/iter 稳定）全绿。
- Android 双二进制重编部署（static md5 `8def6f80…`、bionic `2efa7bef…`）。
- Nodecat 端到端（静态二进制）：启动 `migu catalog ok`，jinpai 8080B / huajuan 11939B / muou 5681B，退出无崩溃。

## 语义说明

Node.js 的 `process.cwd()` 返回进程当前工作目录，实现上缓存并在 `chdir` 时刷新；外部进程在引擎之外 `chdir` 的情况超出单进程 JS 语义（Node 同样不感知）。本实现与该语义一致。

## 交付

- 源码 4 文件：`src/node/process/platform.c`、`process_platform.c`、`node_path.c`、`process.h`、`process_platform.h`。
- 双二进制已部署 `dist/android-arm64/` 与 `/sdcard/jsrt-dist/`。
- 跟踪文档 `docs/AUDIT-PERF-ONGOING.md` 更新。
