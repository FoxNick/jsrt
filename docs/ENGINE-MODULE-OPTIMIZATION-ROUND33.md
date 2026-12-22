# Round 33：全量 68 源测试 — 崩溃点排查

> 用户要求：不只测改过跑通的三个源，所有源都要测试，找出崩溃点。

## 方法

从 `/t4` 拿全量 68 个站点清单，按每个站点的 `api` 字段提取真实模块名（`t4_jinpai` → `/api/jinpai`），逐个 POST `/api/<module>`：
1. **串行全量**：68/68 探测，每次检查服务进程存活
2. **12 并发全量**：68/68 同时打，制造高负载检验 C 层稳定性
3. 检查服务端日志有无 `FATAL/SIGSEGV/SIGABRT/heap corruption`
4. 对失败源用独立 Python（不经过引擎）验证上游可达性

## 结果

| 测试 | 有真实数据 | 错误 | 空对象 `{}` | 服务崩溃 |
|---|---:|---:|---:|---|
| 串行 68 源 | **53** | 14 | **0** | **无** |
| 12 并发 68 源 | 47 | 21 | 0 | **无** |

（`{}` 为 0 证明 Round 23 的 inject 空 body 修复在全量源上生效。）

### 53 个正常源（节选，均有真实 `{"class":[...]}` 数据）
douban/upinfo(3551)、muou(5681)、wanou(9789)、labi(7765)、shandian(4815)、duoduo(7552)、ouge(9368)、huajuan(11939)、guanying(20480)、miniyingshi(12446)、doubi(20921)、juzhi(9543)、jinpai(8080)、hanxiaoquan(10533)、hanjutv(57507)、girigiri(11142)、ciyuancheng(9844)、gyys(23125)、guipian_pan(6626)、hongguo_kore(2861) 等。

### 14 个失败源（全部为上游网络/业务错误，非引擎崩溃）
| 源 | 错误 |
|---|---|
| libvio | 超时（"立播暂无可用域名"） |
| yingtan | 500 上游异常 |
| xifannext | 超时 |
| zhuiju | 500 上游异常 |
| juxiafan | 500 "剧下饭上游暂不可用" |
| dbku | 超时 |
| dashixiong | 500 "大师兄接口请求失败 (network)" |
| jiong / czzy / xiaopingguo / mino | 500 `connection refused` / `ECONNREFUSED` |
| dmbus | 500 `fetch failed` |
| dmghg | 500 "动漫共和国：接口请求失败，请检查网络" |
| live2vod | 超时 |

独立 Python 验证：`http://43.145.33.254:27990/app/channel?top-level=true` 与 `https://dmbus.cc/list-3.html` 均超时（不经过引擎），确认上游失效。

## 崩溃点结论

**全量 68 源串行 + 12 并发压测均未发现 C 层崩溃点**（日志 2210 行，无 FATAL/SIGSEGV/SIGABRT/heap corruption，进程全程存活）。

日志中大量 `UnhandledPromiseRejectionWarning: Can't find dataPath: /xxx` 来自 Nodecat bundle 自身的 db 路径初始化（由 R30 的 rejection tracker 暴露），不是引擎异常；且 68 源压测后无累积崩溃。

## 说明

用户真机截图出现的 SIGSEGV 已在 R18 通过 hybrid GC 幂等摘链防护 + crypto 引用计数修复处理；本轮全源压测未再复现任何崩溃。若真机仍有崩溃，需提供真机崩溃日志的 `pc`/`si_addr` 以精确定位（本环境无法访问真机 app 私有目录）。

## 交付
本轮无源码改动（全源验证确认健康）。探测与报告脚本在 `data/local_workspaces/Jsrt/`。
