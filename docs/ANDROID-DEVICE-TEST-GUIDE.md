# jsrt 真机 Android 测试环境指南（跨会话复用）

> 适用：其他会话需要在真机 Android 上验证 jsrt 二进制时使用。
> 实测通过日期：2026-12-23（Round 35）。

## 1. 终端选择（关键）

默认终端是 **proot（Ubuntu 24.04 LTS，`rootfs_10a003a1c1fb4bc5873ecf110f8fb4a1`）**，看不到真机 `/system/bin/linker64`，**不能执行 Bionic 二进制**。

真机 Android shell 通过 `super_admin:list_terminals` 获取：
- `builtin_1` — "Android system shell terminal"（`terminalType: shell`）
- 调用 `super_admin:terminal` 时指定 `"profileId": "builtin_1"`

身份：`uid=12554(u0_a2554)`，SELinux `u:r:untrusted_app:s0:...`。

## 2. 为什么不能直接执行 & 解决方法

- `/sdcard/jsrt-dist/jsrt.bionic`：FUSE noexec，`can't execute: Permission denied`
- 复制到 app 私有目录（`/data/user/0/app.operit/files/android-runtime/arm64-v8a/`）后直接执行：SELinux `app_data_file` 禁止 `untrusted_app` exec，`Permission denied`
- `/data/local/tmp`：普通 app 不可写（`Permission denied`）

**可行方案**：用系统可信 linker64 加载 ET_DYN Bionic 二进制：
```sh
D=/data/user/0/app.operit/files/android-runtime/arm64-v8a
L=/apex/com.android.runtime/bin/linker64
cp /sdcard/jsrt-dist/jsrt.bionic $D/jsrt.bionic
chmod 755 $D/jsrt.bionic
$L --list $D/jsrt.bionic          # 确认 libdl/libm/libc 解析到 bionic
$L $D/jsrt.bionic --version       # → jsrt v0.1.0
```

静态版 `jsrt`（ET_EXEC）：linker64 拒绝（`unexpected e_type: 2`），且在当前 untrusted_app 目录被 SELinux 禁止直接 exec；真机 dorynode app 目录策略不同，用 `cat.sh` 可运行（此前已验证）。

## 3. 一键测试脚本（已实测 PASS）

在 `builtin_1` 终端执行：
```sh
sh /sdcard/jsrt-dist/run_device_tests.sh
```
默认跑 `device_env_test.mjs`（18 项：平台/路径/fs/Buffer/crypto/TextDecoder/URL/structuredClone/混合负载/事件循环，全部 PASS）。
可追加任意 `.mjs` 测试脚本：
```sh
sh /sdcard/jsrt-dist/run_device_tests.sh /sdcard/jsrt-dist/error_audit.mjs /sdcard/jsrt-dist/compat_suite3.mjs
```
脚本会把 `jsrt.bionic` 和测试脚本复制到 `$D/jsrt-test/`，再用 linker64 执行，避免 sdcard noexec 与 SELinux 限制。

## 4. 路径注意事项

- `/data/user/0` 是 `/data/data` 的符号链接别名；`process.cwd()` 返回规范路径 `/data/data/...`（与 Node/getcwd 一致）。测试断言 cwd 时**必须用规范路径**。
- proot 的 `/sdcard` 与真机 Android shell 的 `/sdcard/jsrt-dist` 可能是**不同的挂载视图**：proot 复制到 `/sdcard/jsrt-dist/` 的文件，真机 shell 不一定立刻可见。必要时在真机 shell 内直接 `cp` 或用 `run_device_tests.sh` 的参数指定真机 shell 可见路径。
- 测试脚本的临时目录不要用 `/tmp`（真机 Android 无此目录），用 `$D/jsrt-test/`。

## 5. 关键目录清单

| 路径 | 用途 | 环境 |
|---|---|---|
| `/sdcard/jsrt-dist/` | 二进制、Nodecat bundle、一键测试脚本（共享存储） | proot 与真机 shell 均可读（注意视图差异） |
| `jsrt` / `jsrt.bionic` | 静态版 / Bionic 版（最新 md5 `7f7f1e26…` / `0602229c…`） | 真机 |
| `run_device_tests.sh` | 一键真机测试入口 | 真机 shell（`builtin_1`） |
| `device_env_test.mjs` | 通用真机环境测试（18 项） | 真机 shell |
| `error_audit.mjs` / `compat_suite3.mjs` / `android_sim.mjs` / `android_sim2.mjs` | 错误路径/语义/环境压测 | 真机 shell |
| `/data/user/0/app.operit/files/android-runtime/arm64-v8a/` | 真机执行二进制与测试脚本的私有目录 | 真机 shell |
| `/apex/com.android.runtime/bin/linker64` | 加载 ET_DYN Bionic 二进制 | 真机 shell |
| `Nodecat/` (工作区) | Nodecat bundle（含 inject loopback 补丁） | 同步 |

## 6. 实测结果（Round 35）

真机 Android shell + Bionic 二进制：
- `android_sim.mjs` 25 项 PASS
- `android_sim2.mjs` 306 项检查 0 错误 PASS
- `error_audit.mjs` 25+ 路径 ALL OK
- `device_env_test.mjs` 18 项 ALL PASS
- 无崩溃、无数据不一致、错误捕捉正确

## 7. 与 proot 测试的分工

- proot（默认终端）：glibc 审计构建 `/tmp/audit-arm64/jsrt`、全套告警、行为回归、GC 压力、68 源全量/并发压测、性能基准
- 真机 shell（`builtin_1`）：Bionic 二进制真机验证、SELinux/路径/环境差异、Nodecat 端到端

详见 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND33/34/35.md`。
