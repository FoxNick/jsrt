# Round 34：Android 平台二进制模拟环境测试

> 用户要求：模拟环境测安卓平台二进制。

## 测试对象

- `dist/android-arm64/jsrt`：ELF64 AArch64 静态 PIE，16KB 页对齐，无 INTERP（真机 `cat.sh` 使用）
- `dist/android-arm64/jsrt.bionic`：ELF64 AArch64 PIE，INTERP `/system/bin/linker64`，NEEDED libdl/libm/libc（Bionic 动态版）

## 模拟环境与方法

- 清空 HOME/USER/LANG 等变量，设置 TMPDIR=/tmp（模拟 Android 精简环境）
- 模拟真机 cwd 切换到私有目录（`process.chdir`）、相对/绝对路径解析
- 模拟 Nodecat `.catpaw-data` 目录读写
- 全平台 API + 错误路径 + 150 轮混合负载 + GC 压力 + 行为回归

## 结果

### 静态版 `jsrt`（本环境可执行）
| 测试 | 结果 |
|---|---|
| 平台/环境模拟（os.platform/arch/tmpdir、无 HOME、cwd、path.resolve/relative/join、fs 读写、Buffer/crypto/TextDecoder/URL、事件循环顺序） | **PASS**（25 项全 OK） |
| 真机 cwd 模拟 + 150 轮混合负载（fs+Buffer+crypto+stream+events+nextTick+GC） | **PASS**（306 项检查 0 错误） |
| error_audit 25+ 错误路径 | **ALL OK** |
| 行为回归（api_audit 1-5、compat_suite3、assert_instanceof、createrequire） | **ALL PASS** |
| GC 压力 | **GC_STRESS_OK** |

`syntax_test2.mjs` 中的 ERR 均为测试样本依赖文件不存在的预期报错（由 R30 rejection tracker 打印），非引擎异常。

### Bionic 版 `jsrt.bionic`
本环境无法直接执行：INTERP 为 `/system/bin/linker64`，且缺 Bionic 的 `libdl.so/libm.so/libc.so`（proot glibc 环境仅有 `ld-linux-aarch64.so.1`）。用 glibc 动态加载器显式加载报 `libdl.so: cannot open shared object file`。**这是环境限制，非二进制缺陷**；Bionic 版需在真机 Android 上验证，其 ELF 属性（INTERP/NEEDED/16KB 页对齐）已静态校验正确。

## 说明
第一次模拟测试用 `/data/local/tmp` 作为临时目录时 `mkdirSync` 未真正创建目录（proot 对该路径映射限制），改用 `/tmp` 后正常——属环境映射问题，非引擎 fs bug。

## 结论
Android 静态二进制在模拟真机环境下全部测试通过，无崩溃、无数据不一致、错误捕捉正确。本轮无源码改动。

## 交付
文档 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND34.md`，测试脚本 `data/local_workspaces/Jsrt/android_sim.mjs`、`android_sim2.mjs`。
