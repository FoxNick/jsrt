# Round 15：Nodecat 无数据续修 — zlib windowBits 47 + 不可捕获异常 + fetch/h2 body 修正

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造 · 实测有收益且语义等价。

## 背景

真机截图显示 Nodecat 服务启动正常（78 spider 注册），但源无数据，日志三类错误：
- `XingYa home failed: Request failed with status code 401/400` — 上游鉴权响应，说明 HTTPS 层已打通（Round 14 成果），非引擎 bug。
- `[fastify-error] AuvFun 源协议配置暂时不可用` — 上游源配置失效，非引擎 bug。
- **`jinpai home failed: windowBits must be between 8 and 15`** — 引擎 zlib 实现 bug，本轮修复目标。

## 根因与修复

### ① zlib windowBits 校验过严（真机报错直接根因）

`src/node/zlib/zlib_options.c` 校验 `abs(windowBits) > 15+16(31)` 即拒绝。Node 语义支持：
- `8..15` 基础窗口；`+16` gzip；`+32` 自动检测 gzip/zlib；负值 raw deflate。
- `windowBits: 47`（=15+32）是 spider 处理混合压缩响应的标准写法，`unzipSync` 内部也用它。

改为按位判断：`flags = base & ~15` 只允许 `16`/`32` 组合，`bits = base & 15` 要求基础位 ≥8。
`zlib_internal.h` 新增 `ZLIB_FORMAT_AUTO`，`unzipSync`/`unzip` 改传该格式，语义更清晰。

### ② InternalError 不可捕获（潜在进程级崩溃）

quickjs-turbo 把 `JS_ThrowInternalError` 实现为 **uncatchable error**（`js_set_uncatchable_error`），
但 jsrt 的 40 个 Node 兼容模块在 205 处用它上报普通运行时错误（zlib 数据错误、I/O、loader）。
实测：`zlib.inflateSync` 遇到坏数据抛 `Inflate failed: Data error`，**连顶层 try/catch 都接不住**，
直接终止脚本——spider 处理上游坏 payload 时会整进程崩。

修复：`src/compat_error_shim.h` 通过 CMake `-include` 强制注入 jsrtcore 全部 TU，
把 `JS_ThrowInternalError` 重映射到可捕获的 `JS_ThrowPlainError`（plain Error + backtrace）。
引擎 deps/ 独立编译，不受影响；Node 侧语义与真实 Node 一致（这些是可 catch 的 Error）。

### ③ fetch Response.body 恒为 null（WHATWG 违例）

`src/http/parser.c` 的 WHATWG 响应构造把 `body` 硬编码为 `JS_NULL`，注释称"ReadableStream 未实现"——
但引擎 `src/std/streams.c` 早已实现完整 ReadableStream。axios fetch adapter 对
`responseType:'stream'` 用 `res.body.getReader()`，拿到 null 直接 500。

修复：用引擎原生 `new ReadableStream({start(controller){enqueue(Uint8Array);close()}})` 包住缓冲 body，
单 chunk + close，与引擎缓冲式 fetch 语义一致；全局不可用时回退 null（规范允许）。

### ④ h2 data 事件传裸 ArrayBuffer（Node 语义违例）

`src/node/http2/http2_client.c` 的 `data` 事件传 `JS_NewArrayBufferCopy` 的裸 ArrayBuffer，
Node consumer（axios h2 adapter、stream pipeline）读 `.length` / `Buffer.concat` 会失败。
实测本地 h2 服务器响应：`DATA undefined` 刷屏。

修复：新增 `h2_chunk_buffer()` 用引擎全局 `Uint8Array` 构造函数包装 ArrayBuffer，三处派发点统一使用，
实测 `DATA 8192` 正常（Uint8Array 带 .length）。

## 实测验证（glibc + Android 静态 arm64 双平台）

- zlib 矩阵：`windowBits 32/47` 对 zlib 数据 OK；`47` 对 gzip 数据自动检测 OK；`31/-15/8` 数据错按 Node 语义报 Data error。
- 异常可捕获：fs RangeError / zlib RangeError / zlib Data error / JSON SyntaxError 全部 `CAUGHT`，脚本跑完 `AFTER`。
- fetch body：`res.body.getReader()` 读到完整 `hello-body-stream`（17 bytes），`text()` 兜底仍正常。
- h2 data：`DATA 8192` typed array，RESP 200 + END_OK。
- Nodecat：jinpai home 200（不再报 windowBits 错）；huajuan category 200 返回 40 条真实数据（"新剧抢先看"等含海报/更新状态）。
- Android 静态版 `dist/android-arm64/jsrt` 独立复跑上述 zlib/异常/fetch 用例，全过。

## 交付

- 提交源码 7 文件 + `src/compat_error_shim.h`（新文件）。
- Android arm64 双二进制重新构建并部署：`dist/android-arm64/jsrt`（静态 6.8MB）、`jsrt.bionic`（6.5MB）。
- 真机仍无数据的源（XingYa 401/400、AuvFun 配置失效）属上游问题，非引擎可修。
