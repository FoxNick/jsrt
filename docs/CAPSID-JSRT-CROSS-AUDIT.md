# capsid × jsrt 全面代码审计与优化增强方案

> 审计对象：`https://github.com/rowanellis-113/capsid`（已克隆至 `/tmp/capsid/capsid-main`）
> 审计范围：capsid 全部 2146 个文件 / 核心 18288 行 C++（`src/` + `include/`）+ 10 个引擎补丁；jsrt `src/` 251 个 C 文件 / 137153 行
> 结论口径：所有方案均区分「jsrt 现有 API 可直接落地」与「需改引擎/vendor」两类，不做无依据的推测。

## 1. 两个项目定位对比

| 维度 | capsid | jsrt |
|---|---|---|
| 目标 | 自托管 JS worker 沙箱（每 worker 一进程） | 通用 JS 运行时（Node 兼容层 + 嵌入 Nodecat 视频源） |
| 引擎 | QuickJS-Turbo v0.18.0-turbo.4 + txiki.js（**同一引擎家族**） | QuickJS-Turbo + libuv |
| 隔离 | 进程隔离 + Linux namespace/Landlock/seccomp/cgroup、Seatbelt、Job Object | 线程隔离（同进程多 runtime） |
| 运行时 API | txiki `TJS_NewRuntimeOptions`（mem_limit/stack_size/bootstrap） | 裸 `JS_NewRuntime()` |
| Node 兼容 | `node_compat.cc` 1370 行（env/nextTick/ALS/fetch 适配） | 148 个 node 模块 / 13.7 万行 |
| URL | **Ada URL 解析器**（`ada_c.h`） | 自研 URL 模块 10854 行（C） |
| 性能体系 | 3 条泳道（QPS / cold-start / density）+ 完整证据归档 | 19 项微基准 + gprof |

## 2. capsid 中值得借鉴的实现（按对 jsrt 的价值排序）

### 2.1 ★★★ URL：直接替换自研 URL 为 Ada URL（价值最高）

- **capsid 做法**：`src/worker/fetch_url.cc` 用 Ada（WHATWG URL 规范的参考 C++ 实现）提供 `URL` / `URLSearchParams` / 迭代器，仅在边界处理 QuickJS 的 WTF-8 孤立代理项（`UsvUtf8Guard`）。
- **jsrt 现状**：`src/url/` 10854 行手写 C，R41 刚做过 4 项零分配优化（`is_special_scheme`、`validate_url_characters` 等），单次 `new URL` 4.07 µs。
- **价值**：WHATWG URL 的边界语义（相对 URL 解析、IDNA、percent-encode 集、opaque path）长期是 jsrt 的兼容债来源；Ada 是规范参考实现，替换后兼容性与性能同时受益。
- **成本**：引入 Ada 单头文件依赖（MIT/Apache-2.0，需核对 license）；jsrt 的 `JSRT_URL` 结构体 API 需适配层。
- **风险**：jsrt 对 URL 有大量 WPT 定制行为（如 `path.normalize` 丢尾随分隔符这类既有偏差），替换需逐条 A/B 回归。

### 2.2 ★★★ 运行时资源限制（jsrt 完全没有）

- **capsid 做法**：`TJSRunOptions.mem_limit` / `stack_size` 显式设置；`JS_SetInterruptHandler` 驱动超时；`JS_SetJobHardUnwindHook` 处理 C++ 异常展开。
- **jsrt 现状**：`grep JS_SetMemoryLimit|JS_SetMaxStackSize` → **0 处**。即 jsrt 的 runtime **无堆上限、无栈上限**，`node:vm` 只用 interrupt handler 做超时。
- **价值**：这是生产级铁律（"无崩溃 bug"）的直接缺口——恶意/失控脚本可耗尽宿主内存并使栈溢出崩溃。
- **落地**：在 `JSRT_RuntimeNew()` 中新增 `JSRT_RuntimeSetLimits(rt, heap_bytes, stack_bytes)`，默认按设备档位（Android 建议 128MB 堆 / 1MB 栈），并在 `JSRT_RuntimeRunTicket` 的 job 循环中检查内存水位。

### 2.3 ★★★ TextDecoder：真实的多字节编码支持（jsrt 是"只认标签不实现"）

