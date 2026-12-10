# quickjs-turbo 引擎更新：turbo.7 → turbo.11 合并记录

日期：2026-12-10
目标分支：`jsrt-turbo-arm64`

## 1. 合并范围

| 项 | 值 |
|---|---|
| 上游仓库 | https://github.com/FoxNick/quickjs-turbo |
| 合并前基线 | turbo.7（`4e5f222`，本地 source/ 快照） |
| 合并后基线 | turbo.11（`f8a5c0e`，2026-12-10） |
| 上游提交数 | 193（turbo.7→turbo.11） |

## 2. 本地定制（必须保留）

本地 `source/` 在 turbo.7 基础上叠加了 **string-key 动态键快速路径**（`o[k]` 当 k 为字符串时的原生快速查找，通过 `QJS_AARCH64_OBJ_STRING_KEY_FAST` / `QJS_DISABLE_OBJ_STRING_KEY_FAST` 开关控制），散布在 8 个 codegen 工具/构建文件中。上游 turbo.11 也独立引入了 string-key 优化（PR #9），因此采用**三方合并**而非整体覆盖：

- 以纯净 turbo.7（`4e5f222`）为 base，本地 source/ 为 ours，turbo.11 为 theirs。
- 524 个文件仅上游改动 → 直接取 turbo.11。
- 295 个文件上游新增 → 直接引入。
- 81 个文件上游删除（旧 `.txt` 架构文档）→ 移除。
- 7 个文件三方都改（codegen 工具）→ `git merge-file` 三方合并；5 处冲突均为 clang-format 风格差异（单双引号/换行），语义一致，取上游格式。
- 1 个本地独有文件（Android toolchain）→ 保留。

合并后所有 Python codegen 工具通过 `py_compile`，string-key 定制在 5 个文件中确认保留。

## 3. 引擎核心变更（turbo.7→turbo.11）

顶层 `quickjs.c/h`、`libregexp.c`、`libunicode.c` **字节未变**；所有引擎改进位于 `vm/`：

- **regexp**：短区间 range 循环保持内联 + bitmap 懒扫描（`perf(regexp)`）；Unicode bitmap 按 word 填充（Apple ARM64）。
- **Property IC / hybrid GC**：`property-ic.h`、`hybrid-gc.h`、`turbo-config` 等持续优化。
- **wire**：`JS_ReadFunctionBytecode` / `JS_ReadModule` opcode 与长度边界校验、OOM 发布顺序修复。
- **CDP / debugger**：profiler 边界、wire 符号解码加固。
- **新增 API**（`quickjs-turbo.h`）：`QJS_GetDateValue`、`QJS_NewArrayBufferAlias`、`JS_IsHardUnwindActive`、`QJS_GetTurboInfo` 的 `struct_size` 语义、3 个新后端枚举（MACOS_ARM64 / ANDROID_ARM64 / WASM32_TURBO）。
- **稳定性**：3 阶段生产稳定性测试套件、OOM/fuzz 测试用例。

## 4. 预编译静态库重编

用合并后的 `source/vm/` CMake 工程重新生成，均带 `QJS_BUILD_LIBC=ON`（与旧库符号 100% 对齐）：

| 库 | 构建后端 | 工具链 | 大小 |
|---|---|---|---|
| `lib/x86_64/libqjs.a` | LINUX_X86_64 原生汇编 VM | gcc 13 | 3,557,220 B |
| `lib/arm64/libqjs.a` | LINUX_AARCH64 原生汇编 VM | aarch64-linux-gnu-gcc 13 | 3,273,602 B |

说明：`README-TURBO.md` 旧文称 arm64 库为 PORTABLE(C) 后端，但符号证据（旧库含 22 个 `js_frame_aarch64_*`，与 LINUX_AARCH64 后端 97% 符号重合，与 PORTABLE 仅 53% 重合）表明旧库实为 Linux AArch64 原生后端，故按原生后端重编。

验证：
- 旧库 723 个全局符号在新 arm64 库中**全部保留**（丢失 0），新库额外导出 39 个 turbo.11 新符号。
- turbo.11 新增 API（`QJS_GetDateValue` / `QJS_NewArrayBufferAlias` / `JS_IsHardUnwindActive` 等）均已导出。
- x86_64 顶层 jsrt 完整 CMake 链接通过（11.8MB 可执行文件）。

注：ANDROID_ARM64 原生后端在 NDK clang 下会因上游 codegen 生成「标签后紧跟声明」的 C 语法（`bigint_done: JSValue old_local=...`）而编译失败，该问题为上游 turbo.11 自身问题且 codgen 脚本受 sha pin 保护不可本地修改；Android 侧沿用既有的 LINUX_AARCH64 原生库（AAPCS64，bionic/glibc 通用），与旧库做法一致。

## 5. 验证结果

| 项 | 结果 |
|---|---|
| codegen 工具 py_compile | 全部通过 |
| x86_64 库 turbo.11 新 API 导出 | 全部 ✓ |
| x86_64 顶层 jsrt 完整链接 | 通过 |
| 功能冒烟（string-key 属性访问 / RegExp / Array.from） | 正确 |
| 性能对比（属性+正则密集负载，同主程序，各 3 轮） | 两版互有高低（turbo.7 ≈716ms / turbo.11 ≈673~774ms），单次微基准波动大，不作确定性收益结论；合并价值主要在于 bug 修复与新 API |

## 6. 兼容性

- `include/quickjs.h`（ABI 主头）turbo.7 与 turbo.11 **字节一致**。
- `include/quickjs-turbo.h` 更新到 turbo.11（仅追加枚举值与函数声明，向后兼容）。
- 本地 string-key 定制、五平台适配、API 兼容层均未改动。
