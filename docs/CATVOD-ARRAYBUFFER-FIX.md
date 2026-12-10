# catvod 源 `ArrayBuffer object expected` 回归修复报告

## 现象

Android 真机（turbo11 产物）执行 cat 源（猫测试、河南电视代理、碎片等）全部失败：

```
Loading module: .../spider/catvod/猫测试.js
Error in catvod.init: ..., Object { }
Failed to process module 猫测试: Failed to initialize module:ArrayBuffer object expected
```

## 定位结论

**根因**：turbo11 引擎（QuickJS-NG 系）的 `JS_GetArrayBuffer()` / `JS_GetTypedArrayBuffer()` 在传入类型不匹配的值时**抛 TypeError**（`js_get_array_buffer` → `JS_ThrowTypeErrorInvalidClass`，生成 `"%s object expected"`），而老的 Bellard/qjs_final 引擎**静默返回 NULL**。

jsrt 多处代码把这组 API 当作**无副作用的“类型探测”**使用：
```c
uint8_t* data = JS_GetArrayBuffer(ctx, &len, value);  // 期望：不匹配返回 NULL
if (data) { ... } else { /* 走 fallback */ }
```
在 turbo11 下，探测未命中时抛出的 TypeError **残留在 JSContext 里未被清理**，随后冒泡到不相关的操作（HTTP 响应写出、cat 源 ESM import），最终表现为 catvod 源 init 失败。

**决定性证据链**（gdb + A/B）：
1. 老引擎二进制（11-29，qjs_final）跑同一 drpy-node：cat 源 HTTP 200 正常。
2. 新 turbo11 二进制：cat 源 HTTP 500 `ArrayBuffer object expected`。
3. GDB 断点 `JS_ThrowTypeError`（fmt=`%s object expected`）捕获所有现场抛错，全部落在：
   - `js_http_response_write`（http_response.c:309）—— **真正触发 cat 失败的点**（响应写出时探测 string body）
   - `jsrt_store_body_as_arraybuffer` → `jsrt_to_bytes`（fetch.c / jsutils.c）—— 启动期 Request body 探测
   - `js_socket_write`（net_socket.c:226）—— socket 写出探测
4. cat 请求的 `await import()` 阶段本身**没有**现场抛错记录 —— 证明它是读取了此前残留的异常对象。

## 修复

用引擎提供的**无副作用类型判定 API**先做 guard，杜绝对非匹配类型调用会抛异常的取值 API：

| 文件 | 修复点 |
|---|---|
| `src/node/http/http_response.c` | `js_http_response_write`：用 `JS_IsArrayBuffer` / `JS_IsTypedArray` / `JS_IsObject` 分派，string body 直接走 `JS_ToCString`，不再裸调 `JS_GetArrayBuffer`（**根因**） |
| `src/node/net/net_socket.c` | `js_socket_write`：同类修复，socket.write 的 string/Buffer/ArrayBuffer 分派 |
| `src/http/fetch.c` | `jsrt_store_body_as_arraybuffer`：`_buffer` 属性用 `JS_IsArrayBuffer` guard；`JS_GetPropertyStr` 抛错时清理残留异常 |
| `src/util/jsutils.c` | `jsrt_to_bytes` / `jsrt_typed_array_data`：TypedArray / ArrayBuffer 探测用 `JS_IsTypedArray` / `JS_IsArrayBuffer` guard |
| `src/node/module/hooks.c` | `jsrt_extract_source_data`：Uint8Array source 提取直接用 `JS_GetTypedArrayBuffer`，不再先对 typed array 调 `JS_GetArrayBuffer` |

语义保持：ArrayBuffer / SharedArrayBuffer / TypedArray / DataView / Node Buffer / string 均按 Node 标准正确处理；仅消除了探测路径的异常残留。

## 验证

1. **cat 源复现修复**：猫测试、河南电视代理从 HTTP 500 恢复 HTTP 200，返回正确数据。
2. **全 catvod 源批量**（24 源，并发 6）：修复前 24 个全部 `ArrayBuffer object expected`；修复后 ENGINE_500 从 24 降到 1（唯一剩余是 `mtv60w` 缺 `data/mv/music.db` 的环境问题），与老引擎历史基线（70.8%）一致。
3. **ASAN**：猫测试连续多次无 ASAN 错误、无 LSan 泄漏。
4. **JS 源抽样**：发现一个既有的 turbo11 ArrayBuffer 分配器不匹配崩溃（`jsrt_compat_arraybuffer_realloc` 用系统 `free` 释放引擎 arena 分配的 buffer，栈经 `js_property_ic_put`）。**该崩溃在完全未修改的 HEAD 上同样可复现，与本次修复无关**，cat 源场景不触发，单独记录待处理。

## 附：既有问题（不在本次修复范围）

`deps/quickjs-turbo/include/quickjs-compat.c:40` 的 `jsrt_compat_arraybuffer_realloc` 统一用系统 `realloc/free`，但引擎侧部分 ArrayBuffer（如 JS 高并发下 `js_property_ic_put` 路径）的 backing store 由引擎分配器 `js_malloc_rt` 分配，GC 时经该回调释放导致 `free(): invalid pointer`。彻底修复需按 buffer 来源区分分配器，属于独立议题。
