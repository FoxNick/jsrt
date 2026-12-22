# Round 19：逐模块深入审计与按平台性能优化（第一轮）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 按平台最优方案增强性能。
> 新增铁律：每次审计都要模拟各种环境、各种用法和复杂混合代码，进行逐个方法反复压测。

## 方法论修正（关键）

发现 `Date.now()` 在 proot/Android 环境为 syscall，紧密循环计时会把被测值抬高 1000×（把 `util.inspect` 误测成 10ms，实际 10µs）。
**所有性能测量改用 `process.hrtime.bigint()`**，并新增时钟自检脚本 `bench_clock.mjs`（Date.now 0.31µs，empty fn 0.02µs，测量可靠）。

建立可复用压测框架（非共享目录 `data/local_workspaces/Jsrt/`）：
- `bench_suite2.mjs` 30 个高频 API 基线
- `bench_mixed.mjs` 复杂混合负载（Buffer/URL/path/inspect/JSON/events 交织）
- `bench_td.mjs` / `bench_ascii.mjs` / `bench_inspect*.mjs` / `bench_ctor.mjs` 等隔离测量

## 逐模块排查（本轮）

### 已排除的伪热点（严格 A/B 后回退，不留改动）
1. **`process.cwd()` ≈270µs**：C 微测试证明底层 `getcwd()` syscall 本身就是 276µs（proot 环境），非 jsrt 开销；path 模块已有按需优化。
2. **`util.inspect` "10ms"**：`Date.now()` 测量假象，实际 10µs。
3. **inspect 正则外提**：循环内正则字面量 vs 外提，独立测试差 30%，但集成到 `JSRT_INSPECT_JS` 后 inspect 无变化（turbo 已缓存正则），回退。
4. **inspect 静态缓存 fn**：per-ctx 缓存省 0.1µs 但引入跨 ctx 状态风险，混合负载无稳定收益，回退。
5. **Buffer ascii 快路径**：先扫描全字节再直传，1KB 反而变慢（0.85 vs 0.44µs，两次遍历），回退。
6. **LTO 编译优化**：GCC LTO 链接失败——`libqjs.a` 是预编译非 LTO archive，无法与 LTO 对象混合。这是架构约束（解释了 CMake 注释声称 ThinLTO 但实际未启用的原因），非缺陷。

### 保留的优化（有实测收益，多环境验证）
**TextDecoder ASCII 批量解码**（`src/std/encoding.c` 的 `JSRT_DecodeUTF8Chunk`）：
- 原实现逐 UTF-8 序列调用一次 `dbuf_put`，ASCII 字符串每字符一次函数调用。
- 新增 ASCII 快路径：连续 `<0x80` 字节一次 `dbuf_put` 批量复制。
- A/B（glibc, hrtime）：
  - 2B ASCII: 0.34→0.40µs（极短输入略慢，噪声级）
  - 43B ASCII: 0.53→0.25µs（**2.1×**）
  - 1KB ASCII: 6.18→0.85µs（**7.3×**）
- Android 静态二进制：1KB 从 7.5µs→0.96µs（**7.8×**）。
- 正确性：ASCII/2字节/4字节/混合/BOM/非法字节替换/stream 分块全部通过。
- HTTP/streaming body 绝大多数是 ASCII，真实场景收益显著。

## 验证
- glibc 审计构建 `--clean-first` 全量重编 0 error；18 组行为脚本全绿；GC 压力 `GC_STRESS_OK`；混合负载 45µs/iter 稳定。
- Android arm64 静态/Bionic 双二进制重编部署（static md5 `48327244…`、bionic `fa02b97a…`）。

## 交付
- 源码 1 文件：`src/std/encoding.c`（ASCII 批量解码快路径）。
- 双二进制已部署 `dist/android-arm64/` 与 `/sdcard/jsrt-dist/`。
- 审计跟踪文档 `docs/AUDIT-PERF-ONGOING.md`（持续更新）。

## 后续轮次计划
继续逐模块深入：URL 模块（10.8k 行）的 ParseURL 路径、util.inspect 嵌入式 JS、fs 异步核心、crypto subtle、HTTP/fetch、module 加载器。每轮严格 A/B + 多环境反复压测，只保留有实测收益且正确的改动。