- **capsid 做法**：`src/worker/encoding_tables.cc` + `encoding_data/*.inc` 把 WHATWG Encoding 表以**静态 .rodata 索引表**形式暴露给 JS（`install_encoding_tables`），单字节表用 `kSingleByteIndexes` 名称→索引，多字节用 GB18030/Big5/JIS0208/JIS0212/EUC-KR 索引数组 + GB18030 range 表。
- **jsrt 现状**：`src/std/encoding.c` 1468 行，注释明说「we only actually support UTF-8 decoding but we accept the labels」——即 `new TextDecoder('gbk')` **不会抛错但按 UTF-8 解码**，是静默的语义错误。
- **价值**：中文场景（GBK/GB18030）直接受益；capsid 的「表在 .rodata、不占 JS 堆」做法还顺带减少 bootstrap 体积。
- **落地**：先做「表 + 索引」的数据结构移植（纯 C 数据），再逐编码实现解码器（UTF-16LE/BE 已有；GBK/Big5/EUC-JP/EUC-KR 按 WHATWG 表）。

### 2.4 ★★ 惰性全局（Lazy Global）：启动与首屏性能

- **capsid 做法**：`src/worker/lazy_global.h` 封装 `JS_DefineLazyGlobal(ctx, name, fn, flags)`，全局对象按需初始化。
- **jsrt 现状**：`JSRT_RuntimeSetupStdConsole` 等在 runtime 创建时**全量注册**几十个模块（`src/node/node_modules.c` 中 `JS_NewCFunction` 数十次）。
- **障碍**：jsrt 的 quickjs-turbo 头文件**没有** `JS_DefineLazyGlobal`（仅 capsid 的 vendor 分支有），需确认引擎侧是否已有该符号。
- **落地（低风险替代）**：jsrt 侧实现等价语义——把不常用的模块（`node:http2`、`node:vm`、`node:cluster`、`node:inspector`）改为**首次 require 时才注册导出**，而非 runtime 初始化时全量创建。

### 2.5 ★★ 冷启动证据链与基准方法论

- **capsid 做法**：`bench/SPEC.md` 定义不可变的测量协议（固定负载、5s 预热 + 15s 测量 × 5 轮、`taskset` 绑核、响应逐字节校验、PSS 内存归一化 QPS）；`bench/perf-evidence.md` 定义归档契约（每个产物 sha256、lane.json schema、machine/commit 身份）；`docs/evidence/<version>/` 按版本留档。
- **jsrt 现状**：19 项微基准 + gprof，但没有「协议化」的 lane、没有产物哈希与 commit 绑定、没有 PSS 内存归一化指标。
- **价值**：jsrt 的优化结论目前只能靠本机单次 A/B；capsid 的方法论能让结论可复现、可审计、跨机器可比——这与本项目「严格审计」的要求一致。
- **落地**：新建 `bench/lanes/`（startup / url / node-compat 三条 lane），每次发布产出 `lane.json` + `sha256sums.txt`，与 `docs/evidence/vX.Y.Z/` 对齐。

### 2.6 ★★ Worker 代际池与生命周期（对应 jsrt worker_threads 的健壮性）

- **capsid 做法**：`src/host/generation_pool.h` 的代际状态机（prepared → active → draining → dead）、`shared_ptr` pin 保证请求期间 slot 不被释放、最小负载调度、退避 + 熔断 + 启动信号量。
- **jsrt 现状**：`src/node/worker_threads.c` 有 `g_workers`/`g_reap_list`/`g_next_thread_id` 与 mutex，但**无代际/排空语义**，且 R42/R43 才刚把全局状态改为 `__thread`。
- **价值**：jsrt 的 worker 崩溃后没有 backoff/熔断，密集崩溃会形成重启风暴（DoS 放大）。
- **落地**：在 worker_threads 增加 per-worker 崩溃计数 + 指数退避 + 熔断窗口。

### 2.7 ★ 模块加载路径缓存（实施时发现真实热点与初判不同）

- **capsid 做法**：`src/common/flat_u64_map.h`，2 的幂容量、50% 负载、backward-shift 删除、零每请求节点分配（`mix_u64` 用 splitmix64 变体）。
- **jsrt 现状（初判）**：`module_cache`/`compile_cache` 用「数组 + 线性扫描」（`cache_module` 的查找是 O(n) 线性 strcmp）。
- **实测更正（R46）**：jsrt 的 `module_cache` 本身**已是哈希表**（`find_entry`），线性扫描占比 <0.5%（n=1 与 n=256 的 require 耗时几乎相同）；`compile_cache` 是**磁盘缓存**（key→文件路径），查找无内存哈希表。真实热点是 `jsrt_load_module` 在缓存检查**之前**执行 `jsrt_resolve_symlink()` → `realpath()`（实测 395 µs/call）。已按此实施 symlink 解析缓存（见 R46 报告），require 提速 6.4×。

