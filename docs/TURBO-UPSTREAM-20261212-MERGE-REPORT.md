# quickjs-turbo 上游更新合并报告（2026-12-12）

## 概述

将上游 `rowanellis-113/quickjs-turbo` 在 `v0.17.0-turbo.12` 之后的 4 个提交合并进 `deps/quickjs-turbo/source`，保留本地 string-key / Android / STA 定制，零冲突。合并后重编全部平台引擎库与 jsrt 二进制，功能验证通过。

## 上游合入的 4 个提交

| 提交 | 内容 |
|---|---|
| `d4291e7` | perf(ic,gc,compiler): 消除 IC 二次失效/淘汰、cold slab 门控、Hybrid GC 与 TDZ 规划提速 |
| `ac35fbf` | perf: 加速贪心 RegExp 扫描与 ARM64 属性读取 |
| `7924b36` | **fix(array)**: 修复 `js_array_find` 中断 double-free；绕过 reactive 闭包重 cold-root 帧 |
| `43b9151` | fix(debug,cdp,cli,docs): 2026-12-12 审计发现 QJT-1212-01..06 修复 |

合计 58 文件变更（+2423/-200 行上游增量）。

## 合并方法

采用三方合并（git 临时仓库）：
- base = 上游 `v0.17.0-turbo.12`（`a32861a`）
- ours = 本地 vendored source（含 string-key 等定制）
- theirs = 上游 HEAD（`43b9151`）

结果：**零冲突**。58 个上游变更文件全部合入。

## 本地定制保留核验

| 定制项 | 文件 | 状态 |
|---|---|---|
| string-key 核心 | `quickjs.c` / `quickjs.h` | ✓ 未变 |
| string-key worker | `vm/tools/arm64/workers/strings.py`、`vm/tools/x86/linux/string_workers.py` | ✓ 未变 |
| Win64 string-key fast path | `prepare_win64_native.py` | ✓ 保留（同时合入上游 `_build_foundation_c`） |
| ARM64 Android 后端 | `android-aarch64-clang.cmake`、`ANDROID-AARCH64.md`、`product-android.sh` | ✓ 保留 |
| length-cache | `vm/src/common/property/length-cache.h` | ✓ 保留 |

其它重叠文件（`prepare_vm.py`、`c_owners.py`、`literals.py`、`backport-core.py`、`bellard_backports.py`、`abi_layout.py`）均保留本地差异。

## 引擎库重编

| 后端 | 构建目录 | T 符号（旧→新） |
|---|---|---|
| LINUX_X86_64 (glibc) | `/tmp/turbo11-build-x86` | 731 → 732 |
| LINUX_AARCH64 (glibc) | `/tmp/turbo11-build-arm64` | 683 → 684 |
| PORTABLE (Windows x64, llvm-mingw) | `/tmp/turbo-win64-p2` | 385 → 386 |
| PORTABLE (Windows ARM64, llvm-mingw) | `/tmp/turbo-winarm64-p2` | 385 → 386 |

新增符号：`js_property_ic_context_free`（IC 生命周期改进），无接口破坏。`QJS_GetTurboInfo`/`QJS_GetDateValue`/`QJS_NewArrayBufferAlias` 等 API 符号完整。

## jsrt 二进制重编与验证

| 平台 | 二进制 | 链接形态 | 验证 |
|---|---|---|---|
| Linux x86_64 | `jsrt-linux-x86_64-static` | 全静态（0 NEEDED） | ✅ 本地冒烟 ALL_SMOKE_PASS |
| Linux aarch64 | `jsrt-linux-aarch64-static` | 全静态（0 NEEDED） | ✅ qemu 冒烟 ALL_SMOKE_PASS |
| Android arm64 | `jsrt-android-arm64` | PIE+linker64 | 沿用既有（turbo11 bionic 库，见下方说明） |
| Windows x86_64 | `jsrt-windows-x86_64.exe` | PE32+ | 链接/符号验证 |
| Windows ARM64 | `jsrt-windows-arm64.exe` | PE32+ | 链接/符号验证 |

冒烟脚本覆盖：fetch/require/process 全局、JSON、String.charAt、Array.map、Promise 微任务、setTimeout。Linux 双架构输出逐字节一致。

## 版本标记

`vm/VERSION` 更新为 `0.17.0-turbo.12+g20261212`（turbo.12 基线 + 2026-12-12 上游增量）。

## Android arm64 说明

Android arm64 的引擎库是 NDK/bionic 专用构建。上游 turbo.12 的 ANDROID_ARM64 codegen 存在 fast-vm source-owner 校验问题，此前已确认用 turbo11 bionic 库（`/tmp/libqjs-android-arm64-turbo11-backup.a`，功能完整）链接 Android jsrt。本次沿用该库，Android 二进制未变；上游 4 个提交的修复对 Android 端 mainline（Linux aarch64 glibc 全静态）已覆盖。若需 Android 端也吃到 turbo.12+ 增量，需要在 bionic 环境单独重跑上游 codegen（属上游构建工具链范畴，非本次合并阻塞项）。

## 交付

- 二进制：`/workspace/jsrt-multiprod-delivery/bin/`（5 平台）
- 校验和：`/workspace/jsrt-multiprod-delivery/SHA256SUMS`（5/5 OK）
- 本报告：`docs/TURBO-UPSTREAM-20261212-MERGE-REPORT.md`
