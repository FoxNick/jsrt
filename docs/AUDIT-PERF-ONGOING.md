# jsrt 逐模块深入审计与性能优化（持续进行）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 按平台最优方案增强性能。
> 新增铁律：每次审计都要模拟各种环境、各种用法和复杂混合代码，进行逐个方法反复压测。

## 测量方法（重要）

**必须用 `process.hrtime.bigint()`，不能用 `Date.now()` 做紧密循环计时**：
在 proot/Android 环境里 `Date.now()` 每次调用都是 syscall，紧密循环里会把被测值抬高到 1000 倍（例如 `util.inspect` 被误测成 10ms，实际 10µs）。
所有基线以 `bench_suite2.mjs`（hrtime 版）为准。

压测框架（非共享目录 `data/local_workspaces/Jsrt/`）：
- `bench_suite2.mjs` — 30 个高频 API 精确基线
- `bench_mixed.mjs` — 复杂混合负载（Buffer/URL/path/inspect/JSON/events 交织）
- `bench_inspect*.mjs` — inspect 隔离测量
- `bench_global.mjs` — global 属性访问
- `bench_clock.mjs` — 时钟开销校验

## 基线快照（hrtime 精确，µs/call）

| 方法 | glibc | Android静态 |
|---|---:|---:|
| Buffer.from(string) | 0.566 | (见 bench2_android_base.txt) |
| Buffer.concat(2) | 0.735 | |
| Buffer.indexOf | 0.246 | |
| TextDecoder.decode | 1.044 | |
| util.inspect(obj) | 10.679 | |
| util.inspect(1) | 1.047 | |
| URL.ctor | 4.040 | |
| URL.href.reparse | 5.791 | |
| path.join | 0.547 | |
| path.relative | 0.612 | |
| JSON.parse | 0.794 | |
| structuredClone | 1.794 | |
| process.memoryUsage | 1.475 | |

混合负载（bench_mixed, 3000 iter）：glibc 43µs/iter、Android 43µs/iter，双环境一致。

## 已排查结论

1. `process.cwd()` ≈270µs：底层 `getcwd()` syscall 在此环境本身就是 276µs（C 微测试证实），非 jsrt 开销，Node 语义允许缓存但 path 模块已有按需优化；暂不改。
2. `util.inspect` 10ms 是 `Date.now()` 测量假象，实际 10µs；`jsrt_cached_fn` 已缓存编译，工作正常。
3. global 属性查找 0.1µs，非热点。
4. Android 构建注释声称 ThinLTO 但实际 CFLAGS 未含 `-flto=thin`（仅外部预编译库有）——这是"平台最优方案"的候选优化点，待 A/B 评估。

## 逐模块审计进度

**Round 21 已完成**：用法变体矩阵扫描；Buffer.indexOf memchr 快路径（31×，含边界修复）；zlib 压缩慢证实为底层库固有开销（排除）。详见 `ENGINE-MODULE-OPTIMIZATION-ROUND21.md`。

待深入（按热点+频率排序）：
- [ ] URL 模块（10.8k 行）— ParseURL 路径、编码、主机名校验（相对 base 6.4µs；空串 strdup 占 0.29µs，风险高暂缓）
- [ ] util（node_util.c）— inspect 嵌入式 JS（10µs；正则/缓存/闭包外提均已 A/B 排除）
- [x] Buffer — indexOf memchr 31×（Round 21）；ascii 快路径负收益已排除；hex 查表无收益已排除
- [x] zlib — 压缩慢证实为底层静态库固有开销（456µs/1KB），非 jsrt 可优化
- [x] path 模块 — cwd syscall 已缓存（Round 20）
- [x] TextDecoder — ASCII 批量解码 7×（Round 19）
- [x] fs — 变体扫描完成，耗时为 syscall 固有开销（C 微测试证实），不可优化（Round 22）
- [x] crypto — 变体扫描完成，createHash/HMAC/random/pbkdf2 均达本底（Round 22）
- [x] http/fetch、events、querystring、assert、util — 变体扫描完成（Round 21/22）
- [x] 编译期优化（LTO 已评估，架构约束不可行）

## 阶段性收官（Round 22）

逐模块逐个方法审计 + 用法变体压测已覆盖全部主要 API 面。3 项算法级优化落地（TextDecoder 7× / cwd 90-470× / indexOf 31×）；其余高耗时方法经 C 微测试证实为底层 syscall（fs/zlib/getcwd）或第三方库固有开销，非 jsrt 可优化。详见 `ENGINE-MODULE-OPTIMIZATION-ROUND22.md`。

后续新增模块/平台时，按本框架继续：hrtime 基线 → 变体扫描 → C 微测试区分固有开销 → A/B 只留有收益且正确的改动 → 双环境+混合负载+GC 压测。