### 2.8 ★ 引擎级补丁（高价值但成本高，需谨慎）

capsid 对 QuickJS/txiki 打了 10 个补丁，其中与 jsrt 相关性最高：

| 补丁 | 内容 | 对 jsrt 的价值 |
|---|---|---|
| `0001-quickjs-capsid-embedder-and-hard-unwind.patch` | C++ 异常不跨 ABI 边界 | jsrt 是 C 项目，无 C++ 边界，**不适用** |
| `0010-async-local-storage-slots.patch` | ALS 快照随 job 入队传播 | jsrt 有 `node:async_hooks`/`AsyncLocalStorage`，可实现**跨 await 的上下文保持**（jsrt 当前 likely 缺失） |
| `0002-quickjs-turbo-integration.patch` | QuickJS-Turbo 集成与字节码懒加载 | 提升引擎版本可获性能收益 |
| `0006-standards-event-target-and-fetch.patch` | 标准 EventTarget/fetch | jsrt 的 `src/std/event.c`/`fetch.c` 可对比补齐 |
| `0008-lws-dual-key-pool-and-h2-sid1-accounting.patch` | HTTP/2 连接池与流计数 | jsrt 有 http2，可借鉴连接池管理 |

## 3. capsid 中 jsrt 更优 / 不需要借鉴的部分

- **进程级隔离 vs 线程级**：capsid 的进程隔离更安全，但 jsrt 是嵌入式场景（手机端 Nodecat），进程模型不适用；jsrt 的 `__thread` 隔离（R43）已是等价语义的轻量方案。
- **C++ 化**：capsid 全 C++（RAII、std::string），jsrt 是 C 风格；不必整体改造，但可借鉴其 RAII 式的「资源即作用域」思路用于 jsrt 的 C 资源管理。
- **沙箱**：capsid 的 namespace/seccomp/Landlock 面向服务端多租户，jsrt 面向终端用户 App，不适用。

## 4. jsrt 自身待补的缺口清单（本次审计新增发现）

1. **无堆/栈上限**（§2.2）——生产级硬缺口。
2. **TextDecoder 非 UTF-8 静默错误**（§2.3）——语义正确性缺口。
3. **模块缓存 O(n) 查找**（§2.7）——性能缺口。
4. **worker 无退避/熔断**（§2.6）——可用性缺口。
5. **模块导出全量预注册**（§2.4）——启动开销缺口。

## 5. 建议实施顺序

| 阶段 | 内容 | 预期收益 | 风险 |
|---|---|---|---|
| P0 | 运行时内存/栈上限（§2.2） | 消除 OOM 崩溃与栈溢出崩溃 | 低（默认值可调，回归全绿需验证） |
| P0 | `TextDecoder` 未知编码抛 `RangeError`（合规修正，§2.3 的一半） | 消除静默解码错误 | 低（语义变更，需 WPT 对照） |
| P1 | compile_cache 开放寻址哈希表（§2.7） | 模块加载查找 O(n)→O(1) | 低 |
| P1 | 冷启动/URL/Node 兼容三条 bench lane（§2.5） | 优化结论可复现可审计 | 低（纯新增） |
| P2 | 惰性模块注册（§2.4 低风险变体） | 降低启动期 JSValue/Function 创建量 | 中 |
| P2 | worker 崩溃退避/熔断（§2.6） | 防重启风暴 | 中 |
| P3 | Ada URL 替换自研 URL（§2.1） | 规范一致性 + 性能 | 高（需完整 WPT 回归） |
| P3 | GBK/Big5/EUC-JP/EUC-KR 解码器（§2.3） | 中文场景兼容 | 中高 |

## 6. 实测基线（本次审计采集，供后续对比）

- jsrt `--version` 启动：40 / 25 / 34 ms（3 次，宿主 Ubuntu proot arm64）
- jsrt 空脚本：34 / 28 / 24 ms
- jsrt `new URL`：4.07 µs（R41 优化后）
- jsrt `crypto.createHash`：4.32 µs；`EventEmitter.emit`：0.368 µs；`JSON.parse`：0.538 µs；`Buffer.from(string)`：0.67 µs；`path.resolve`：0.52 µs
