# Round 10：修复 WASM buffer double-free 崩溃 + drpy-node 真机验证

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。

## 一、故障现象

drpy-node 服务（jsrt 运行，端口 5757）能启动（`/`、`/config` 均 200，261 个源），但浏览部分源后整个服务崩溃，所有后续请求 `Connection refused`——即用户报告的"能启动但浏览不出数据"。

服务日志决定性线索：

```
[init] Loading module: .../spider/js/央视大全[官].js
[pathLib.readFile] file not found for read .../data/cntv/index.html
free(): invalid pointer
=== FATAL SIGABRT (signal 6) ===
```

## 二、根因：WASM buffer double-free

最小复现（10/10 必崩）：

```js
const m = new WebAssembly.Memory({ initial: 1 });
void m.buffer.byteLength;   // 只要访问过 buffer 属性
// 脚本结束 GC 后 exit 时崩溃；从不访问则 0/10 崩溃
```

链路：

1. `src/std/webassembly.c:1407` 创建 `Memory.buffer` 时调用
   `JS_NewArrayBuffer(ctx, memory, size, NULL, NULL, is_shared)`，
   **`free_func=NULL` 是 Bellard 语义的"外部持有，引擎绝不释放"**（该内存归 wasm3 `m3_FreeMemory` 管理）。
2. `deps/quickjs-turbo/include/quickjs-compat.h` 的 `JS_NewArrayBuffer_compat` 兼容宏
   （Bellard 6 参 → NG 7 参）**忽略了 `free_func`**，无条件安装
   `jsrt_compat_arraybuffer_realloc`（free 语义回调）。
3. JSArrayBuffer finalize 时回调 `free(ptr)` 释放了 wasm3 内部内存；
   随后 `WebAssembly.Memory` finalizer 再调 `m3_FreeMemory` 同一块 → `free(): invalid pointer` → SIGABRT。

## 三、修复（按 free_func 语义分级，共 +24/-7 行）

`deps/quickjs-turbo/include/quickjs-compat.h`：

```c
static inline JSValue JS_NewArrayBuffer_compat(JSContext *ctx, uint8_t *buf, size_t len,
                                               void *free_func, void *opaque, int is_shared) {
    if (free_func == NULL) {
        /* 外部持有（如 WebAssembly.Memory.buffer 由 wasm3 管理）：
           不安装回调，finalize 不会碰外部内存 */
        return JS_NewArrayBuffer(ctx, buf, len, /*max_len*/ 0,
                                 NULL, opaque, (bool)is_shared);
    }
    /* malloc 语义的 free 回调（js_buffer_data_free / jsrt_subtle_buf_free）：
       安装 owned 回调，finalize 时 free(ptr) */
    return JS_NewArrayBuffer(ctx, buf, len, /*max_len*/ 0,
                             jsrt_compat_arraybuffer_realloc_owned, opaque, (bool)is_shared);
}
```

`quickjs-compat.c` 实现函数同步改名 `jsrt_compat_arraybuffer_realloc_owned`。

## 四、验证

### 崩溃复现套件（修复前 T8/T9 各 10/10 必崩）

| 脚本 | 修复后 |
|---|---|
| w_t5（不访问 buffer）/ w_t8 / w_t9 / w_t10 / w_t11 / w_t12 / w_t13 / repro_wasm | 全部 exit=0 |

### 既有语义回归

- 63 项 Buffer 语义断言：`PASS 63 FAIL 0`
- node:buffer 数值读写族（Round 9 C 化路径）行为不变

### drpy-node 端到端（修复后二进制连续验证）

| 源 | 结果 |
|---|---|
| `/api/设置中心` | 200，12.5KB |
| `/api/央视大全[官]` | 200，90KB（6 分类 / 101 条，连续两次稳定） |
| `/api/番茄小说[书]` | 200，7KB |
| `/api/腾云驾雾[官]` | 200，5.5KB |
| `/api/3Q影视[优]` | 500 → 见五，HTTP 层优雅返回，服务存活 |
| `/api/Emby[优]` | 500 → 见五，HTTP 层优雅返回，服务存活 |

全程 `FATAL_COUNT=0`，无 `invalid pointer`，服务进程始终存活。

## 五、两个遗留 500 的定性（均非引擎缺陷，未改引擎）

1. **Emby[优]：`unexpected token: 'undefined'`**
   `预处理` 钩子里 `JSON.parse(rule.params)`——未配置 host/token 时 `rule.params` 为
   `undefined`。任何引擎都会抛同类错（Node 报 `"undefined" is not valid JSON`）。
   层面：源码应做 `if (rule.params)` 防御，属第三方源配置问题。
2. **3Q影视[优]：`unexpected token: 'File'`**
   源码 `class_parse/一级/推荐` 均无条件 `JSON.parse(await resp.text())`；实测远端
   `qqqys.com/api.php/index/home`、`/api.php/filter/vod` 均 HTTP 404，nginx+PHP-FPM 的
   404 正文 `File not found.` 非法 JSON。QuickJS 对非 JSON 文本报
   `unexpected token: 'File'`（token 命名差异，错误类别与 Node 一致：SyntaxError）。
   层面：远端站点 API 已失效，属第三方源数据问题。
3. 附带核实：`Unexpected identifier`/`expecting ';'` 为 QuickJS 解析器既有措辞
   （NG/ Bellard 原版同款），不在本次范围。

## 六、结论

- 引擎层修复 1 处：`JS_NewArrayBuffer_compat` 尊重 `free_func=NULL` 语义，消除 WASM buffer double-free。
- drpy-node 在 jsrt 上恢复稳定出数据；剩余 2 个源失败均为第三方源自身问题（远端 404 / 缺配置），HTTP 层优雅返回不拖垮服务。
- 构建增量编译零警告，工作树仅含本修复（quickjs-compat.h/.c）。
