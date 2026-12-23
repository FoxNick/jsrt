# Round 41：生产级性能优化 — URL 解析热路径的零分配/不变量提升

> 铁律：无内存泄漏、无崩溃 bug、无悬空指针、语义语法兼容性好、异常处理正确、线程运行时作用域正确。
> 本轮所有改动均为纯 C 局部重构，无跨 runtime 状态、无新增全局/静态可变状态、无接口签名变化。

## 1. 架构理解（优化前提）

`jsrt` = QuickJS 引擎 + libuv 事件循环 + Node 兼容层（`src/` 251 个 C 文件 / 137153 行）。`JSRT_Runtime` 持有 `JSRuntime* rt`、`JSContext* ctx`、`uv_loop_t* uv_loop`、per-runtime 的 `process_state`/`module_loader`/`compile_cache`/`hook_registry`/`timers_head` 等；`JSRT_RuntimeRun` / `JSRT_RuntimeRunTicket` 负责 nextTick 队列与微任务批处理。

性能优化必须落实到具体热路径。用 `-pg -g -O2` 构建 `/tmp/prof-arm64` 并针对 120000 次 `new URL()` 做 gprof 剖析，结合 19 项微基准 `/tmp/r41/bench_core.mjs` 建立基线。

## 2. 实测热点与改动

### 2.1 `is_special_scheme`（`src/url/validation/url_basic_validation.c`）
- **缺陷/热点**：每次调用 `strdup` + 小写转换 + 6 次 `strcmp`；gprof 计数 18 次/`new URL`。独立 C 微基准实测 63.8 ns/call ≈ 1.15 µs/URL（占 5.04 µs 的 23%）。
- **改动**：零分配实现——剥离单个尾部冒号后按长度 switch（2/3/4/5），用 `(c|0x20)` 大小写不敏感逐字符比较。同步将 `is_valid_scheme` 的每轮 `strlen` O(n²) 循环改为单次指针遍历。
- **实测**：`new URL` 4.779/4.733/4.749 µs → 4.090/4.066/4.066 µs（约 -14%）。

### 2.2 `validate_percent_encoded_characters`（`src/url/validation/url_basic_validation.c`）
- **缺陷/热点**：每个 `%XX` 序列都重复 `strstr("://")`、`strpbrk`、`strlen`、`malloc`+`strncpy` 后再调 `is_special_scheme`——全是循环不变量；且 `malloc` 失败时静默跳过 `%00` 校验（OOM 下弱化安全校验）。
- **改动**：无 `%` 时快速返回；把 authority 边界与 scheme 判定提升到循环外，用栈上 `char scheme_buf[8]` 替代堆分配（`is_special_scheme` 本身已零分配且所有特殊 scheme ≤5 字符）。
- **副作用**：OOM 不再绕过 `%00`/`%80`/`%A0` 校验，正确性提升。

### 2.3 `validate_url_characters`（`src/url/validation/url_basic_validation.c`）
- **缺陷/热点**：gprof flat profile 第一名（16.67% self time）。主循环中每遇到一个 `\` 就 `strchr(url, '#')` + `strchr(url, ':')` + `malloc`+`strncpy`+`is_valid_scheme`+`is_special_scheme`，形成 O(n²) 与堆分配；authority 边界也被重复计算 3 次。
- **改动**：将 authority 边界、`fragment_pos`、C0 主机边界、`backslash_is_special` 全部提升到循环外，栈缓冲替代 `malloc`。完整保留原判定语义（含 `is_valid_scheme` 与 `file:` 分支）。

### 2.4 `validate_hostname_characters_with_scheme_and_port`（`src/url/validation/url_hostname_validation.c`）
- **热点**：gprof 11.11% self time。对任何含 `.` 的域名（如 `a.b.example.com`）无脑 `strdup` 整串，再对每段反复 `strlen`。
- **改动**：只读扫描原缓冲判定末段是否数字（含尾随点情形），仅当确为 IPv4 形态时才分配副本做 `strtok_r` 分段校验；普通域名路径零分配。

### 2.5 主动跳过的候选（收益不足或有语义风险）
- `normalize_fullwidth_characters` ASCII 快路径：独立 C 基准仅省 26 ns/URL，跳过。
- `build_href` 中对 `parsed->search` 再次调用 `url_query_encode_with_scheme`：经查 `url_api.c:426/433` 等 setter 会写入未编码原始串，此次幂等编码是语义守卫，删除会改变 `href` 语义，故保留。

## 3. 验证结果

### 语义等价（与优化前二进制 `/tmp/r41/jsrt_pre_validate` 逐字节比对）
- `sem_scheme.cjs` 44 项：IDENTICAL（42 pass / 2 fail，两项为基线既有偏差）
- `sem_ipv4_host.cjs` 38 项 IPv4-like/尾随点/十六进制/非法段专项：IDENTICAL（开发过程中 A/B 捕获到 1 处尾随点偏差并已修正）
- `/tmp/r38/reg/` 8 项全量回归（audit_r19_21、audit_r23_24、eventloop_order、data_consistency、return_type_audit、error_audit、clone_test、linkage_stress）：全部 EXIT=0 且 IDENTICAL
- `/tmp/r39/ffi_sem.cjs`：13/13 pass

### 性能（3 轮中位数，process.hrtime.bigint 计时）
| 基准 | 优化前 | 优化后 | 变化 |
|---|---|---|---|
| `new URL` 基础（4.75µs 基线） | 4.749 µs | 4.066 µs | -14.4% |
| newURL+plain | 3490 ns/op | 3237 ns/op | -7.2% |
| newURL+pct-path | 3496 ns/op | 3445 ns/op | -1.5% |
| newURL+backslashes | 4361 ns/op | 3916 ns/op | -10.2% |
| newURL+longpath | 5714 ns/op | 5515 ns/op | -3.5% |

### 内存与线程安全审计
- clean-first 全量重建通过（`BUILD=0`），本轮两个文件零新增编译告警。
- 所有新增字符串检查均使用栈缓冲或配对 `malloc`/`free`；无悬空指针、无跨 runtime 状态、无静态可变状态。
