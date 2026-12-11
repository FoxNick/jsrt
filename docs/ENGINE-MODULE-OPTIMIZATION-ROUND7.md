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

## 后置勘误：端到端无可观测收益（重要）

用户反馈"Ds 启动显示的耗时没变化，甚至感觉更慢"。复核后确认反馈属实，原因有三，均有实测证据：

1. **该计时数字不含模块加载**。`index.js` 第 1-2 行 `import {performance}...; const startTime = performance.now();` 是 ESM 静态 import——依赖树在打点前已加载完。实测对照：同样耗时模块，静态 import 写法打点 0.01ms，动态 import 写法 1231ms。故 `🚀 Server started in XXms` 从设计上就不会随模块加载优化变化。
2. **debug 日志是端到端大头，与解析优化无关**。Debug 版（1036 条日志字符串）墙钟 ~2.9s，Release 版（0 条）~1.4s，日志 I/O 吃掉近一半。交付 arm64 是 Release，无此项，但也非优化所能影响。
3. **drpy-node 真实启动无密集 package.json resolve 场景**。300 包/41 键 exports map 是人为放大的微基准；真实启动里解析开销被文件读取、fastify 初始化、控制器注册完全淹没。

干净 Release A/B（无日志，`/tmp/jsrt-build-rel/jsrt` 无模块优化 vs `/tmp/jsrt-r7-opt/jsrt` 全优化）各 5 轮：

| 口径 | 无优化基线 | r7 优化后 |
|---|---|---|
| 端到端墙钟 | 1383-1437ms | 1342-1397ms |
| Server started in | 85.9-90.6ms | 85.7-90.3ms |

两者均为噪声级波动，**无可观测差异**。结论：解析快提在微基准有效（43%），但打错了靶子——drpy-node 启动瓶颈不在 package.json 解析。后续若目标仍是"降低这个数字"，需转向量的是 `startTime` 之后的阶段（fastify onReady、`checkPhpAvailable`、`daemon.startDaemon`、控制器注册），而非继续优化解析。本轮 C 层优化本身正确、安全、无回归，予以保留。

## 勘误补充：turbo 执行快 ≠ 启动数字小

用户追问"turbo 不是比原版执行快吗，为何 ds 启动耗时没体现"。实测回答（2026-12-11）：

**纯 JS 稳态执行：turbo 确实快 ~1.38x**（`/tmp/turbo-official-x86/qjs` vs `/tmp/qjs_work_build/qjs_test_runner`，共用 `jsbench.js`，与 REPORT.md 的 1.44x 一致）：

| 项目 | turbo | 原版 | 加速 |
|---|---:|---:|---:|
| 整数循环 | 364 | 483 | 1.33x |
| 对象属性 | 233 | 351 | 1.51x |
| JSON | 139 | 339 | 2.44x |
| 正则 | 25 | 36 | 1.44x |
| 合计 | 1758 | 2418 | 1.38x |

**为何启动数字不体现**：turbo 加速的是 JS 字节码**稳态执行**（循环/属性访问/JSON），而 `Server started in XXms` 这 87ms 里主要是：
1. **模块加载/编译**（静态 import 提升，在打点之前，且 turbo 的 x86 侧无 native VM、编译路径与执行无关）；
2. **`checkPhpAvailable()` 在打点前 await**，内部 `execFileAsync('php -v')` 是 fork 子进程 + 进程 I/O，JS 执行加速对其无效；
3. fastify 初始化、控制器注册、文件读取。

这些环节要么是 I/O 等待，要么是一次性初始化，都不是"重复执行的 JS 热点"。turbo 的 property IC / 内建快路径优化的是后者中的热点循环，在启动这种"跑一遍就过"的路径上无处发力。真正能吃到 turbo 红利的是**服务启动后的稳态请求处理**（源解析、JSON 编解码、正则匹配等），那才是 1.38x 的用武之地。

一句话：turbo 让"跑起来之后"快，`Server started in` 量的是"跑起来之前"，指标错位。

### 请求级负载实测（turbo 红利的真实落点）

原版 qjs_final 无 Node 兼容层，跑不了完整 fastify 服务，故用**真实 ds 配置文本**（`index.json` 112KB）内嵌进基准脚本，模拟请求处理的核心计算。两引擎各 3 轮取中位：

| 负载 | turbo | 原版 | 加速 |
|---|---:|---:|---:|
| 大 JSON 解析（112KB） | 87ms | 166ms | **1.91x** |
| 对象遍历+字符串（站点列表构建） | 94ms | 173ms | **1.84x** |
| 规则正则扫描 | 103ms | 83ms | 0.81x（原版快） |
| 字符串拼接 | 40ms | 36ms | 0.90x |
| **合计** | **324ms** | **458ms** | **~1.41x** |

结论：turbo 在**大 JSON 解析、对象遍历**上快近 2x，正是 ds 解析站点配置/构建结果的核心动作，合计 1.41x 与稳态基准吻合。这印证 turbo 红利的方向——在服务运行期的请求处理上。`Server started in` 是启动前的 I/O 主导指标，与此类负载无关。

异常点：正则扫描（`/https?:\\/\\/|\\.m3u8|\\$crc|[{}]/g` 大文本）turbo 反慢 ~20%，与纯计算基准里"正则 1.44x"结论相反。已深入定位（见下），**结论：非 bug、不可安全在 C 层修、非 ds 瓶颈，保持原样**。

### 正则退化点深挖结论（不改）

拆分到具体模式（jsrt 交付引擎 vs 原版 qjs_final，112KB 文本）：

| 模式 | hits | jsrt | 原版 | 结论 |
|---|---:|---:|---:|---|
| `[{}]` 离散类 | 866 | 140ms | 58ms | 原版快 2.4x |
| `[()]` 离散类 | 538 | 141ms | 44ms | 原版快 3.2x |
| `\{` 单字面量 | 433 | 13ms | 24ms | **jsrt 快 1.8x** |
| `[a-z]` 单宽 range | 30214 | 677ms | 1528ms | **jsrt 快 2.3x** |
| `[a-zA-Z0-9]` 多 range | 39749 | 859ms | 2218ms | **jsrt 快 2.6x** |

规律：**离散小字符类** jsrt 慢、**单字面量/宽 range/大类** jsrt 快 2x+。

逐层源码 diff 定位（结论：两代引擎实现差异，非缺陷）：
- `REOP_range` 执行分支、`GET_CHAR` 宏、`re_emit_range` 编译：**逐字节相同**。
- 字节码 dump：`[{}]` 编成 2 个 range，`[()]`/`[a-z]`/`[ab]` 编成 1 个合并 range，`\{` 编成 `REOP_char`。离散类 range 更多、每轮多一次二分/试探。
- `lre_exec_backtrack` 全文 diff（各 549 行，48 行差异）：turbo 是 **QuickJS-NG 0.17 紧凑 bytecode ABI**——capture 索引用 1 字节（`*pc++`）、反向引用 2 字节，原版 bellard master 用 2 字节（`get_u16`）+4 字节。这是两代引擎的 **opcode 编码格式差异**。

**决策：不在 C 层修**。理由：①非缺陷，是 NG 0.17 vs bellard 的格式代差；②改 opcode 编码会波及全部正则语义，需重做 core/more/deep + ASAN + arm64，风险远高于收益；③该场景（离散小字符类高频匹配）不是 ds 瓶颈，ds 请求以大 JSON/宽类为主，turbo 在这些场景快 2x，综合仍净胜 1.41x。维持现状。
