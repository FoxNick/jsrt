# Round 37：R19–R25 改动复审（3 项真实缺陷）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 每环境每用法复杂混合代码反复压测

## 范围

对 Round 19–25 的 5 个代码提交逐个取 diff 重新审计：

| 提交 | 内容 |
|---|---|
| `04ce457` R19 | TextDecoder ASCII 批量解码快路径 |
| `29ddf32` R20 | thread-local cwd 缓存 |
| `183c6ee` R21 | `Buffer.indexOf` 首字节 memchr 快路径 |
| `720886e` R23 | 动态 `import()` 格式判定 + `createRequire` ESM 守卫 |
| `5308127` R24 | `__esModule` CJS→ESM default 互操作 |

## 复审结论

R19 / R21 / R23 / R24 的**快路径与判定逻辑本身正确**（48 项边界 + 11 项互操作全通过）。
发现并修复 **3 项真实缺陷**，其中 1 项是崩溃级。

### 缺陷 1（R20，崩溃级）：thread-local cwd 缓存跨线程陈旧

cwd 是**进程级**状态（`chdir` 是进程范围 syscall），但 R20 的缓存是 `__thread`。
线程 A 填充缓存后，线程 B `chdir` 只失效 B 自己的缓存，A 继续返回旧目录。
R36 让 worker 拥有可用的 `process` 后这成为可触发路径。

实测（修复前）：

```
worker: afterChdir = /tmp/r20_b   resolve(".") = /tmp/r20_b   (正确)
main:   process.cwd() = /tmp/r20_a   path.resolve(".") = /tmp/r20_a
realpath(".")          = /tmp/r20_b
→ 主线程 process.cwd() 与 path.resolve(".") 均陈旧
```

修复：改为**进程级共享缓存 + mutex + 世代号**（`s_cwd_generation`）。世代号解决
"读线程在 `getcwd()` 期间被并发 `chdir` 失效"的 ABA 问题——只在世代未变时才回填缓存。

### 缺陷 2（R21）：`indexOf`/`lastIndexOf` 忽略 encoding 参数

needle 一律按 UTF-8 处理，与 encoding 无关：

```
Buffer.from([0xE9]).indexOf('é', 0, 'latin1')  →  -1   (Node: 0)
```

修复：改为复用 `Buffer.from` 的同一套编码实现（`buffer_normalize_encoding` +
`buffer_utf8_to_single_byte` / `buffer_hex_decode` / `buffer_base64_decode` /
`buffer_base64url_decode` / `buffer_utf16le_encode`），并按 Node 语义对未知编码
与非字符串 encoding 抛 `TypeError`。

### 缺陷 3（R21）：`undefined` 占位的 byteOffset 使 encoding 错位

Node 签名为 `(value[, byteOffset][, encoding])`，显式 `undefined` 必须让 encoding
仍从 `argv[2]` 读取。原实现只在 `argv[1]` 是 number 时才推进 `arg_idx`：

```
Buffer.from([0xE9,0x41,0xE9]).lastIndexOf('é', undefined, 'latin1')  →  -1   (Node: 2)
```

修复：新增 `JS_IsUndefined(argv[1])` 分支推进 `arg_idx`。

## 附带修复：并发 `path` 操作触发 SIGABRT（崩溃级）

按铁律做多线程并发压测时发现稳定崩溃（3/3 复现）：

```
*** buffer overflow detected ***: terminated
=== FATAL SIGABRT (signal 6) ===
```

逐项剥离定位：`process.cwd()` + `path.resolve('.')` + `chdir` 并发触发；
单独 `cwd`、`resolve`、`realpath`、`stat` 组合均不触发。根因是 `node_path.c`
的 `normalize_path()` / `path.relative()` 使用 **`strtok()`——非线程安全**
（glibc 内部维护进程级静态指针），并发调用破坏其内部缓冲区。

纯 C 复现（`realpath` + `getcwd` + `chdir` 8 线程）不崩溃，确认是 `strtok` 而非 glibc 路径层。

修复：`node_path.c` 全部 9 处 `strtok` → `strtok_r`（状态放在栈上）；
`path.relative` 的两条分割循环各用独立 `saveptr`。

## 未修（已确认既有，不在 R19–R25 范围）

- `path.normalize` 不保留尾随分隔符（`normalize('a/./b/')` 返回 `'a/b'`，Node 返回 `'a/b/'`）。
  用旧预编译二进制 A/B 确认同样存在。
- worker 完成后主进程不退出（`parent_async` 句柄只在 shutdown 时关闭）。R36 已记录。

## 验证

| 检查 | 结果 |
|---|---|
| R19/R21 边界（ASCII 快路径、memchr、BOM、fatal、流式跨片、编码） | 48 项 · `FAILURES=0` |
| R23/R24（动态 import 判定 + `__esModule` 4 种边界 + createRequire） | 11 项 · `FAILURES=0` |
| R20 cwd 跨线程一致性 | `陈旧 = NO` ×2 |
| `indexOf` 编码矩阵（latin1/ascii/hex/base64/base64url/utf16le/未知/非字符串） | 24 项 · `FAILURES=0` |
| 并发崩溃复现用例（`crd`/`crpd` 8 线程） | 修复前 3/3 SIGABRT → 修复后 4/4 OK |
| 8 线程 cwd 压测 | 无崩溃 |
| `combo_stress`（150 轮）/ `linkage_stress`（200 轮） | `errors: 0` · PASS |
| error / data-consistency / return-type / clone / eventloop 审计 | 全 0 FAIL |
| R36 worker process 回归 | `FAILURES=0` |

性能收益全部保留（`process.hrtime.bigint()` 计时）：

```
process.cwd()          0.250 us   (R20 缓存生效)
path.resolve("x/y")    0.396 us
path.resolve(".")      0.361 us
TextDecoder 1KB ascii  0.923 us   (R19 快路径生效)
indexOf(needle, 64KB)  3.114 us   (R21 memchr 生效)
```

源码 2 文件：`src/node/process/platform.c`、`src/node/node_buffer.c`、
`src/node/node_path.c`。
