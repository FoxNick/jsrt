# Android arm64 用 turbo.13 新代码重编译（2026-12-13）

## 背景

此前 Android arm64 一直沿用 turbo11 bionic 库，原因是上游 ANDROID_ARM64 codegen 生成的 `quickjs-linux-numeric.h` 有 `old_local` 未声明错误，无法用新代码编译。本次定位并修复根因，成功用 turbo.13 源码编出纯 bionic 引擎库与 jsrt。

## 根因

- 上游 codegen 在 `bigint_done:` goto 标签后直接跟变量声明 `JSValue old_local=*pv;`——gcc 容忍，但 clang（Android NDK / macOS）报 `expected expression`。
- 上游**只对 macOS 路径**做了修复（`vm/tools/arm64/macos/adapt_c.py` 里 `bigint_done:` → `bigint_done:;`），Android/ELF 通用路径（`vm/tools/common/elf/numeric_c.py`）没做。
- 之前误用 `ANDROID_ARM64` 后端（走有缺陷的路径）；正确路径是 `LINUX_AARCH64` 后端 + 专门的 `android-aarch64-clang.cmake` toolchain（NDK clang 报 bionic，AAPCS64 ABI 与 glibc 一致）。

## 修复（2 文件）

1. `vm/tools/common/elf/numeric_c.py`：写出 numeric.h 前对 `local` 做 `bigint_done:\n` → `bigint_done:;\n` 替换（与上游 macOS 修复一致，gcc 也兼容空语句）。
2. `vm/src/arm64/linux/abi/numeric-workers.json`：同步更新 `source_owners` 中 `numeric_c.py` 的 SHA256（codegen 完整性契约要求）。

## 构建配置（正确路径）

- toolchain: `vm/cmake/arm64/toolchains/android-aarch64-clang.cmake`（本地定制，NDK r26c）
- 后端: `LINUX_AARCH64`，生成器 Ninja（后端要求），`QJS_BUILD_LIBC=ON`
- 编译器: `aarch64-linux-android24-clang`（clang 17.0.2）
- 源码: 当前 turbo.13 对齐版本

## 产物验证

### 引擎库 `/tmp/turbo13-android-arm64/libqjs.a`
- 架构: ELF 64-bit ARM aarch64
- glibc 专有符号: **0**（纯 bionic）
- T 符号: **684**（旧 turbo11 库 664，+20 为 turbo.12/13 新增 API）
- turbo API 符号完整（`QJS_GetTurboInfo` / `QJS_GetDateValue` / `QJS_NewArrayBufferAlias` / `js_property_ic_context_free` 等）

### jsrt `/workspace/jsrt-multiprod-delivery/bin/jsrt-android-arm64`（6.7MB）
- PIE + `/system/bin/linker64`，NEEDED 仅 libdl/libm/libc（bionic 标准）
- PT_TLS 对齐 0x40（Android 16KB 页兼容）
- turbo API 符号完整，0 glibc 专有符号
- SHA256 校验通过

## 意义

Android arm64 从 turbo11 升级到 **turbo.13+g20261213**，与 Linux/Windows 平台引擎版本对齐。上游 turbo.12/13 的所有性能与修复（cold-root bypass、GC、IC 回收、QJT 审计修复等）现覆盖 Android 平台。

> 注：沙箱无 Android 设备/模拟器，无法直接运行验证；已完成链接/符号/属性静态验证（与之前 turbo11 库同样的验证强度）。
