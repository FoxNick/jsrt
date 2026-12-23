# Round 40：jsrt:ffi 与 http 模块加载的跨 runtime / 并发缺陷（4 项崩溃）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 每环境每用法复杂混合代码反复压测

## 范围

R38 清扫 `strtok`，R39 修 `node:process` 的进程级状态。本轮扫描**其余模块的无锁进程级可变状态**
（`std/ffi.c`、`http/*`、`util/*`），逐项用并发用例实证后再修。

## 缺陷 1（崩溃级）：`ffi_functions_map` 是跨 runtime 的 JSValue

`src/std/ffi.c` 用一个**进程级 `JSValue`** 对象存所有 FFI 函数元数据。JSValue 属于创建它的
runtime，第二个 runtime 往里 `JS_SetPropertyStr` 即踩坏堆。

R36 把 `node:process` 的 JSValue 状态改为 per-runtime 时遗漏了这里。

实测（修复前）：主线程与任一 worker 都创建 FFI 函数即崩，**4/4 SIGSEGV**（`si_addr=0x28`，同一 PC）：

```
ffi_seq    EXIT=139   main abs(-7) = 7  → SIGSEGV
ffi_min4   EXIT=139   main created      → SIGSEGV
ffi_min5   EXIT=139   worker: w abs=9   → SIGSEGV
ffi_conc   EXIT=139   8 worker × 3000   → SIGSEGV
```

单独使用（仅主线程、或仅 worker）均正常，确认是跨 runtime 写入。

**修复**：这里本来就只存标量（`return_type` / `arg_count` / `func_ptr`），改为纯 C 数组 +
`uv_mutex`，彻底消除跨 runtime JSValue。`JSRT_RuntimeCleanupStdFFI()` 不再释放它（每个
runtime teardown 都会调用，其他 runtime 的 FFI wrapper 仍指向这些条目）。

## 缺陷 2（崩溃级）：FFI 回调 / 结构体注册表无锁扩容

`g_callback_registry` 与 `g_struct_registry` 是无锁动态数组，`register_*()` 里
`realloc` + `count++` 并发执行即损坏堆；`find_struct()` 同时遍历。

实测（基线与修复前，8 worker × 2000 轮 `ffi.Callback` + `ffi.Struct`）：

```
EXIT=134  double free or corruption (!prev)
EXIT=134  realloc(): invalid old size
```

**修复**：注册、查找、回调分发全部在 `ffi_functions_mutex` 下完成。

## 缺陷 3（崩溃级）：`gethostbyname()` 与 `strtok` 同族的非线程安全调用

`src/util/http_client_static.c:146` 用 `gethostbyname()`——返回**进程级静态缓冲区**，
与 R38 修的 `strtok` 是同一类问题。全项目仅此一处（已全扫描
`gethostbyname/gethostbyaddr/inet_ntoa/inet_addr/getnetbyname/getprotobyname/getservbyname`）。

**修复**：改用线程安全的 `getaddrinfo()` + `freeaddrinfo()`。

## 缺陷 4（崩溃级）：HTTP 模块缓存无锁 LRU + 哈希桶

`g_http_cache`（`src/http/cache.c`）是哈希桶 + LRU 双向链表，`get`/`put`/`evict_lru`/`remove`
全部无锁，且 `get` 返回**指向内部节点的指针**——调用方读取期间该节点可能已被其他线程淘汰并 `free`。

实测（8 worker × 6 轮 × 40 URL，`JSRT_HTTP_MODULES_CACHE_SIZE=4`）：修复前 **2/6 崩溃**
（SIGSEGV `si_addr=0x0`、`malloc(): unaligned tcache chunk detected`）。

**修复**：
- 所有公开操作在 `cache->mutex` 下执行，内部辅助函数为 `*_locked`。
- `jsrt_http_cache_get()` 改为**返回副本**（`char*` + `*out_size`），签名相应变化；
  过期条目在 `get` 内即被淘汰，返回值不可能指向已释放内存。
- 两个调用点（`module_loader.c` 的 ESM / CJS 路径）改为 `free()` 副本。

## 验证

### 并发

| 用例 | 修复前 | 修复后 |
|---|---|---|
| `ffi_seq` / `ffi_min4` / `ffi_min5` | 3/3 SIGSEGV | 全部通过 |
| `ffi_conc.cjs` 8×3000 | SIGSEGV | **2/2 通过**，8 worker 结果一致 |
| `cb_conc2.cjs` 8×2000 | 2/2 SIGABRT | 通过 |
| `http_conc2.mjs` 8×6（小缓存） | 2/6 崩溃 | **10/10 通过** |
| `http_warm.mjs` 8×6（预热+小缓存） | 2/8 崩溃 | **6/6 通过** |
| `http_conc2.mjs` 16×8 | — | **4/4 通过**，16 worker 结果一致 |
| `conc_all.cjs`（R38 全部 strtok 循环） | 通过 | 通过 |

### 语义（对照修复前基线二进制，逐字节 diff）

| 套件 | 结果 |
|---|---|
| `ffi_sem.cjs`（13 项：abs/cos/strlen、多 lib、重复创建、缺失函数/库、malloc/free） | 13/13，**IDENTICAL** |
| `http_esm.mjs`（cold / 多模块 / 缓存命中） | **IDENTICAL** |
| `audit_r19_21`(48) / `audit_r23_24`(11) / `eventloop_order` / `data_consistency` / `return_type_audit` / `error_audit` / `clone_test` / `linkage_stress` / R38 `sem.cjs`(32) | 全部 **IDENTICAL** |

`http_req.cjs`（CJS `require('http://...')`）在基线同样报 `JSRT_READ_FILE_ERROR_FILE_NOT_FOUND`，
属既有偏差（CJS require 不走 http loader），非本次引入。

### 性能（`process.hrtime.bigint()`）

| 用例 | 基线 | 修复后 |
|---|---|---|
| FFI `abs` 调用 | 0.296 µs | 0.152 µs |
| `ffi.Library()` 创建 | 3.94 µs | 1.47 µs |
| `ffi.Callback()` 创建 | 1.71 µs | 2.76 µs |
| `ffi.Struct()` 创建 | 426 µs | 366 µs |
| HTTP 缓存命中 import | 116–283 µs | 146–251 µs |

FFI 路径整体更快（元数据从 JS 对象属性读取改为 C 数组下标）；
`ffi.Callback()` 慢约 1µs，是注册表加锁的代价。HTTP 路径多轮区间与基线完全重叠，无退化。

## 评估后未改动

- `g_http_config`（`security.c`）：无锁 lazy-init，但预热实验证明预热后仍崩，根因不在此；
  且重复初始化只写同值字段。
- `g_abort_handles`（`fetch.c`）：数组槽位单次写入，句柄失效即查不到，未见损坏。
- `rand()` / `readdir()` / `strerror()` / `getpwnam()` / `getgrnam()`：同 R38 结论，未见内存损坏。

## 改动文件

`src/std/ffi.c`、`src/http/cache.c`、`src/http/cache.h`、`src/http/module_loader.c`、
`src/util/http_client_static.c`。
