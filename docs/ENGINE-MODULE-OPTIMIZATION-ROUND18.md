# Round 18：C 层崩溃与内存安全审计（依真机 SIGSEGV 截图）

> 用户要求：严格逐个深入审计 **C 层**修复，JS 项目不改。
> 真机截图：`si_addr=0x8 pc=0x562ad8 sig=11`，LAST ALLOC OPS 大量 realloc/free。
> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。

## 崩溃精确定位

用与真机部署版 **Build ID 完全一致**（`6475c441…`）的 unstripped 二进制做 addr2line：

```
0x562ad8  list_del                      deps/.../source/list.h:78
0x562acc  qjs_free_context_internal     deps/.../source/quickjs.c:3114
0x562ae0  js_hybrid_free_object_root    deps/.../source/vm/src/common/memory/hybrid-gc.inc:628
```

崩溃链：`js_hybrid_free_object_root` → `list_del(&root->link)` → 访问 `NULL->next`（0x8）。
根因：fast-RC 释放路径与 GC finalization 竞争时，同一个 GC 对象可能已被 `list_del` 摘链（`list_del` 的 fail-safe 把 `link.prev/next` 都置 NULL），再次传入 `js_hybrid_free_object_root` 就会对空指针写 → SIGSEGV。

## 修复（2 项，均为 C 层）

### 1. hybrid GC 双重摘链防护
`deps/quickjs-turbo/source/vm/src/common/memory/hybrid-gc.inc`
`js_hybrid_free_object_root()` 在 `list_del` 前检查 `root->link.prev/next` 非空；已摘链则跳过，并把两者都置 NULL。这是最小、幂等的防御，避免重复释放同一根节点时崩在 list_del。

> 该文件通过 backport 注入（Backports.cmake 的 OBJECT_DEPENDS 已含 hybrid-gc.inc），全量重编生效。

### 2. crypto sign/verify 引用计数泄漏
`src/node/crypto/node_crypto_sign.c`
Round 17 新增的 `js_node_keyobject_get_cryptokey()` 返回 `JS_DupValue`，但 sign.sign()/verify.verify() 的成功路径与多个错误路径从未释放该 `crypto_key` 引用。修复：
- 读完 `algorithm.name` 后立即 `JS_FreeValue(ctx, crypto_key)`（`key_data_val` 自带 `__keyData` ArrayBuffer 引用，仍有效）；
- 补齐 `!key_data`、`!sig_str`、signature 解码失败、typed-array 失败等早退路径的 `crypto_key` 释放。

引用计数现在每条路径对称，消除 context 释放时残留根对象导致的 GC 异常。

## A/B 排除（确认不是回归）

- 把 5 个 stream C 文件回退到 Round 16 版本重建，`fastify.inject()` 仍返回空 body → inject 空 body 是引擎**长期存在**的问题（用户已用 JS bundle 侧 loopback 补丁规避），非 Round 17 stream 改动引入。已恢复 Round 17 源码。
- 独立 crypto 压力（50×sign/verify/hash/hmac）与 GC 压力（100×crypto+stream pipeline+consumers）在 Android 静态版均通过，无崩溃。

## 验证

- glibc 审计构建（全套告警 flags）`: --clean-first` 全量重编 0 error；16 组行为脚本全绿；GC 压力 `GC_STRESS_OK`。
- Android arm64 静态/Bionic 双二进制 `--clean-first` 重编成功，strip 后部署（static md5 `ccb5faf5…`、bionic `817d96d2…`）。
- Nodecat 端到端（新二进制 + 修复 bundle）：启动 `migu catalog ok`；`/api/jinpai` 8080B、`/api/huajuan` 11939B、`/api/muou` 5681B；正常 SIGTERM 退出无崩溃。

## 交付

- C 层源码 2 文件：`hybrid-gc.inc`（GC 幂等摘链）、`node_crypto_sign.c`（引用计数对称）。
- 双二进制已部署到 `dist/android-arm64/` 与 `/sdcard/jsrt-dist/`（新 Build ID `88347cdd…`）。
- 未改任何 JS 项目文件（Nodecat bundle 的 loopback 补丁是上一轮的用户数据侧交付，本轮未动）。
