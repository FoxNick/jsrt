# Round 17：全 API 面深入审计 — crypto / streams / 内建模块 / 定时器 / 字节码边界

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。

## 方法

- 全量告警构建（`-Wall -Wextra -Wshadow -Wcast-qual -Wundef -Wsign-compare -Warray-bounds -Wdangling-pointer=1 -O2` 等），逐条核实（4087 条告警，新增代码零严重告警）。
- 行为级 API 审计脚本 18 组（`/tmp/api_audit*.mjs`、`consumers.mjs`、`rlp.mjs`、`sign2.cjs`、`sw_test.mjs` 等），覆盖 Buffer/crypto/zlib/stream/http/net/dns/ESM/定时器。
- 每项修复均在 glibc 审计构建 + Android arm64 静态/Bionic 双二进制实测。

## 修复清单（14 项真实缺陷）

### 静态告警核实
1. `src/util/ssl_client.c`：`SSL_get0_alpn_selected` 第三参数 `unsigned char` → `unsigned int*`（栈越界写/高位垃圾长度）。
2. `src/jsrt.c`：`JSRT_CmdRunEmbeddedBytecode` 中 `long exe_size = ftell()` 失败返回 -1 时与 `size_t` 比较失效、 bytecode_start 可能为负 → 加 `exe_size < 0` 与 `bytecode_size > exe_size - (8+boundary_len)` 双守卫。

### CommonJS / ESM 导出语义
3. `src/node/string_decoder.c`：`require('string_decoder')` 改为返回 ctor 本身且 `ctor.StringDecoder = ctor`；ESM named/default 均为 ctor（Node 语义）。
4. `src/node/node_modules.c`：`timers/promises` 缺 `JS_AddModuleExport` 分支 → 补 setTimeout/setInterval/setImmediate/default。
5. `src/node/node_modules.c`：`stream/web` 只有 CJS init → 新增 `js_node_stream_web_init`，导出 Web Streams 构造器（named + default）。
6. `src/node/node_modules.c`：`JSRT_LoadNodeModule` 对未知/无 ESM 入口模块返回 NULL 却不抛异常，导致动态 import 以 `unknown` 拒绝 → 改为抛 `Cannot find module '...'` ReferenceError。
7. `src/node/node_modules.c`：新增 `stream/consumers`（text/json/buffer/arrayBuffer/bytes/blob）与 `readline/promises`（createInterface + async Iterator）两个内建模块，兑现 `module.builtinModules` 的承诺。

### 定时器与 Promise API
8. `src/node/node_timers.c`：`setImmediate('v')` 忽略 value → 经 JS 边界函数 resolve(value)。
9. `src/std/timer.c`：`uv_timer_start` 使用 libuv 缓存的 `loop->time`（只在 uv_run 开头刷新），导致 `setTimeout(10)` 实测 0ms 立即触发 → 启动前 `uv_update_time()`（对齐 Node `getLibuvNow()`）。实测 10/20/50/100ms 均准确。

### crypto sign/verify（4 处连锁缺陷）
10. `src/node/crypto/node_crypto_sign.c`：`createSign('SHA256')` 纯哈希名被拒（只认 RSA-* 前缀）→ 纯哈希名按 RSA PKCS#1 v1.5 处理。
11. 同文件：`Sign.update()`/`Verify.update()` 只接受 TypedArray、拒绝 string → 改用 `jsrt_to_bytes()`，与 hash/hmac 一致。
12. 同文件：`sign.sign()`/`verify.verify()` 只认裸 CryptoKey，不认 `generateKeyPairSync` 返回的 KeyObject → 新增 `js_node_keyobject_get_cryptokey()` 访问器并统一解包。
13. 同文件：`verify.verify()` 不接受 hex/base64 字符串签名 → 新增编码解码，遵循 Node 的 `signatureEncoding` 参数。

### streams（4 处连锁缺陷）
14. `src/node/stream/writable.c`：Transform 的 `_flush(cb)` 从不被调用 → `js_writable_end` 中在 `_final` 前调用 `_flush`，deflate/gzip 尾块才能刷出。
15. `src/node/stream/event_emitter.c` 与 `readable.c`：`on('data')` 与 `pipe()` 同步进入 flowing，导致随后注册的 `on('end')`/pipeline 的 `finish` 监听来不及挂载 → 推迟到 `process.nextTick`（对齐 Node 异步语义）。
16. `src/node/zlib/zlib_streams.c`：zlib 流 `write('str')` 报 "Invalid chunk type"、输出裸 ArrayBuffer 无 `.length` → 输入改用 `jsrt_to_bytes()`，输出改为 Buffer/Uint8Array。
17. `src/node/stream/transform.c`：`push(null)` 未调用 `stream_end_pipes()` → Transform 链末端无法结束下游。
18. `src/node/stream/utilities.c`：`pipeline()` 回调在 setup 时即触发（早于数据），且 `Readable` 没有 `Symbol.asyncIterator` → 改为监听 destination 的 `finish` 事件，并给 `Readable.prototype[Symbol.asyncIterator]` 挂上 iterator，使 `for await` 可用。

### Android 分配器一致性
19. `src/crypto/crypto_rsa.c`：`i2d_PUBKEY`/`i2d_PrivateKey` 分配的内存用 `free()` 释放，Android Scudo 严格校验分配器类型导致 `generateKeyPairSync` 触发 SIGABRT（glibc 宽容未暴露）→ 改用 `jsrt_static_openssl_free()`（即 `OPENSSL_free`）。

## 实测验证

- glibc 审计构建：18 组行为脚本全部通过；zlib 四段 pipeline 往返 `stream gzip test` 成功；RSA sign/verify SHA256/384/512 `verify=true`；`readline/promises` for-await 输出 `l1|l2`；`stream/consumers` 5 方法全绿。
- Android arm64 静态 + Bionic 双二进制重编（strip 后 static 6827792B / bionic 6541376B），RSA sign、zlib stream、consumers、stream/web、timers 全部通过。
- Nodecat 端到端（静态二进制，端口 8899）：启动 `migu catalog ok: groups=3 channels=90`；jinpai home 8080B / huajuan 11939B / muou 5681B，与 Round 16 基线一致。

## 交付

- 源码 18 文件：`ssl_client.c`、`jsrt.c`、`string_decoder.c`、`node_modules.c/.h`、`node_timers.c`、`timer.c`、`node_crypto_sign.c`、`node_crypto_internal.h`、`node_crypto_keyobject.c`、`crypto_rsa.c`、`writable.c`、`event_emitter.c`、`readable.c`、`transform.c`、`utilities.c`、`stream_internal.h`、`zlib_streams.c`。
- Android arm64 双二进制重编部署：`dist/android-arm64/jsrt`、`jsrt.bionic`，并同步 `/sdcard/jsrt-dist/`。
- 未做：Round 9-14 遗留的 9 个仅 CJS 模块（assert/strict、path/posix 等）的 ESM 别名，属低风险补全项，不在本轮行为缺陷范围。
