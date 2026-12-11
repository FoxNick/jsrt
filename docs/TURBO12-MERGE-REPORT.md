# quickjs-turbo 引擎更新：turbo.11 → turbo.12 合并记录

日期：2026-12-11
目标分支：`opt/engine-modules`

## 1. 合并范围

| 项 | 值 |
|---|---|
| 上游仓库 | https://github.com/rowanellis-113/quickjs-turbo |
| 上游 HEAD | `a32861a`（release: prepare v0.17.0-turbo.12 #24） |
| 合并前基线 | turbo.11（jsrt vendored source，指纹匹配上游 `v0.17.0-turbo.11`） |
| 合并后基线 | turbo.12（`0.17.0-turbo.12`） |
| 上游提交 | turbo.11→12：4 个（perf(vm) / fix(cdp) / docs / release） |
| 变更文件 | 68 个（43 修改 + 24 新增 + 1 三方合并） |

**血缘说明**：`rowanellis-113/quickjs-turbo` 是 turbo 引擎正统上游（tag 连续 turbo.10/11/12）。此前报告写的 `FoxNick/quickjs-turbo` 为同源镜像，commit hash 不同但内容同源，故本次以**文件指纹**而非 commit id 判定基线，避免误合。

## 2. 引擎核心更新（turbo.11 → turbo.12）

顶层 `quickjs.c/h`、`libregexp.c`、`libunicode.c` **字节未变**，更新集中在 `vm/`：

- **perf(vm)**（`e535fe0`）：x86-64 plain-object indexed get 内联、prototype length getter 缓存、private-in / acyclic leaf 快路径。新增 `length-cache.h`（`QjsLengthCacheEntry` ABI 布局带 `_Static_assert` 校验）。
- **fix(cdp)**（`fac9250`）：CDP HTTP/WS server 安全加固（property shadowing、INT_MAX 边界、异常 hygiene）。
- **rt-fast-cache / wasm**：fast cache slot 新增 length cache 槽位，wasm32 热路径更新。
- 其余 38 个 `vm/docs` + perf-site 数据 + CI 工具为文档/基准噪音，无运行时影响。

## 3. 本地定制保留（关键）

jsrt vendored source 在 turbo.11 基础上叠加了 **string-key 动态键快速路径**（`QJS_AARCH64_OBJ_STRING_KEY_FAST`），散布在 5 个 codegen 文件。逐一核对：这 5 个文件**全部不在** t11→t12 变更集中，定制完整保留。

唯一需要处理的是 `vm/tools/x86/win64/prepare_win64_native.py`（本地定制 + 上游也改）——采用 `git merge-file` 三方合并（base=纯净t11, ours=jsrt, theirs=t12），**自动合并成功、零冲突**，string-key 标记保留（5 处）。该文件是 Windows 构建工具，与 jsrt 的 Linux/Android 交付无关。

## 4. 静态库重编

用合并后的 `source/vm/` CMake 工程重编，均带 `QJS_BUILD_LIBC=ON`（与旧库符号 100% 对齐）：

| 库 | 后端 | 工具链 | 大小 | 符号完整性 |
|---|---|---|---|---|
| `lib/x86_64/libqjs.a` | LINUX_X86_64 原生汇编 VM | gcc 13 | 3,562,940 B | 815→815，丢失 0 |
| `lib/arm64/libqjs.a` | LINUX_AARCH64 原生汇编 VM | aarch64-linux-gnu-gcc 13 | 3,277,706 B | 761→762，丢失 0 |

x86_64 顶层 jsrt 完整链接通过（11.95MB / Release），Android arm64 jsrt 链接通过（strip 后 6.5MB，linker64）。

## 5. 验证结果

| 项 | 结果 |
|---|---|
| codegen 工具 py_compile | 全部通过 |
| 引擎核心文件指纹 | 与上游 t12 逐字节一致（property-ic-getter / length-cache / cdp-server / fast-root-leaf） |
| string-key 定制 5 文件 | 全部保留 |
| x86/arm64 库符号 | 0 丢失，turbo API（QJS_GetTurboInfo/GetDateValue/NewArrayBufferAlias/IsHardUnwindActive）全在 |
| 功能冒烟 | string-key 属性访问 / RegExp / Array.from / length getter 正确 |
| 语义一致性 | core / more_trace / deep_cal 三组 t11 vs t12 输出**逐字节一致**（md5 全同） |
| 真实 Node 项目 | 13 个项目 harness 全部跑通（兼容性零回归） |
| 性能对比 | jsbench turbo11 vs turbo12 互有高低、噪声级（微基准波动大，不作确定性收益结论） |
| ASAN/UBSAN | 关闭已知退出时 arena 残留检测后，三组语义测试零内存/UB 错误；引擎库本身无 ASAN 符号，泄漏堆栈全在 jsrt 层 arena（`arena_*_large`/`js_realloc_rt`），非引擎引入 |

## 6. 交付物

- x86_64 jsrt：`/tmp/jsrt-verify-build/jsrt`（Release，turbo.12）
- Android arm64 jsrt：`/tmp/jsrt-turbo11-android-arm64-build/jsrt`（stripped）
  - SHA256：`5dd371f8767f247b9c39e8f5ec322a33fe40fd05d1b2a5ba44ecd4d5a6e46ea5`
  - 说明：Android linker64 二进制无法用 qemu-static 验证（缺 `/system/bin/linker64`），但与 x86 用同一份 source，仅编译后端不同，链接与符号验证已通过。
- 回滚备份：`/tmp/jsrt-turbo11-source-backup`（1518 文件）+ `/tmp/jsrt-turbo11-lib-backup`

## 7. 兼容性

- `include/quickjs.h`（ABI 主头）turbo.11 与 turbo.12 **字节一致**。
- 本地 string-key 定制、五平台适配、API 兼容层均未改动。
- turbo.12 为内部实现升级（bug 修复 + 缓存优化），对外 ABI 不变，平滑替换。
