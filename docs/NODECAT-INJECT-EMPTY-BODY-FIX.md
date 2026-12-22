# Nodecat 源无数据根因：fastify inject() 在 jsrt 下返回空 body

## 现象

用户反馈 Nodecat 所有源无数据，客户端调用 `http://127.0.0.1:2333/t4` 拿到的 T4 订阅站点配置正常（68 个站点），但每个站点的 `api` 地址（`/api/<key>`）调用后返回 `{}`，播放器无内容。

## 排查过程与证据

1. `/t4` 调用是**对的**：返回 200、`sites_count=68`，内容是站点配置清单（每个站点给出 `api: http://127.0.0.1:2333/api/<key>`）。它本身不返回视频数据。
2. 真正的取数接口是 `/api/<key>`（GET/POST），由 bundle 的 `p` handler 解析 query/body 参数后调用内部 `Jv()`。
3. 直接 HTTP 调用 `/spider/<key>/3/home` → **有数据**：jinpai 8080B / huajuan 11939B / muou 5681B。
4. 但 `/api/<key>` → **统一返回 `{}`**，与 key 无关。
5. 在 `Jv()` 里注入诊断：
   - 把 `c.json()` 换成 `JSON.parse(c.body)` 并打印错误 → `[JPARSE] Unexpected end of JSON input`。
   - 打印 `inject` 响应对象 → `statusCode:200`、`body:""`、`payload:""`、`rawPayload` 空、`keys:[raw,headers,statusCode,statusMessage,trailers,cookies,rawPayload,payload,body,json,stream]`。
   - 服务端日志里能看到我直接发的 `/spider/...` 请求，但**看不到 inject 触发的请求**。
6. 结论：`Jv()` 用 `await t.inject({method:"POST", url:"/spider/<key>/3/home", payload})` 做内部调用，fastify 的 `inject()`（light-my-request）在这个引擎下虽然返回 200，但响应 body 为空 → `c.json()` 抛异常 → `catch{return {}}` 吞掉 → 所有 `/api/<key>` 返回 `{}`。
7. **排除项**：
   - 不是引擎 stream 改动回归：临时回退 Round 17 的 nextTick 延迟后仍然 `{}`。
   - 不是上游源失效：`/spider/` 直连有真实数据。
   - 不是 `/t4` 调用方式错误：`/t4` 返回正常站点清单。

## 修复

在 bundle 顶部注入 `__jsrtLocalPost()`：用真实 loopback HTTP 请求（`node:http` 的 `http.request` 到 `t.server.address().port`）替代 `t.inject()`。只替换 `Jv()` 里那一处 inject 调用，其余 inject 用法不动。

```js
globalThis.__jsrtLocalPost = async function(t, path, payload, headers){
  const http = require('node:http');
  const port = t.server.address().port;
  const body = JSON.stringify(payload || {});
  return await new Promise((resolve, reject)=>{
    const req = http.request({host:'127.0.0.1',port,path,method:'POST',
      headers:Object.assign({'content-type':'application/json','content-length':Buffer.byteLength(body)},headers||{})},res=>{
      let data=''; res.on('data',c=>data+=c); res.on('end',()=>resolve({statusCode:res.statusCode,body:data,payload:data,json:()=>JSON.parse(data)}));
    });
    req.on('error',reject); req.write(body); req.end();
  });
};
```

## 验证（Android arm64 静态二进制 + 修复后 bundle）

启动正常（`migu catalog ok: groups=3 channels=90`），`/api/<key>` 全部出数据：

| 接口 | 修复前 | 修复后 |
|------|--------|--------|
| `/api/jinpai` | `{}` (2B) | **8080B** `{"class":[...]}` |
| `/api/huajuan` | `{}` (2B) | **11939B** |
| `/api/muou` | `{}` (2B) | **5681B** |
| `/t4` | 15102B 站点清单 | 15102B（不变，正常） |

## 交付

- 修复后 bundle：`/sdcard/jsrt-dist/Nodecat/index.js`（21082935 字节，md5 `b9088a12…`），原文件备份为 `index.js.pre-inject-fix`。
- 一键脚本：`/sdcard/jsrt-dist/fix_api.sh` —— 真机执行后自动备份、替换 bundle、重启服务并验证 `/api/jinpai` 是否有数据。

> 真机 app 私有目录 `/data/user/0/io.tempage.dorynode/files/bin/` 在本环境不可访问，需用户在真机 dorynode 终端执行 `sh /sdcard/jsrt-dist/fix_api.sh` 完成替换。
