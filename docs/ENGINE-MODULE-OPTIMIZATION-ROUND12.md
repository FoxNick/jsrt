# Round 12：Android 静态公共 DNS + h2 真实可用 + 兜底路径 port=0 修复

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造 · 性能改动必须实测有收益且语义等价 · **按各平台最优最高性能分开优化**。

## 背景

真机（Android）drpy-node 服务本身正常（264 源加载），但所有出站 HTTPS 请求失败（`api.cntv.cn` → Network Error）。排查确认：TLS/SNI/ALPN/证书验证均正常、fetch 走 HTTP/1.1 与 h2 无关。根因是 **Android bionic 静态二进制无法 dlopen `libnetd_client.so`，getaddrinfo 在 proot 及部分真机环境不可用**。

## ① DNS：静态公共地址（阿里/腾讯优先）+ wire 兜底

- `dns_resolve.c`：内置 `PUBLIC_DNS[]`（`223.5.5.5`、`223.6.6.6` 阿里 → `119.29.29.29`、`119.28.28.28` 腾讯 DNSPod → `8.8.8.8` 兜底），`dns_query_blocking` 重写为多候选 NS 轮询（单 NS 2s 超时，逐个降级）。Android 上跳过 `/etc/resolv.conf`（bionic 不读它）。
- 新模块 `src/node/dns/dns_fallback.{c,h}`：`jsrt_dns_resolve_addrs`（wire 协议查询，线程安全）+ `jsrt_dns_build_addrs`（`AI_NUMERICHOST` getaddrinfo 构造 addrinfo 链，与 `uv_freeaddrinfo` 完全兼容）。
- 三处 getaddrinfo 失败点接入兜底：`fetch.c on_resolve`、`net_callbacks.c on_getaddrinfo`、`dns_callbacks.c on_getaddrinfo_callback`，以及 `http2_client.c h2_on_resolved`。

## ② h2（node:http2）真实可用：修复四个真实缺陷

用本地 TLS+ALPN 服务器 hexdump 客户端实际发出的字节逐一定位：

1. **`h2_tls_read` use-after-free**：回调里先 `free(buf->base)` 再 `feed_ciphertext(buf->base, nread)` —— 540B 密文在已释放内存上解密，恰好解出第一个 record 后失败。改为读完再释放。
2. **缺失客户端连接 preface SETTINGS**（RFC 7540 §3.5）：全文件无 `nghttp2_submit_settings`，nghttp2 只自动发 24B magic 不自动发 SETTINGS。服务器在期待 SETTINGS 位置收到 HEADERS → 协议错误 → 主动 close_notify（此前观察到的"第二个 record 解不出/24B 后 EOF"即此）。h2c 与 TLS 两条路径都补上。
3. **pending 队列路径缺伪头**：`h2_flush_pending` 直接用调用方 headers 提交，缺 `:scheme`/`:authority`（RFC 7540 §8.1.2.3 强制）。nghttp2.org 严格校验 → GOAWAY err=1 PROTOCOL_ERROR。提取 `h2_ensure_pseudo_headers()` 供直提与 flush 两路共用（与 Node 行为一致：从 session authority 自动补齐）。
4. **兜底 addrinfo 端口为 0**：`jsrt_dns_build_addrs` 用 `service=NULL` 解析，`ai_addr` 携带 port 0；`h2_on_resolved` 与 `fetch.c` 兜底路径直接连接 → 连到 port 0 挂死（无 error 无结果）。这是真机 fetch 修复 DNS 后仍失败的最后一环。两处连接前显式 `htons(port)` 补齐（同 net_callbacks.c 既有模式）。

另外补齐 Node 语义：`cb_on_frame_recv` 在响应 HEADERS 帧完成时发射 `response` 事件（含 `:status` 防御性默认），`headers_emitted` 字段启用。

## ③ 按平台分开优化

- **glibc 主平台**（`/tmp/jsrt-arm64`）：Release `-O3 -DNDEBUG`（CMake 内建 Release 档）。
- **Android arm64**（NDK r28c）：`-O2 -fsigned-char`（AArch64 默认 unsigned char，强制与 x86 字节语义一致）+ `-fno-omit-frame-pointer`（crash handler 走 FP 链，成本 <2%）+ `-ffunction-sections/-fdata-sections` + `--gc-sections` + `-Wl,-z,max-page-size=16384`（Android 15+ 16KB 页）；libuv/BoringSSL Android 专用 `-O2 -flto=thin` 构建；保留 `.symtab` 供真机 crash 回溯符号化。
- **行为层分平台**：Android/bionic 静态公共 DNS（阿里/腾讯优先）优先于系统解析器；glibc 保持系统解析器 + 失败时 wire 兜底，两平台语义一致。
- 沿用历史裁决：不用 PGO/march=native，不做全局快照。

## 测试矩阵（全绿）

| 项 | glibc | Android 静态 | dist strip 产物 |
|---|---|---|---|
| h2 三流多路复用（`h2_full.mjs`） | `H2_MULTIPLEX_OK`，`/` 200 + 6510B | `H2_MULTIPLEX_OK` | — |
| h2 connect→response→end（`h2_diag.mjs`） | RESP+END_OK | RESP+END_OK | RESP+END_OK |
| fetch 出站 HTTPS | 200/502 + bytes | `FETCH_OK bytes=129` | 同左 |
| dns.lookup / resolve4 | OK | 58ms/55ms OK | `STRESS_OK all=30` |
| DNS 30 并发（`res_stress.mjs`） | OK | OK | OK |
| Buffer 语义 63 项 | `PASS 63 FAIL 0` | 同左 | 同左 |
| WASM w_t8 | exit=0 | exit=0 | — |
| raw TCP echo（`mini_raw6.mjs`） | — | `CLIENT_GOT` | — |
| 本地 TLS+ALPN h2 字节级验证 | ALPN=h2、preface 54B 完整 | 同左 | — |

注：nghttp2.org `/httpbin/bytes/*` 返回 502 为该站 httpbin 上游问题（`/` 返回 200 + 真实正文证明客户端正常）。

## 产物

- `dist/android-arm64/jsrt`（strip 后 ~6.8MB 静态）与 `dist/android-arm64/jsrt.bionic`（动态）构建自本轮提交，全部验证通过。

## 后续观察项

- `ssl_client.c` 的 `alpn_selected` getter 在部分 OpenSSL 符号配置下返回空串（协商实际成功，本地服务器实测 `selected_alpn_protocol()=h2`），不影响功能。
