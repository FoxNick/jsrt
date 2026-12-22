# Round 38：全项目 `strtok` 线程安全清扫（并发 URL 解析崩溃）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 每环境每用法复杂混合代码反复压测

## 范围

R37 实证 `strtok()` 是崩溃源（`node_path.c`，SIGABRT 3/3），但当时只修了 R19–R25 范围内的调用点。
本轮扫描全项目剩余的非线程安全调用，修复所有同类 `strtok` 调用。

## 缺陷

`strtok()` 在 glibc 中把扫描位置存放在**进程级静态指针**里。R36 修好 worker 后，
`new URL()` / `path.*` / `Error.stack` 都成为可并发触发的路径，多个线程互相覆盖该指针，后果有三：

1. token 指向其他线程已 `free()` 的缓冲区 → **SIGSEGV**
2. `while (token != NULL)` 拿到被篡改的指针导致循环不终止 → **挂起（EXIT=124）**
3. token 边界错乱 → 解析出错误/空结果（表现为 `Invalid URL`、属性 `undefined`）

`url_hostname_validation.c` 的两处 punycode 循环（`while (token != NULL)`，无迭代上限）
是挂起的主要来源；`url_ipv4.c` / `url_ipv6.c` / `url_hostname_validation.c` 存在多组嵌套的
token 循环，改写时必须为**每条循环分配独立 `saveptr`**，否则语义错误（R37 在 `path.relative` 已踩过此点）。

### 修复前复现（8 线程 × 20000 轮并发 URL 解析）

```
run1 EXIT=139   (SIGSEGV, si_addr=0x9004fce0)
run2 EXIT=124   (挂起)
run3 EXIT=139   (SIGSEGV)
```

## 修复

全部 31 处调用改为 `strtok_r()`，13 组循环各配独立 `char* saveptr = NULL;`（状态放调用栈）：

| 文件 | 组数 | 覆盖 |
|---|---|---|
| `src/url/validation/url_hostname_validation.c` | 3 | IPv4-like 校验、punycode 校验 ×2 |
| `src/url/url_ipv6.c` | 5 | `::` 前后段、IPv4-mapped、纯 hex 五条独立循环 |
| `src/url/url_ipv4.c` | 2 | `looks_like_ipv4_address`、`canonicalize_ipv4_address` |
| `src/node/node_url.c` | 1 | `url.parse(query)` 查询串 |
| `src/node/module/error_stack.c` | 1 | `Error.stack` 源码映射变换 |
| `src/http/security.c` | 1 | 允许域名字符串解析 |
| `src/jsrt.c` | 1 | CLI 路径规范化 |

## 验证

### 并发（决定性 A/B）

`conc_all.cjs` 覆盖全部 7 个文件的每条被改动循环（URL / IPv4 / IPv6 / punycode /
URLSearchParams / url.parse / path.normalize+resolve+relative / Error.stack）：

| 二进制 | 8 线程 × 15000 | 16 线程 × 40000 |
|---|---|---|
| 修复前（基线） | **3/3 失败**：EXIT=124 + `cannot read property 'length' of undefined` + `Invalid URL` | — |
| 修复后 | **3/3 通过**，8 个 worker 结果完全一致 | **2/2 通过**，16 个 worker 结果完全一致 |

原始复现用例 `url_conc.cjs`（8 × 20000）：修复前 2/3 崩溃、1/3 挂起 → 修复后 **5/5 通过**。

### 语义零变化（基线 vs 修复后逐字节 diff）

| 套件 | 结果 |
|---|---|
| `sem.cjs`（32 项：punycode/IPv4/IPv6/query/path/stack） | 31/32 通过，**diff IDENTICAL** |
| `audit_r19_21.cjs`（48 项） | FAILURES=0，**diff IDENTICAL** |
| `audit_r23_24.cjs`（11 项） | FAILURES=0，**diff IDENTICAL** |
| `eventloop_order` / `data_consistency` / `return_type_audit` / `error_audit` / `clone_test` / `linkage_stress` | 全部 EXIT=0，**diff IDENTICAL** |

`sem.cjs` 唯一失败项（`Error.stack` 不含 message）基线同样失败，属既有偏差，非本次引入。

### 性能无退化（`process.hrtime.bigint()`，20 万次）

| 用例 | 基线 | 修复后 |
|---|---|---|
| URL 多级主机名 | 6.714 µs | 6.717 µs |
| URL IPv6 | 5.277 µs | 5.328 µs |
| URL IPv4 | 4.961 µs | 5.056 µs |
| URLSearchParams | 0.659 µs | 0.691 µs |
| url.parse(query) | 6.927 µs | 6.571 µs |

差异在噪声范围内（`strtok_r` 多一次栈上指针传递）。

## 未纳入本轮（同源扫描的评估结论）

- **`rand()`**（5 处）：glibc 2.39 的 `rand()` 内部加锁，8 线程 × 200 万次 3/3 结果完全确定
  （`sum=17180188645409392`），**不构成内存损坏源**。其缺陷是弱随机性（DNS txid、WebSocket mask），
  属另一类问题，未改动。
- **`readdir()` / `strerror()` / `getpwnam()` / `getgrnam()`**：glibc 各自返回线程局部或静态只读数据，
  无指针篡改风险；`readdir` 的共享 `DIR*` 只在单次遍历内使用。未改动。
- **既有偏差（不修）**：`path.normalize` 丢尾随分隔符；worker 结束后主进程不退出。

## 改动文件

`src/url/validation/url_hostname_validation.c`、`src/url/url_ipv6.c`、`src/url/url_ipv4.c`、
`src/node/node_url.c`、`src/node/module/error_stack.c`、`src/http/security.c`、`src/jsrt.c`。
