# Round 16：Nodecat 源无数据续修 — gzip 双重解压 / stream.pipeline 数组形式

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。

## 背景

Round 15 后真机截图：服务正常启动（78 spider 注册、`Server listening on http://127.0.0.1:2333`），但源无数据，
日志出现两类错误：
- `jinpai home failed: cannot read property 'on' of undefined`（多次）
- `xingYa init/home failed: Request failed with status code 400/401`（上游鉴权，非引擎 bug）

## 根因（两个叠加缺陷）

### ① node:https glue 保留 `content-encoding` 头导致 gzip 双重解压

`src/node/node_https.c` 的 fetch-backed glue 把 fetch Response 的**全部**响应头原样复制给 axios。
但引擎 fetch 层（`src/http/parser.c::jsrt_http_message_to_js`）在构造响应时**已经对 gzip/deflate/br 解压过**。
axios http adapter 看到 `content-encoding: gzip` 头，又对已解压的数据做二次解压，
走 `stream.pipeline([res, createUnzip()], noop)` 路径，最终抛错 `cannot read property 'on' of undefined`。

修复：glue 复制响应头时过滤掉 `content-encoding` 和 `content-length`（后者同理是解压前的长度，会误导 axios 的 maxContentLength 检查）。
这样 axios 不再二次解压，直接消费 fetch 已解压的数据。

### ② `stream.pipeline()` 不支持 Node 标准的数组形式 + 返回值错误

`src/node/stream/utilities.c::js_stream_pipeline` 有两个缺陷：
1. Node 支持 `pipeline([a, b], cb)` 数组形式（axios 用的就是这个），引擎只支持展开形式 `pipeline(a, b, cb)`；
   数组被当成单个 stream，`stream_count=1`，`last_stream` 是数组本身（无 `.on`）。
2. 成功路径 `return JS_UNDEFINED`，而 Node 语义要求返回**最后一个 stream（destination）**，
   axios 依赖该返回值挂 `data`/`end` 监听。

修复：
- 检测 `argc==2 && JS_IsArray(argv[0])`，展开数组为 `flat[n+1]` 后递归调用自身。
- 成功路径改为 `return JS_DupValue(ctx, last_stream)`，错误路径仍返回 undefined 并回调 error。

## 实测验证（Android arm64 静态二进制，与真机部署一致）

Nodecat 三源端到端（启动 → home → category）：

| 源 | HOME | CATEGORY | 视频数 |
|----|------|----------|--------|
| jinpai | 200 / 8080B / 6 class | 200 / 5986B | **30** |
| huajuan | 200 / 11939B / 7 class | 200 / 8174B | **40** |
| muou | 200 / 5681B / 6 class | 200 / 14149B | **72** |

错误日志为空（修复前 jinpai 反复报 `on of undefined`、muou category 500）。
muou 的 500 也是同一 gzip 双重解压根因，一并修复。

回归（Round 15 的修复未破坏）：zlib `windowBits 32/47` OK、异常可捕获、fetch body stream 完整。

## 交付

- 源码 2 文件：`src/node/node_https.c`、`src/node/stream/utilities.c`。
- Android arm64 双二进制重新构建部署：`dist/android-arm64/jsrt`（6.8MB）、`jsrt.bionic`（6.5MB）。
- XingYa 400/401 是上游鉴权响应，非引擎问题，无法通过运行时修复。
