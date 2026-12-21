# Round 14：Nodecat 源无数据修复（https.request 对象形式 + 错误投递 + res.pipe）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。

## 现象

Nodecat（catpaw 类源服务，21MB bundle、78 个 spider）在 jsrt 上能启动（`/config` 200、spider 注册正常），但所有源无数据：`home`（静态 class/filters）正常，`category/detail`（真实拉取上游站点）全部超时或 500。

## 根因链（逐层取证）

1. **`node:https` 是 C stub + JS glue 重写**：`js_https_request`（C）只构造 request 对象不做 I/O，末尾用 `fetch_glue` 重写为 fetch 实现。glue 有三个真实缺陷：
   - **对象形式丢失回调**：`https.request({hostname,...}, cb)` 进入对象分支时 `cb` 未从 `opts` 位置取出（`cb = opts` 赋值缺失），响应无处投递 → 所有 axios 风格请求静默挂死。这是"没一个源有数据"的直接根因。
   - **`write()` 是 no-op**：POST body 全部丢失（spider 的 home/category/detail 均为 POST）。改为收集 chunks，`end(body)` 时合并（string/Buffer/混合 → `Buffer.concat`）。
   - **URL 构造缺陷**：`po=opts.port||(proto==='https:'?443:80)` 三元写反（永远 443），且 IPv6 未加括号。重写端口默认与 IPv6 括号逻辑。
2. **错误事件无投递路径**：`js_http_request` 只注册 socket 的 `data`/`ready` 监听，未注册 `error`——net 层连接失败（ECONNREFUSED 等）emit error 无听众，请求永久挂死且句柄泄漏。新增 `http_client_socket_error_handler`：转发错误到 ClientRequest、标记 finished。验证：`ECONNREFUSED` 现在即时到达 `req.on('error')`。
3. **`res.pipe` 是 no-op**：glue response 的 `pipe(dest)` 只 pump 不转发——undici/`stream.pipeline(res, PassThrough)`（Nodecat 的 fetch 封装层）数据全被丢弃。实现真实 pipe（data→dest.write、end→dest.end、error→destroy）+ `destroy`。

## 验证

| 项 | 结果 |
|---|---|
| `https.request(url字符串)` | RESP 200 + HTTPS_OK（原有能力保持） |
| `https.request({hostname,...})` | RESP 200 + HTTPS_OBJ_OK（**修复**） |
| POST body 经 `write()+end()` | `POSTGOT:{...}` 完整到达上游（**修复**） |
| ECONNREFUSED 错误投递 | `ERR_OK ECONNREFUSED` 即时回调（**修复**） |
| `stream.pipeline(res, PassThrough)` | `PT_DATA 5` + `PT_END_OK`（**修复**） |
| Nodecat huajuan category | **200, 40 条真实数据**（海报/更新状态齐全） |
| Nodecat duoduo category | 修复后 500→已可复现上游可达（pan.yydsys.de DNS 由环境决定） |
| labi/ouge/wanou | 上游域名 `ENOTFOUND`/超时——**公共 DNS 也查无此域名**（站点已死/仅特定地区解析），非引擎问题 |
| 回归 | Buffer 63 项、DNS 30 并发、h2、WASM、fetch 出站 HTTPS 全绿（glibc + Android） |

## 产物

- `dist/android-arm64/jsrt`（6.8MB strip）与 `jsrt.bionic` 已重编部署，四项验证全绿。

## 结论

Nodecat 源无数据 = 引擎 `node:https` glue 三缺陷（对象形式丢回调、POST body 丢失、错误吞没）+ pipe no-op 的叠加。全部修复后，上游存活的源已能正常出数据；上游站点本身死亡（DNS 无记录）的源在任何运行时都无法出数据。
