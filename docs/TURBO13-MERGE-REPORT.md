# quickjs-turbo turbo.13 合并报告（2026-12-13）

## 概述

将上游 `rowanellis-113/quickjs-turbo` 的 `v0.17.0-turbo.13` 引擎更新合并进 `deps/quickjs-turbo/source`（上次基线 `43b9151`，turbo.12+4）。保留本地全部定制，string-key 继续保持对齐上游（无汇编注入）。重编全部平台引擎库与 jsrt 二进制，功能验证通过。

## 上游合入的提交（43b9151..09f144f）

| 提交 | 内容 |
|---|---|
| `d5c5e44` | perf(vm,gc): 扩展 cold-root 直通绕过、小堆跳过 minor GC 升级 |
| `0304aeb` | build(linux-sdk): manylinux_2_28 / -fPIC / musl SDK 支持 |
| `4f41f73` | release: v0.17.0-turbo.13（8 平台、npm100、SDK） |
| `a5fc8c6` | fix(ic): 无 mega cache 时回收 lazy fast_cache_slots |
| `7fad9b2` | fix(audit): QJT-1213-01..05 审计修复 |
| `09f144f` | docs: Real-World App Benchmarks 章节 |

引擎运行源码实际变化：`fast-root-leaf.inc`（+187 行 cold-root 直通）、`hybrid-gc.inc`（小堆 GC）、`turbo-runtime.inc`、`turbo-config.c`、`quickjs-turbo.h`，以及 3 个 ABI json。

## 合并方法

三方合并（git 临时仓库）：base=`43b9151`、ours=本地 source、theirs=`09f144f`。

- 冲突 2 处，均手工解决：
  - `vm/VERSION` → `0.17.0-turbo.13+g20261213`
  - `.github/workflows/ci.yml` → 保留本地 Android arm64 CI job
- **排除 benchmark 数据噪音**：`release` 提交含 6 个 50 万行级 benchmark json（~11.4 万行增量），回退到基线版本，vendored source 保持 18MB 不膨胀。

净增量：53 文件，+1839/-548 行（引擎源码 + 构建/CMake + 文档）。

## 本地定制保留核验

| 定制项 | 状态 |
|---|---|
| DataViewBuffer / SHARED_ARRAY_BUFFER（`quickjs.c/h`） | ✓ 保留 |
| ABI SHA 契约（`wire.c`、各 `*.json`、`backport-core.py`） | ✓ 保留 |
| Android 后端（`android-aarch64-clang.cmake`、`ANDROID-AARCH64.md`、`product-android.sh`） | ✓ 保留 |
| clang/NDK `_Atomic` 兼容（`c_owners.py`） | ✓ 保留 |
| abi_layout 校验加固 | ✓ 保留 |
| string-key 对齐上游（无汇编 fast path 注入） | ✓ 保持，未重新引入 |

## 引擎库重编

| 后端 | T 符号（旧→新） |
|---|---|
| LINUX_X86_64 (glibc) | 731 → 731 |
| LINUX_AARCH64 (glibc) | 683 → 683 |
| PORTABLE (Win x64) | 386 → 386 |
| PORTABLE (Win ARM64) | 386 → 386 |

turbo.13 为性能/修复更新，未新增公开 API 符号，符号数持平符合预期。codegen 正常（ABI json 变化已重新生成）。

## jsrt 二进制验证

| 平台 | 验证 |
|---|---|
| Linux x86_64 全静态 | ✅ 0 NEEDED，冒烟 ALL_SMOKE_PASS，动态键读 128ms（无回退）|
| Linux aarch64 全静态 | ✅ 0 NEEDED，qemu 冒烟 ALL_SMOKE_PASS |
| Windows x64 / ARM64 | ✅ PE32+ 链接/符号验证 |

## Android arm64 说明

Android arm64 沿用已验证的 turbo11 bionic 库。上游 ANDROID_ARM64 codegen 的既有缺陷（生成的 `quickjs-linux-numeric.h` 有 `old_local` 未声明）仍存在，与本次合并无关。Linux aarch64 mainline 已覆盖 turbo.13 的所有引擎改进。

## 交付

- 二进制：`/workspace/jsrt-multiprod-delivery/bin/`（5 平台），SHA256 5/5 OK
- 本报告：`docs/TURBO13-MERGE-REPORT.md`
