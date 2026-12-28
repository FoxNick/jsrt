# 构建工具链契约（已冻结）

本文件记录 jsrt 五个平台的**已验证**编译配置。`.github/workflows/ci.yml` 与
`scripts/build-platforms.sh` 必须与本文件保持一致。

## 铁律补充（不得随意乱改编译脚本）

1. **已验证的编译脚本视为冻结**：`CMakeLists.txt`、`scripts/*.cmake`、
   `scripts/build-platforms.sh`、`.github/workflows/ci.yml`，以及
   `deps/quickjs-turbo/source/vm/**/CMakeLists.txt` 与 `cmake/**` 下的平台
   配置，没有**可复现的失败**不得修改。
2. **改前必须先复现**：给出实际失败日志（哪个平台、哪个文件、哪条错误），
   说明为什么现有配置无法通过。没复现的「看起来不对」不算理由。
3. **改后必须重跑**：本地至少跑该平台的 configure + build；涉及多平台时
   推送到 GitHub 由 `.github/workflows/ci.yml` 五平台全绿才算完成。
4. **禁止为了让构建通过而删除检查**：不得注释掉 `grep` 断言、不得跳过
   smoke/回归、不得把 `-DCMAKE_BUILD_TYPE=Release` 改成 Debug、不得去掉
   `-DJSRT_ENGINE_FROM_SOURCE=ON` 这类语义开关。
5. **新增平台/变体**需先在本文件登记（平台、工具链、configure 参数、
   验证方式），再写脚本。

## 五平台配置（CI 实测通过，run 52241449221 / commit f6248b8）

| 平台 | runner | 工具链 | 关键 configure 参数 | 引擎 |
|---|---|---|---|---|
| Linux x86_64 | ubuntu-24.04 | 系统 GCC 13 | `-DCMAKE_BUILD_TYPE=Release` | 预编译 `lib/x86_64/libqjs.a` |
| Linux arm64 | ubuntu-24.04-arm | 系统 GCC 13 | `-DCMAKE_BUILD_TYPE=Release` | 预编译 `lib/arm64/libqjs.a` |
| Android arm64 | ubuntu-24.04 | NDK 26.3.11579264 | `-DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 -DJSRT_ENGINE_FROM_SOURCE=ON -DBORINGSSL_ROOT=...` | 源码构建（ANDROID_ARM64 后端） |
| Android x86_64 | ubuntu-24.04 | NDK 26.3.11579264 | 同上，另加 `-DANDROID_ABI=x86_64 -DJSRT_FREE_GUARD=OFF` | 源码构建（PORTABLE 后端） |
| Windows x86_64 | windows-latest | MSYS2 UCRT64 MinGW GCC | `-DCMAKE_BUILD_TYPE=Release -DJSRT_ENGINE_FROM_SOURCE=ON` | 源码构建（WIN_X86_64 后端） |

### 为什么这样配

- **Android / Windows 必须 `JSRT_ENGINE_FROM_SOURCE=ON`**：仓库内置的
  `deps/quickjs-turbo/lib/{x86_64,arm64}/libqjs.a` 是 Linux glibc 的 ELF
  归档，Windows COFF 和 Android Bionic 链接不上；Android x86_64 也没有对应
  的预编译库。
- **`QJS_ASYNC_LOCAL_STORAGE` 默认 OFF，构建脚本必须显式 ON**：jsrt 的
  ALS 模块调用 `JS_GetAsyncLocalSnapshot` / `JS_SwapAsyncLocalSnapshot`，
  引擎 CMake 里该选项默认是 OFF。
- **Win64 原生后端的 backport 参数要单独加**：`NativeWin64.cmake` 自己组
  `backport-core.py` 参数列表，与公共 `Backports.cmake` 不同，缺
  `--async-local-storage` 时 Win64 会生成没有 ALS 符号的 core。
- **`-DJSRT_FREE_GUARD=OFF` 仅 Android x86_64**：x86_64 Bionic 无真实 TLS，
  `free_guard` 的返回地址捕获会崩。
- **Linux 不需要源码构建**：预编译库已包含 ALS 符号，且与目标架构匹配。

## 修改流程（按顺序）

1. 先读 `.github/workflows/ci.yml` 和 `scripts/build-platforms.sh`，确认当前配置。
2. 复现失败：记录平台、文件、错误原文。
3. 最小改动，并在提交信息里写明「复现命令 + 原因 + 修复点」。
4. 本地跑受影响平台；然后推送到 GitHub 让五平台 CI 全绿。
5. 同步更新本文件与脚本注释。

## 分支与主线（同步铁律）

1. **唯一主线是 `jsrt-turbo-arm64`**（截至 2026-12-28，最新代码在此；由 `opt/engine-modules` 覆盖而来）。
2. 每次优化/修改验证后，必须把改动**同步合并提交到主线**，不得留在
   临时分支或本地工作树里。
