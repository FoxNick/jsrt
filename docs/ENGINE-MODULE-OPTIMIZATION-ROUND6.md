# 模块加载提速（第六轮）—— 数据驱动：只做实测有收益的改动

## 背景与决策原则

用户质疑"缓存对冷启动没啥用"，并追问"是不是模块编译速度要提升""还有什么方法能提速"。
本轮不堆缓存，而是**先建立可量化 baseline，逐项 A/B 实测，只落地真正有收益且零语义风险的改动**。

对照五项候选方案逐条实测：

| 建议 | 实测结论 | 决策 |
|---|---|---|
| 1. builtin 模块懒注册 | **已完成**：`node_modules.c` 的 `init_module_with_deps` 本就是按需初始化+缓存，启动期无全量注册 | 无需重做 |
| 3. package.json 快速字段提取 | 实测每包完整 `JS_ParseJSON` 2 次，其中 format 检测那次只需 `type` 一个字段 | **落地** |
| 4. 目录项缓存 | 深层场景 200 模块=2000 次 access 仅 12ms（~6μs/次）；缓存正向结果会破坏"沿树就近查找"语义（不同模块命中不同版本） | 不采纳（收益小、风险高） |
| 10. PGO/LTO/march | `-O3 -flto=auto -march=native` 与纯 `-O3` 在 I/O 密集与 CPU 密集 perf-suite 上均无显著差异（`-O3` 已充分）；`march=native` 损害可移植性 | 不采纳 |
| 2. 全局快照 | 需改启动架构，收益不确定，风险高 | 不采纳 |

## 落地改动（建议 3）

**根因**：一次 `require('pkg')` 中，同一个 package.json 被完整 parse 两次：
1. `jsrt_resolve_package_exports()` —— 需要完整 exports 对象（必须保留）
2. `jsrt_detect_format_by_package()` —— **只需要顶层 `type` 一个字符串**，却也构造了整个 JSON 对象（含大型 exports/imports 嵌套对象）

raw text 缓存只省了文件 I/O，两次 `JS_ParseJSON` 构造 JS 对象的开销仍在。

**方案**：新增 `jsrt_pkg_scan_type()` + 纯 C 顶层字段扫描器 `scan_top_string_field()`：
- 沿目录树找最近的 package.json（与 `jsrt_parse_package_json` 同语义），复用 raw text 缓存
- 用深度计数器跳过嵌套 `{}`/`[]`，转义感知地扫描字符串，**不构造任何 JSValue**
- 只提取顶层 `type` 字符串；遇到不可信的 JSON 结构返回 false，回退完整 parse（兜底保证语义）

**改动文件**：
- `src/module/resolver/package_json.h`：声明 `jsrt_pkg_scan_type()`
- `src/module/resolver/package_json.c`：轻量扫描器实现
- `src/module/detector/format_detector.c`：type cache miss 时走轻量扫描，失败回退完整 parse；保持"找到/未找到/无 type"三态缓存语义

## 实测数据

Benchmark：冷进程加载 300 个带真实规模 package.json（~6KB，含嵌套条件 exports）的包。

| 指标 | baseline | 优化版 |
|---|---|---|
| 完整 `JS_ParseJSON` 调用次数 | 600 | **300** |
| 轻量扫描次数 | 0 | 300 |
| 加载耗时中位数 | ~31ms（峰值 47） | **~20ms（峰值 22）** |
| 提速 | — | **约 35%** |

插桩验证：`R6COUNT full_parse=300 fast_scan=300`，确认提速根因是消除了 format 检测那次冗余的完整 parse。

## 验证（全部通过）

- **编译**：x86_64 Release（全新目录）+ Debug/ASAN + Android arm64 Release 全通过
- **回归 A/B**：core（81 项）/ more（50 项）/ deep（48 项）逐字节一致（校准版 diff 为空）
- **语义专项**：ESM 包 / 子路径 exports / CJS 条件 exports / 无 type 包 —— baseline 与优化版输出完全一致
- **边界 JSON**：键/值转义、type 出现在嵌套对象（应忽略）、type 非字符串、畸形 JSON、大空格 —— 语义一致，扫描器正确跳过嵌套与转义
- **ASAN/UBSAN**：core/more/deep 零错误；边界用例零 UAF/越界；泄漏量与 baseline 逐字节一致（17311B/21，无新增）
- **修复记录**：初版扫描器存在 off-by-one（`key_text_len`/`vlen` 少算 1 字符，导致 type 提取为 "modul" 被兜底路径掩盖），经插桩发现并修复，修复后插桩确认 `key=[type] match=1 VALUE=[module]`。

## 交付

- Android arm64 Release 独立二进制（stripped），SHA 见提交记录
- drpy-node 端到端：本环境受既有 TLA 初始化问题（`randomUa is not defined`）影响无法出数据，但**该问题 baseline 与优化版逐字节一致**，与本次改动无关；模块加载语义已由上述专项测试充分覆盖。
