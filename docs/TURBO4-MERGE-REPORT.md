# quickjs-turbo turbo.4 合并报告（2026-12-20）

## 概述

将上游官方仓库 `rowanellis-113/quickjs-turbo` 的最新代码（`v0.18.0-turbo.4` 之后 4 个提交，
`main` = `829fa55`）合并进 `deps/quickjs-turbo/source`（上次基线为 `v0.18.0-turbo.4`
发布提交 `cb6c692` / 上游 `8081d4c`）。本地全部定制保留，两个平台的引擎静态库与 jsrt
二进制重编通过。

> 说明：仓库历史中 `README-TURBO.md` 记录的“FoxNick/quickjs-turbo”是本仓库的镜像/派生，
> 真正的上游官方仓库是 `rowanellis-113/quickjs-turbo`，本次以官方仓库为准。

## 上游合入的提交（`cb6c692`..`main`，4 个）

| 提交 | 内容 |
|---|---|
| `fba9f49` | perf(gc): 复用 release 循环，批量释放闭包 |
| `9eee12b` | fix(qbc,cmake): 校验 lazy regexp 常量，遵循 overlay-off 默认值 |
| `45a786b` | feat(qbc): 加载 ES module 的 QBC v3，延迟可选属性 |
| `829fa55` | fix(api): 支持 lazy global 写入，复用原生属性辅助函数 |

净代码变化集中在 `vm/src/common/property/lazy-init.{h,inc}`、`vm/src/common/wire/lazy-qbc.inc`、
`vm/src/common/call/define-method.inc`、`vm/src/common/internal/turbo-config.c`、
`vm/quickjs-turbo.h`（新增 `QJS_DefineLazyGlobal`、`QJS_WRITE_OBJ_LAZY_MODULE`、
`QJS_READ_OBJ_LAZY_METHODS`），以及新增 `vm/tests/common/test_turbo_api.c`。

## 合并方法

三方合并（临时 git 仓库）：base=`8081d4c`（上游 turbo.4 发布态）、ours=本地 vendored source、
theirs=上游 `main`（`829fa55`）。

- 冲突 2 处，均在 benchmark 数据文件，**取上游版本**（`perf-site/data/benchmarks.json`、
  `perf-site/data/realworld-npm100.json`）：本地版本停留在 turbo.12 口径，
  上游已更新到 turbo.4 口径，数据文件无本地语义改动，取新更准确。
- 引擎源码、CMake、工具链脚本全部自动合并，无冲突。
- **排除 benchmark 数据噪音**：上游 `turbo.4` 目录内 50 万行级原始 JSON 未纳入 vendored 树
  （保留 `.md` 报告与摘要），避免 vendored source 膨胀；`turbo.13` 目录按历史做法不纳入。

## 本地定制保留核验

| 定制项 | 状态 |
|---|---|
| `JS_GetDataViewBuffer`（`quickjs.c` / `quickjs.h`） | ✓ 保留 |
| `JS_FreeValue` NULL payload 防御（设备端 si_addr=-4 崩溃修复） | ✓ 保留 |
| `JS_IsArrayBuffer` 覆盖 `JS_CLASS_SHARED_ARRAY_BUFFER` | ✓ 保留 |
| ABI SHA 契约（`wire.c`、各 `*.json`、`backport-core.py`） | ✓ 保留且自洽（340 项校验 0 不匹配） |
| Android 后端（`android-aarch64-clang.cmake`、`ANDROID-AARCH64.md`、`product-android.sh`） | ✓ 保留 |
| clang/NDK `_Atomic` 兼容（`c_owners.py`、`numeric_c.py` 的 `bigint_done:;`） | ✓ 保留 |
| string-key 对齐上游（无汇编 fast path 注入） | ✓ 保持 |

## 引擎库重编

| 后端 | 工具链 | T 符号 | 结果 |
|---|---|---|---|
| LINUX_AARCH64 (glibc) | gcc-13 (aarch64) | 684 → 707 | ✅ |
| LINUX_X86_64 (glibc) | gcc-13 交叉编译 | 758 | ✅ |
| LINUX_AARCH64 (Android bionic) | NDK r28c clang 17 | 707 | ✅ 仅编译/符号验证，无设备 |

`interpreter-backend.json` 三处均为 `effective` = 请求后端，无 fallback。

## jsrt 二进制验证

- Linux aarch64（glibc 静态）：✅ 链接通过，冒烟 `hello 2 / [2,4,6] / function function function object`
- Linux x86_64（交叉编译，box64 运行）：✅ 同样冒烟输出
- 与旧引擎库（`HEAD` 版本 `libqjs.a`）对比：27 项语义用例输出**逐字节一致**；
  `drpy_test/gc_stress.mjs`（2 万轮 × 50 对象 GC 压力）新旧输出一致。
- `drpy_test/t1.mjs` / `t2.mjs` 新旧引擎报错一致（与引擎无关的既有问题，未回归）。

## 未覆盖

- Windows x64 / ARM64 引擎库未重编（当前环境无 MSVC/MinGW 交叉链），仍是 turbo.4 基线产物。
- Android arm64 未做设备运行验证（沙箱无设备/模拟器），仅完成编译与符号静态验证。