3. **不得新建一次性分支**；确需试验，验证后立即合回并删除，保证
   「唯一最终代码」只有一处。
4. 提交前确认 `git branch --show-current` 是主线；推送后用
   `git ls-remote` 与本地 `git log` 对照，确认远端一致。
5. 分支现状与合并建议见 `docs/BRANCH-AUDIT.md`。

## Android 真机测试铁律（2026-12-28 实测固化）

在 Android 设备上验证 jsrt Bionic 二进制时，**必须**按此方法：

1. **终端选择**：默认终端是 proot（Ubuntu 24.04，`rootfs_10a003a1c1fb4bc5873ecf110f8fb4a1`），
   它看不到真机 `/system/bin/linker64`，**不能执行 Bionic 二进制**。
   必须用 `super_admin:list_terminals` 获取真机 shell：
   - `builtin_1` — "Android system shell terminal"（`terminalType: shell`）
   - 调用 `super_admin:terminal` 时指定 `"profileId": "builtin_1"`
   身份：`uid=12554(u0_a2554)`，SELinux `u:r:untrusted_app:s0:...`。

2. **为什么不能直接执行**：
   - `/sdcard/...`：FUSE noexec，`Permission denied`
   - `/data/user/0/app.operit/files/...`（app 私有目录）：SELinux `app_data_file`
     禁止 `untrusted_app` exec，`Permission denied`
   - `/data/local/tmp`：普通 app 不可写

3. **唯一可行方法：用系统可信 linker64 加载 ET_DYN Bionic 二进制**：
   ```sh
   D=/data/user/0/app.operit/files/android-runtime/arm64-v8a
   L=/apex/com.android.runtime/bin/linker64
   cp /sdcard/.../jsrt $D/jsrt-test2/jsrt
   chmod 755 $D/jsrt-test2/jsrt
   $L $D/jsrt-test2/jsrt version      # → jsrt v0.1.0
   $L $D/jsrt-test2/jsrt <script.js>  # 运行脚本
   ```

4. **测试脚本约定**：
   - 测试临时目录不要用 `/tmp`（真机无此目录），用 `$D/jsrt-test2/`
   - `process.cwd()` 返回规范路径 `/data/data/...`（与 Node/getcwd 一致），
     断言 cwd 时必须用规范路径
   - proot 的 `/sdcard` 与真机 shell 的 `/sdcard` 可能是不同挂载视图；
     必要时在真机 shell 内直接 `cp`

5. **一键测试入口**：`$D/jsrt-test2/run.sh`（在 `builtin_1` 终端执行）。

## Node 测试套件执行铁律（2026-12-28 固化）

`test/node` 下共有 180 个用例，统一入口是仓库脚本 `scripts/run-node-tests.sh`：

```sh
# 可直接运行的平台（Linux / Windows MSYS2）
bash scripts/run-node-tests.sh ./build/jsrt        # Windows 用 ./build/jsrt.exe
# Android 真机（builtin_1 终端，linker64 前缀）
bash scripts/run-node-tests.sh ./jsrt /apex/com.android.runtime/bin/linker64
```

硬性约定：

1. **禁止用 GitHub Actions 的 `run:` 内联循环跑测试**。Actions 以 `bash -e` 执行，
   第一个失败用例就会中止整步，日志里只会出现 `Process completed with exit code N`，
   看不到任何 `FAIL(...)` 行。必须通过 `scripts/run-node-tests.sh` 运行（内部
   `set -u` 且逐用例捕获退出码，失败不中断）。
2. **Android 二进制不得在 Ubuntu runner 上执行**：Bionic 动态链接（interpreter
   `/system/bin/linker64`）在 Linux 上无法运行。workflow 的 Android job 只负责
   构建 + 上传产物，测试在真机 `builtin_1` 终端按上节方法执行。
3. 逐用例超时用后台 watchdog `kill -9`（Android `/system/bin/timeout` 杀不掉
   linker64 子进程，会导致整个套件卡死）。
4. 需要特殊参数的用例由脚本内置：`test_compact_node_disabled.js` 加
   `--no-compact-node`，`test_compact_node_esm.mjs` 加 `--compact-node`。
5. 脚本退出码：存在硬失败返回 1；仅超时默认返回 0（设 `JSRT_STRICT_TIMEOUTS=1`
   则超时也判失败）。


## 禁止事项

- 禁止为了让构建通过而改 `deps/quickjs-turbo/` 的上游 `quickjs.c` 哈希锁定文件。
- 禁止把预编译库当「万能」用到 Windows/Android。
- 禁止删除或弱化 `Verify ELF` / smoke / bench 断言步骤。
- 禁止在没跑过 CI 的情况下声称「五平台通过」。
