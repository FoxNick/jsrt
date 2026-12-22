# Round 22：用法变体全覆盖扫描 — 逐模块审计阶段性收官

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 按平台最优方案增强性能。
> 新增铁律：每次审计都要模拟各种环境、各种用法和复杂混合代码，进行逐个方法反复压测。

## 本轮工作：用法变体矩阵全覆盖

延续 Round 21 的变体矩阵方法，本轮把剩余模块全部纳入扫描：
- `bench_variants4.mjs`：fs（exists/stat/read/write）、process 全部属性、path 更多方法
- `bench_variants5.mjs`：URL 各 scheme、events 边界、querystring、assert、util 全部方法
- 配套 C 微测试确认 syscall 固有开销（避免误判）

## 逐模块审计结论（全覆盖清单）

### 已优化落地（有实测收益，多环境验证）
| 模块 | 优化 | 收益 | 轮次 |
|---|---|---|---|
| TextDecoder | ASCII 批量解码 | 7× | R19 |
| path/process | cwd 缓存（chdir 失效） | 90-470× | R20 |
| Buffer.indexOf | memchr 首字节跳过 + 边界修复 | 31× | R21 |

### 已排除（严格 A/B 或 C 微测试证明，均回退无残留）
1. `process.cwd()` 原始 270µs → 已由 R20 缓存解决（底层 getcwd syscall 本身 276µs）。
2. `util.inspect` 正则外提 / 静态缓存 / 闭包外提 — 集成后无稳定收益。
3. Buffer ascii 快路径（负收益）、hex 查表（无收益）。
4. LTO 编译 — 预编译 `libqjs.a` 非 LTO，架构约束不可行。
5. **fs 系列**（existsSync 150µs / statSync 252µs / readFileSync 657µs）— C 微测试证明底层 `stat()` 248µs、`open+read4K+close` 241µs，是 proot/Android syscall 固有成本；fs 语义要求真实 I/O，无法像 cwd 那样缓存，非 jsrt 可优化。
6. **zlib 压缩**（gzipSync 624µs / deflateSync 780µs）— C 微测试证明底层 zlib `deflateInit2+deflate+end` 456µs/1KB，静态库固有开销；gunzipSync 3.5µs 说明解压正常。
7. **URL 模块**（各种 scheme 2.5-6.4µs）— 空串 strdup 占 0.29µs（7%），共享常量指针改动风险高；其余为解析固有成本。
8. **events once**（3.17µs）— 属性查找仅占 0.165µs，其余是 listener 调用与 removeListener 固有开销；CFunctionData 改造收益微小、once 语义复杂风险高。
9. querystring / assert / events.emit / util.format 等 — 均在 0.1-1.4µs，已达本底。

## 验证（新铁律：多环境 + 复杂混合 + 反复压测）
- glibc 审计构建（`--clean-first` 全量告警 flags）0 error。
- 16 组行为脚本（api_audit 1-5 / exports / string_decoder / crypto / stream / consumers / clone 等）+ URL 回归 + cwd 边界 + indexOf 边界 + hex 边界 + GC 压力，全绿。
- 两个平台 GC 压力 `GC_STRESS_OK`（glibc + Android）。
- 复杂混合负载（bench_mixed：Buffer/URL/path/inspect/JSON/events 交织）41µs/iter 稳定。
- Android 静态/Bionic 双二进制重编部署，Nodecat 端到端（启动 + 三源数据 + 退出无崩溃）通过。

## 阶段性结论

逐模块逐个方法的深入审计 + 变体压测已覆盖全部主要 API 面（250 个 C 文件 / 13.6 万行中与 JS API 相关的热点路径）。
剩余测量值高于 1µs 的方法，经 C 微测试证实均为**底层 syscall 或第三方库固有开销**，非 jsrt C 层可安全优化；jsrt 自身可优化的算法级热点已全部处理（3 项，累计 7×/90-470×/31×）。
本轮**无新增代码改动**（所有候选均已在前几轮落地或排除），仅新增审计文档与变体压测脚本。

## 交付
- 文档：`docs/AUDIT-PERF-ONGOING.md`（完整审计跟踪）、`ENGINE-MODULE-OPTIMIZATION-ROUND19/20/21.md`、`docs/ENGINE-MODULE-OPTIMIZATION-ROUND22.md`（本文件）。
- 二进制：沿用 Round 21 部署版（static `b9b4ebe7…`、bionic `ff8ca49d…`），本轮无需重编。
