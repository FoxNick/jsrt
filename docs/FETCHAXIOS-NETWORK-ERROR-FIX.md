# cat 源网络错误空值崩溃修复报告

## 问题现象

真机执行 cat 源时反复刷屏：

```
[request] Request error: SSL read failed or timeout
[request] get error response Text failed: cannot read property 'data' of undefined
String.parseX error: JSON5: invalid end of input at 1:1
nationContent error: cannot read property 'errnoCode' of null
```

用户反馈「央央代理不能播」。

## 排查结论

### 央央源本身正常（非引擎 bug）

在沙箱用最新 jsrt 启动 drpy-node 服务，实测 `央央[官]` 全链路：

| 接口 | 结果 |
|---|---|
| home | 正常返回 5 个分类 |
| category(栏目大全) | 正常返回新闻联播等节目列表 |
| detail | 正常返回多集播放列表 |
| play | 返回 `https://cntv.playdreamer.cn/.../2000.m3u8`，实测 HTTP 200 + 有效 m3u8（22085 字节） |

结论：源本身和网络正常时能播。真机的 `SSL read failed or timeout` / `Request timeout for 5000ms exceeded` 是**真机网络环境**（VPN/境外访问国内 CDN）问题，历史日志（11-29）同样存在，非本轮或引擎回归。

### 真实 bug：axios 兼容层网络错误未规范化

完整错误链：

1. jsrt 原生 fetch（`src/http/fetch.c:907`）在连接失败/SSL/超时时 reject 一个普通 `Error`（`JS_NewError`，name=`Error`），message 形如 `SSL read failed or timeout` / `Fetch aborted`，**只有 message，无 response 字段**。
2. drpy-node 的 axios 兼容层 `libs_drpy/fetchAxios.js` 的 catch 里，旧判断只认 `err.name === 'AbortError'` 或 `err.name === 'TypeError' && message.includes('fetch')`。jsrt 的错误两者都不满足 → 走 `else` 原样抛出，仍无 response。即使命中 AbortError 分支，构造的 timeoutError 也无 response。
3. 上层 `libs_drpy/drpyInject.js:250` 无条件 `const {response: resp} = error; Buffer.from(resp.data)` → `resp` 为 undefined → `cannot read property 'data' of undefined`。
4. 返回的 `content: ''` 被下游 `JSON5.parse('')` → `invalid end of input at 1:1`，再级联 `errnoCode of null`。

## 修复

### `libs_drpy/fetchAxios.js`（治本）

catch 块统一规范化所有网络层错误：

- 若 `err.response` 已存在（validateStatus / 重定向等业务错误），原样抛出，不覆盖 status/headers。
- 否则按 message 识别 abort/timeout/SSL/连接失败，构造 axios 标准错误：
  - `isAxiosError = true`
  - `code = ECONNABORTED`（超时/abort）或 `NETWORK_ERROR`
  - **补齐 `response = {data, status:0, headers:{}, ...}`**，`data` 类型与 `responseType` 匹配（arraybuffer→空 ArrayBuffer，json→null，其他→''）

### `libs_drpy/drpyInject.js`（双保险）

catch 里 `const resp = (error && error.response) || {status:0, headers:{}, data:''}`，`Buffer.from(resp.data || '')`。即使某路径漏补 response 也不崩。

## 验证

| 项目 | 结果 |
|---|---|
| 超时错误（不可达 IP，1.5s） | `code=ECONNABORTED`, `HAS_RESPONSE=true`, `status=0`；模拟 drpyInject 解构 `Buffer.from(resp.data)` 正常返回 len=0 |
| 正常请求（api.cntv.cn） | HTTP 200，数据完整（8057 字节） |
| HTTP 404 | 保留原 response：status=404, code=ERR_BAD_REQUEST（业务错误未被误伤） |
| 央央源全链路（home/category/detail/play） | 全部正常，服务日志无 `data of undefined` |
| 25 个 cat 源 home 批量 | 18 个 OK（含央央、河南电视代理）；7 个 FAIL 均为环境/源问题（缺 music.db、源文件内容为 HTML、模块依赖），非引擎 bug |

## 同步范围

修复已同步到所有交付副本：`jsrt-drpy-node-delivery`、`five-platform-test`、`jsrt-turbo-clean`、`jsrt-turbo-build`、`jsrt-arm64-delivery`（含 node-turbo）、源码仓库 `drpy-node-run`。
