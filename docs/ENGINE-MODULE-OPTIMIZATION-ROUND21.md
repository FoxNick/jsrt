# Round 21：用法变体矩阵扫描 — Buffer.indexOf 31× + zlib 排除

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 按平台最优方案增强性能。
> 新增铁律：每次审计都要模拟各种环境、各种用法和复杂混合代码，进行逐个方法反复压测。

## 方法：用法变体矩阵

单一基线（bench_suite2）只测每个 API 的一种用法，会掩盖热点（Round 20 的 path.resolve 相对路径就是例子）。
本轮新增 `bench_variants.mjs` / `bench_variants2.mjs` / `bench_variants3.mjs`，对 Buffer/crypto/zlib/path/URL/events 的**不同输入规模与编码变体**做矩阵压测。

## 保留的优化：Buffer.indexOf 首字节快速跳过（31×）

`src/node/node_buffer.c`：
- 原实现正向搜索逐位置 `memcmp`（4KB 找 6 字节 needle 在末尾 → 4090 次 memcmp）。
- 新增 `memchr` 按 needle 首字节快速定位候选位置，只在候选处 memcmp；单字节数值搜索也改用 memchr。
- 修复优化引入的边界：`needle_len > buf_size` 时 `buf_size - needle_len` 下溢会越界读（返回垃圾值/潜在越界）——显式返回 -1。
- A/B（hrtime）：`Buffer.indexOf(needle@4KB)` 12.19µs → 0.39µs（**31×**，Android 0.32µs）。
- 正确性：found/notfound/offset/hex/Buffer needle/UTF-8 multibyte/lastIndexOf/includes/needle 长于 buf/空 buf/byteOffset 边界 —— 全过（14 项）。
- 全回归：18 组行为脚本 + GC 压力 + 混合负载（41µs/iter，略优于基线 43µs）全绿。

## 排除项（严格 A/B 后回退）

1. **gzipSync/deflateSync 623/780µs（1KB）**：C 微测试证明底层 zlib `deflateInit2+deflate+end` 对 1KB 就要 456µs——这是静态 zlib 库在此环境的固有开销（gunzipSync 仅 3.5µs 说明解压路径正常），非 jsrt C 层可安全优化，属第三方库限制。
2. **Buffer.from(hex) 查表解码**：256 项查找表替代分支函数，1KB 从 9.4µs → 9.7µs（无收益/略慢），回退。
3. `new URL(relative base)` 6.4µs / `URL(long query)` 4.5µs：URL 模块 10.8k 行，空串 strdup 占 7%（0.29µs），但共享常量指针改动风险高，暂缓；继续观察。

## 验证与交付
- glibc 审计构建全量重编 0 error；Android 双二进制重编部署（static md5 `b9b4ebe7…`、bionic `ff8ca49d…`）。
- 源码 1 文件：`src/node/node_buffer.c`（indexOf memchr 快路径 + 边界修复）。
- 跟踪文档 `docs/AUDIT-PERF-ONGOING.md` 更新。

## 后续
继续用法变体扫描覆盖剩余模块（fs 异步、crypto subtle、module 加载、stream），每轮只保留有实测收益且正确的改动。
