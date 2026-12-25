# Round 47：性能测量泳道（capsid 方法论移植）与 P2 实施结论

> 延续 `docs/CAPSID-JSRT-CROSS-AUDIT.md` 的 P1-bench lane 与 P2 惰性模块注册。本轮把测量体系建成，并**用实测否决了两个看似合理的优化**。

## 1. 新增：可复现的性能泳道（`bench/lanes/`）

借鉴 capsid 的 `bench/SPEC.md` + `bench/perf-evidence.md`，按 jsrt 规模裁剪：

| 文件 | 作用 |
|---|---|
| `bench/lanes/SPEC.md` | 泳道协议：固定参数、证据完整才封存、身份绑定、保留原始轮次、中位数抗噪 |
| `bench/lanes/workload.mjs` | 三组工作负载：`url`（4 项）、`node-compat`（6 项）、`startup`（1 项）；`process.hrtime.bigint()` 计时，1 轮弃权 + N 轮测量取中位数 |
| `bench/lanes/run-lane.sh` | 泳道 runner：记录 git commit/tree 状态/机器信息/二进制 sha256；测量失败即拒绝封存（exit 3）；用 sha256sums.txt 封存每个文件 |
| `bench/lanes/ab-interleave.sh` | A/B 交替测量（capsid 协议：两侧交替、丢弃预热），消除冷热缓存偏差 |
| `bench/lanes/require-ab.mjs` | require 首启成本 A/B 负载 |
| `bench/lanes/summarize.py` | 泳道汇总：逐工作负载中位数对比 + 变快/变慢清单 |
| `docs/evidence/r46/` | 首份归档证据（lane.json + 原始样本 + sha256sums.txt） |

**协议要点**：参数经**环境变量**传递（jsrt CLI 只识别固定开关，其余 `--xxx` 会被当作脚本参数）。

## 2. P2「惰性模块注册」——jsrt 已具备，无需改造

capsid 用 `JS_DefineLazyGlobal` 延迟全局初始化。实测 jsrt：

- `JSRT_RuntimeSetupNodeGlobals` 只全局注册 **1 个** 模块（Buffer），其余按需加载；
- `node_module_cache` 已实现 per-runtime 模块对象缓存：首次 `require('node:crypto')` = 1880 µs，第二次 = **14 µs**（134×）。

结论：**jsrt 已是惰性模块加载**，P2 无需实施。

## 3. 被实测否决的优化（诚实记录）

### 3.1 fs 模块的 JS 源码缓存（已回退）

- 假设：`fs_module.c` 中两段 JS 源码（`cls_js` ≈3.5 KB、`glob_js` ≈1.8 KB）用裸 `JS_Eval` 编译，改用项目既有的 `jsrt_cached_fn` 可省编译时间。
- 插桩实测：两段编译各 0.1–0.5 ms。
- **但交替 A/B 测量显示无差异**（base fs=4017/4118/4127/4331/5090 µs vs cached fs=4114/4130/4278/4310/4484 µs）：因为 `node_module_cache` 已缓存整个模块对象，第二次 require 不再进入 `JSRT_InitNodeFs`，`jsrt_cached_fn` 无触发机会。
- 结论：**改动无收益，已回退**（`fs_module.c` 无 diff）。

### 3.2 冷启动耗时归因修正

- 首次测量 `require('node:fs')` = 4.5–4.9 ms，插桩后发现 `fs_promises_init` 仅 0.089 ms、JS 编译 1.2 ms —— 主体开销是**文件系统缓存冷启动**（首次访问目录），不是代码开销。
- 稳定态（缓存热）下：path 163 µs / fs 1137 µs / events 4 µs / crypto 254 µs。
- 结论：不可把冷态一次性开销当作代码热点优化。

## 4. R46 整体 A/B（lane 归档）

`jsrt_pre_dc`（R46 前）vs `jsrt`（R46 后），5 轮中位数：各项差异均在 ±7% 噪声内——符合预期，因为 R46 优化的是 **require 路径解析**（已单独验证 -84.6%）与**运行时限额**，不触及这些热路径。lane 工具的价值正在于此：能区分真实变化与噪声。

## 5. 后续候选（按预期收益）

| 候选 | 依据 | 状态 |
|---|---|---|
| require 路径解析进一步优化（`jsrt_resolve_path` 仍在缓存命中路径上） | require 仍有 317 µs/次 | 待做（需保证 specifier+base 键正确性） |
| worker 崩溃退避/熔断 | capsid 有，jsrt 无 | 待做（P2 可用性） |
| GBK/Big5/EUC-JP/EUC-KR 解码器 | capsid 用 .rodata 索引表 | 待做（P3） |
| Ada URL 替换自研 URL | 规范一致性 | 待做（P3，风险最高） |
