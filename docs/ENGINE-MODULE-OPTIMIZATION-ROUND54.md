# Round 54：DNS 解析缓存（capsid 0009 借鉴）+ 可测试性修复

## 一、实施内容：进程级 DNS 解析缓存

capsid 0009（httpclient-pre-resolve-and-policy-pool）的核心优化点是 DNS 预解析复用。jsrt 的 net socket 连接路径（`js_socket_connect`）与 fetch 连接路径（`fetch_start_internal`）此前每次连接都发起裸 `uv_getaddrinfo`，同 host 的高频连接重复付出解析往返。

新增 `src/util/dns_cache.{c,h}`（~200 行）：

- **每运行时实例**（挂 `JSRT_Runtime.dns_cache` opaque 指针，`JSRT_RuntimeFree` 释放），键为小写化 hostname，存首个 addrinfo 条目（`sockaddr_storage` 整体，端口强制清零）；
- **TTL 30s**（`JSRT_DNS_CACHE_TTL_MS` 编译期可覆盖，供单元测试）；容量 32 条，满时按插入序 FIFO 驱逐；过期惰性清除；
- **失败永不缓存**（负缓存会掩盖瞬态解析故障整整一个 TTL）；net 的 DNS wire-protocol fallback 结果同样入缓存；
- **非线程安全设计**：缓存只从所属运行时的 libuv loop 线程访问（getaddrinfo 回调与连接发起同线程），与 worker 每线程一 runtime 的模型一致。

接入点（均为缓存命中直接 `uv_tcp_connect` 跳过解析，miss 走原路径并在成功回调 `store`）：
1. `src/node/net/net_socket.c` `js_socket_connect` DNS 分支；
2. `src/node/net/net_callbacks.c` `on_getaddrinfo` 成功路径（含 fallback 结果）；
3. `src/http/fetch.c` `fetch_start_internal` 发起处 + `on_resolve` 成功路径。

## 二、单元测试抓出并修复的缺陷

`/tmp/r54-dnscache-test.c`（C 断言单测，直接链 dns_cache.c + libuv 静态库）：

1. **端口清零契约缺失**：fetch 的 `getaddrinfo(host, port_str)` 结果自带端口；缓存若不清零端口，调用方漏盖章时会静默连错服务。测试断言命中端口 == 0 抓出 → store 时强制清零；
2. **FIFO 驱逐平局错误**：同毫秒存储的条目 `expires_ms` 相同，原「最早过期驱逐」在严格小于比较下 slot 0 永远幸存 → 加 `insert_seq` 单调序号做真 FIFO；
3. **`<stdlib.h>` 缺失**：`calloc/free` 隐式声明（隐式声明在指针宽度差异平台是未定义行为）→ 补 include。

单测覆盖：空查 miss、存储+命中、大小写不敏感、端口清零、IPv4 地址字节比对、40 host 填满后最早条目被驱逐且最新条目存活、短 TTL 过期失效。**全部通过**。

## 三、功能与回归验证

arm64（/tmp/audit-arm64，含修正后重建）：
- net 路径：localhost 连续 5 次连接（缓存命中）全部 connected；fetch 3 次 + 直连 IP 各正常；
- 失败不缓存：`nonexistent-host-r54.invalid` 两次连接各自独立 ENOTFOUND（第二次确实再次发起解析）；
- 8 项回归全部 IDENTICAL；
- ALS 专项 7/7、ALS 方法 8/8、worker-module-surface OK；
- sem 全套：21/21、44/44、其余 rc=0；
- worker-recovery：RC 与输出模式与基线一致（同等后台负载下基线同样 12 booms/line23，差异为时序敏感测试 + 构建争抢 CPU，非回归；见验证记录）。

Android arm64（/tmp/r52-android，NDK r30）：编译成功，PIE 保持，`dns_cache_store`/`dns_cache_lookup` 符号链入。

## 四、收益评估的诚实说明

本机（Android proot）localhost 经 /etc/hosts 无真实解析往返，缓存收益场景无法在本机量化（实测 median 1063→1168µs，±10% 噪声内，无回归）。收益预期在真实 DNS 往返场景（公网 host 高频连接），需要部署环境实测；缓存命中的正确性风险（连错地址）已被单测 + 真实连接测试覆盖。

## 五、未实施 / 后续

- 连接池（keep-alive 复用层）：capsid 0009 的另一半，涉及 http_client 生命周期重构，收益依赖长连接负载证据，暂缓；
- `JSRT_DNS_CACHE_TTL_MS` 的运行时可配置（Node 无此表面，不做）。
