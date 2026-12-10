# 全库「输入输出数据类型处理」统一审计与改造报告

## 目标

前面几轮已把 `jsrt_to_bytes` / `jsrt_typed_array_data` / 引擎原生 `JS_GetDataViewBuffer`
等 helper 打磨到位。本轮审计全 `src/` 目录，把所有「输入输出涉及数据类型处理」的点
统一到这些 helper，遵循铁律：**严格 Node/WHATWG 标准、代码精简、无崩溃、无泄漏、
能用引擎 API 解决就不自造**。

## 判定标准

把散落的 `JS_GetArrayBuffer` / `JS_GetTypedArrayBuffer` 调用分成三类：

- **A 类（bug / 高价值，必须改）**：对任意用户输入裸调类型探测 API。turbo11/NG 系引擎
  类型不匹配会抛 `TypeError` 并残留于 `JSContext`，污染后续 JS 执行（catvod 回归同类）。
  或手写 `globalThis.DataView + JS_IsInstanceOf + 属性读取` 有 monkey-patch / 跨 realm 隐患。
- **B 类（正确但重复，论证后不改）**：已用 `JS_GetException` 清理探测异常、或拿到的 ab
  类型确定（内部属性 / async request 所有权复杂）。收益仅代码精简，改动反而抬高回归风险，
  违背「运行稳定」铁律。典型：fs 模块 20+ 处 `malloc` 拷贝 + async 请求所有权传递。
- **C 类（安全，不动）**：引擎内部存储、`ab_holder` 已显式持有等。

## 本轮改造（A 类，共 14 文件，净删 709 行）

### 加密（crypto）
- `node_crypto_kdf.c`：`get_buffer_data` → `jsrt_to_bytes`，保留 malloc 拷贝语义，修复
  TypedArray 分支漏读 byteOffset。
- `node_crypto_util.c`：`timingSafeEqual` 双参数 → `jsrt_typed_array_data`（安全敏感路径）。
- `node_crypto_sign.c`：sign.update / verify.update / verify.verify signature 三处统一。
- `node_crypto_keyobject.c`：createSecretKey / createPublicKey / createPrivateKey /
  RSA extract / rsa_crypt / sign / verify / hash / randomFillSync 共 9 处统一，修复多处
  byteOffset 漏读，保留各自 malloc/free 与原地写入语义。

### HTTP / net / stream
- `http_response.c` / `net_socket.c`：写出 body 的手写 AB/TA/属性 fallback → `jsrt_to_bytes`。
- `http_module.c` / `http_parser.c`：socket data handler → `jsrt_to_bytes`。
- `readable.c`：setEncoding chunk 转换 → `jsrt_typed_array_data`。

### 标准对象
- `encoding.c`（`TextDecoder.decode`）：删除两段重复的解码逻辑（232 行），把手写
  `JS_GetTypedArrayBuffer` 探测 + `globalThis.DataView + JS_IsInstanceOf + 三属性读取`
  整体替换为一次 `jsrt_typed_array_data`。同时消除了裸 `JS_GetArrayBuffer` 对 TypedArray
  的 TypeError 残留（原 ArrayBuffer 路径探测失败残留会污染后续 TypedArray 路径）。
- `webassembly.c`：`qjs_wasm_new_module` 与 `qjs_wasm_validate` 两处裸探测统一；
  为 `m3_ParseModule` 保留 `ab_holder`（wasm3 保留输入指针），用无副作用 class guard
  获取 holder，兼顾统一与生命周期安全。
- `string_decoder.c`：`js_get_decoder_input` 的 TypedArray/ArrayBuffer 提取统一到
  `jsrt_typed_array_data`，补上遗漏的 DataView 支持；保留 string 的 `js_malloc`/`js_free`
  owned 语义与 6 个调用点不变（降低风险）。
- `node_buffer.c`：`get_buffer_data` → `jsrt_typed_array_data`（10 处调用点受益）；
  `Buffer.byteLength` 删除冗余的 `JS_IsInstanceOf + JS_GetArrayBuffer` AB fallback。
- `dgram_send.c`：`socket.send` 的手写 `Buffer.isBuffer + JS_GetArrayBuffer + .buffer 回退
  + string strlen` → `jsrt_to_bytes`，修复 Buffer 探测的 TypeError 残留和 string 含 NUL
  被 strlen 截断的问题，6 处释放点统一为 `jsrt_bytes_free`。

## 论证后不改（B 类）

- `fs_promises.c` / `fs_async_core.c` / `fs_sync_fd.c` 等：20+ 处手写提取均已用
  `JS_GetException` 正确清理探测异常，无残留 bug；每处 `malloc` 拷贝后把所有权交给
  async request，逐点改造会显著抬高回归风险，收益仅为精简。维持现状。
- `crypto_subtle.c` 的 `key_data_val`：来自 CryptoKey 内部 `__keyData` 属性，是引擎内部
  存储的 ArrayBuffer（类型确定），非用户输入裸探测。用户数据入参（argv[2] 等）前轮
  已统一为 `jsrt_typed_array_data`。
- `module/hooks.c`：source 提取按 enum 类型分派，catvod 回归前轮已修复，属安全点。

## 验证

| 项目 | 结果 |
|---|---|
| 增量编译（Release jsrt） | 通过 |
| 数据类型回归（36 断言） | 36/36 通过，含 DataView / byteOffset / BOM / stream / utf16 / 异常残留 / wasm 多类型 |
| HTTP body 多类型回归（8 断言） | 8/8 通过，string/AB/U8/DV 写出 + POST 多类型 + context 干净 |
| ASAN 数据类型 + HTTP | 无 UAF / 无越界 |
| ASAN A/B 泄漏对比（2000 次压力） | 改动版与干净 HEAD **完全一致**（16249 B / 20 alloc），零新增泄漏 |
| catvod class 根因点 | 本轮未触碰 http_response/hooks 核心逻辑，前轮修复保留 |

## 结论

全库输入输出数据类型处理点完成统一审计：A 类 bug/高价值点全部改造（14 文件），
B 类经论证维持现状。代码净减 709 行，异常残留隐患消除，ASAN A/B 证明零新增泄漏，
所有回归通过。
