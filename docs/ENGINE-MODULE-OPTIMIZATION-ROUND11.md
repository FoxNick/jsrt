# Round 11：修复指针走私经 double 丢精度（Android HTTP 服务不可用）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。

## 一、故障现象

Android arm64 静态版 jsrt 运行 drpy-node：服务能启动、端口在监听，但 `http://127.0.0.1:5757/`
无法访问（连接后请求无响应）；glibc 同版本完全正常。

## 二、根因：C 指针经 JS_NewInt64 走私，Android 堆地址被 double 舍入

http 服务端把 `JSHttpConnection*` 编码进 C 函数闭包数据：

```c
JSValue handler_data = JS_NewInt64(ctx, (int64_t)(uintptr_t)conn);   // 写
JS_ToInt64(ctx, &raw_ptr, func_data[0]);                             // 读
```

quickjs-turbo 的 `JS_NewInt64`：int32 范围内用 int32 标签，**范围外退化为 double（53 位尾数）**；
`JS_ToInt64` 读 bigint 时也经 `JS_ToNumber` 转 double。

- glibc（proot）堆地址 ≈2^46 < 2^53：无损往返。
- **Android scudo 分配器堆地址 ≈2^62（0xb4xx 前缀）：超出 53 位精度**，
  实测 `0xb40000770a3ac980` 往返后变成 `0xb40000770a3ac800`（对齐到 1024 边界）。

后果链：连接建立 → 数据到达 → 读出的指针是错误地址 → `CONN_ALIVE` magic 校验失败 →
**数据回调被静默丢弃 → 所有 HTTP 请求永远无响应**。同类走私遍布 7 个文件
（http 服务端/客户端/响应、websocket、worker_threads、perf_hooks、wasi），
在 Android 上全部按平台随机损坏。

Debug 构建（-O0）"正常"只是因为 proot 调试运行时 malloc 地址落在 2^53 内，与优化无关。

## 三、修复：改用引擎 BigInt64（全 64 位精确）

`quickjs-compat.h` 新增一对助手（复用引擎 API，一处定义全员复用）：

```c
static inline JSValue jsrt_ptr_to_js(JSContext *ctx, void *ptr) {
    return JS_NewBigInt64(ctx, (int64_t)(uintptr_t)ptr);   /* 短值内联，大值分配 JSBigInt */
}
static inline void *jsrt_js_to_ptr(JSContext *ctx, JSValueConst val) {
    int64_t ip = 0;
    JS_ToInt64Ext(ctx, &ip, val);   /* Ext 版原生接受 BigInt，精确 */
    return (void *)(uintptr_t)ip;
}
```

9 个文件的写入/读取全部配对替换：

| 文件 | 点位 |
|---|---|
| `src/node/http/http_parser.c` | conn 闭包 data ×2（data/close handler）+ 读 ×2 |
| `src/node/http/http_module.c` | client_req 闭包 data + 读 |
| `src/node/http/http_response.c` | `__jsrtResPtr` 属性 + 读（兼容 light-my-request 注入路径） |
| `src/node/websocket.c` | `_ws` ×2、`_wsUpgrade` + 读 ×3 |
| `src/node/worker_threads.c` | `ptr_to_js`/`ptr_from_js` 助手（端口/对端指针全走此处） |
| `src/node/perf_hooks_ext.c` | `_hist`、`_eldd` + 读 ×6 |
| `src/node/wasi/wasi_imports.c` | wasi 闭包 data + 读 |
| `src/std/ffi.c` | `func_ptr` 读侧 ×2（与 JS 暴露侧配对，内部往返） |

所有权核对：`JS_NewCFunctionData` 对 data 做 `js_dup`、`JS_SetPropertyStr` 消费值——
所有既有 `JS_FreeValue` 释放点语义不变，无泄漏。

## 四、验证

### 最小复现（修复前 EXIT=2 超时，修复后全过，Android Release 静态版）

| 场景 | 结果 |
|---|---|
| `::` 绑定 http 服务器 + 外置客户端原始字节注入 | REQ_ARRIVED + 响应返回（exit 0） |
| http 服务器 + `::` + http.get 自测 | 200（exit 0） |
| fetch 自测（`::` 绑定） | hello6（exit 0） |
| 裸 net echo | 双向数据（exit 0） |
| 连接拒绝路径（ECONNREFUSED error 事件） | 正常（exit 0） |

### 回归

- WASM 崩溃套件 8/8（w_t5/t8/t9/t10/t11/t12/t13/repro_wasm 全 exit=0）
- 63 项 Buffer 语义：PASS 63 FAIL 0（glibc arm64、x86_64、Android 静态三平台）
- glibc 主平台：path/url/json/crypto 冒烟通过

### drpy-node 端到端（Android 静态二进制，修复后）

`/` 200（14KB）、`/config` 200（79KB，261 源）、设置中心 200（12.5KB）、
央视大全 200、腾云驾雾 200；全程 FATAL=0，服务存活。
（番茄小说源 500 为第三方远端 API 在当前环境不可达，非引擎问题。）

### 环境说明（非本次修复范围）

- `dns.lookup`（Bionic getaddrinfo）在 proot 内不可用：Bionic 静态二进制需运行时
  dlopen `/system/lib64/libnetd_client.so`，proot 无 `/system`。**真机不受影响**；
  `dns.resolve*`（自研 wire 客户端）在 proot 内验证正常。
- proot 内存压力（可用内存 <1.3GB）下 drpy 冷启动的 `onReady` exec 检查偶发超时
  （Round 9 旧基线同样复现，与本次改动无关）。

## 五、产物

`dist/android-arm64/`：`jsrt`（静态 7.9MB，strip 后）、`jsrt.bionic`（动态 42.7MB），
均构建自本修复（含 Round 10 WASM double-free 修复）。
