# 引擎模块优化 Round 7 — exports 轻量条件解析

## 背景

Round 6 用轻量 `type` 扫描（只读顶层 type 字段，不构造完整 JS 对象）把模块加载提速 ~35%，但 profiling 显示每个包仍有一次完整 `JS_ParseJSON` 无法绕开——来自 `resolve_package_exports`：它需要 `exports` 对象做条件匹配（`import`/`require`/`node`/`default`），当时判断"没法像 type 那样轻量扫描，语义风险高"。

本轮冷启动拆解 profiling（`clock_gettime` 分层插桩，见下文数据）证实：package.json parse 占热态加载 **54%**（13ms / 300 包），是唯一还值得动的大头。于是针对性实现 exports 的轻量条件解析。

## 冷启动拆解 profiling（决策依据）

插桩 `JSRT_RuntimeNew` / `JSRT_ReadFile` / `JSRT_ParseJSON` / CJS `JS_Eval(COMPILE_ONLY)` / `JS_EvalFunction`，热态中位数：

| 阶段 | 空脚本 | 300 包加载 | 占比 |
|---|---|---|---|
| 引擎初始化 | 2.4ms | 2.5ms | 10% |
| 文件读取 read | 0.02ms(1) | 5.0ms(601) | 21% |
| **package.json parse** | 0 | **13.0ms(300)** | **54%** |
| 编译 compile | 0 | 2.7ms(300) | 11% |
| 执行 exec | 0 | 0.3ms(300) | 1% |

结论：
- **compile 仅 11%** → 磁盘 bytecode 缓存不值得做。且代码中 `src/node/module/compile_cache.c` **早已实现**该机制（`module.enableCompileCache()`，落盘 `~/.jsrt/compile-cache/*.jsc`，默认 `enabled=false`）。实测：首次写入 4214ms（300 文件逐个 fsync），热命中 31ms vs 禁用 29ms——磁盘读字节码 I/O 完全抵消 2.7ms 编译收益，默认关闭是正确决定。
- **parse 54%** → 本轮目标。
- 真·冷启动（OS page cache 冷）首次 read 高达 487ms（601 次读），占 533ms 的 91%——进程内缓存无解，印证"缓存对冷启动没用"。

## 实现

新增 `jsrt_exports_scan_fast()`（package_json.c），从 raw package.json 文本**直接定向解析** exports 子路径，不构造任何 JSValue：

- **语义完全对齐** `jsrt_package_resolve_exports` + `resolve_conditional_export`：
  - string exports 仅 `.` 匹配；object exports 查 subpath，`.` 回退 `default` 键
  - 条件优先级 `require|import → node → default`，跳过 null/undefined
  - 数组/非字符串标量 → 无匹配（与现有实现一致，含"数组 fallback 走 main"的非标准行为）
  - `\uXXXX` + surrogate pair 正确 UTF-8 解码
- **安全兜底**：有界深度（32）、字符串转义校验、畸形/超深/不支持转义时返回 `definitive=false`，调用方回退完整 `JS_ParseJSON` 路径。规整包命中快速路径，复杂包安全回退。
- raw 文本复用 Round 6 的 `JSRT_PkgTypeCache`，无额外 I/O。

`jsrt_resolve_package_exports()`（npm_resolver.c）先走 fast path，`definitive=true` 直接返回；否则回退原完整解析。

## 数据

| 指标 | r6 (Round6) | r7 (本轮) |
|---|---|---|
| 300 包加载中位 | 30ms | **17ms（~43%↑）** |
| fast path 命中 | — | 300/300（零回退） |
| 完整 parse 次数 | 300 | ~0（规整包全跳过） |

提速高于 Round 6（35%），因为 exports 的 JSON 对象（含 41 个键的 exports map）比单 type 字段大得多，省掉的构造开销更多。

## 验证

- **语义 A/B（逐字节一致）**：15 个 exports 分支用例（顶层字符串/条件对象/嵌套/null 跳过/子路径/default 回退/数组 fallback/转义/数字条件/深嵌套）；11 个边界用例（顶层 null/数组/数字/缺条件/键转义/空白格式/长 JSON/条件顺序/空对象/surrogate）；4 个 ESM import 分支；19 个畸形/截断/超深 JSON fuzz 用例。
- **fast path 命中率插桩**：300 包 `fast=300 fallback=0 nomatch=0`；语义套件 `fast=13 fallback=2 nomatch=2`（复杂用例保守回退，语义仍全对）。插桩已撤销。
- **core/more/deep**：校准版 A/B 逐字节一致；原始版全绿；ASAN 三套零错误。
- **ASAN/UBSAN**：语义套件 + 300 包 + 19 个 fuzz 畸形 JSON 全部零错误、零新增泄漏风险。
- **端到端**：drpy-node 完整启动（"服务器启动成功"，端口 5757/57575），HTTP 200 返回 79KB/261 站点配置。
- **arm64**：qemu 下 core 回归 md5 与 x86 一致。

## 交付

- 分支 `opt/engine-modules`，commit 见 git log，已推送。
- arm64 stripped 二进制 + SHA，交付目录同步。
- remote URL 已脱敏（无明文 PAT）。
