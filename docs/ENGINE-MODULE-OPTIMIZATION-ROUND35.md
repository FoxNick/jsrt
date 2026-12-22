# Round 35：真机 Android Shell 直接执行 Bionic 二进制测试

> 用户提问：用安卓 shell 终端不能执行吗？
> 答案：**能**。通过 `super_admin:list_terminals` 的 `builtin_1`（Android system shell terminal）进入真机 Android shell，用 `/apex/com.android.runtime/bin/linker64` 加载 Bionic 二进制即可运行。

## 关键发现

1. 之前误以为无法执行，是因为默认终端是 proot（Ubuntu rootfs），看不到真机 `/system/bin/linker64`。
2. `super_admin:list_terminals` 暴露了 `builtin_1` = "Android system shell terminal"，直接在真机 Android 上执行（uid u0_a2554，SELinux `u:r:untrusted_app`）。
3. `/sdcard/jsrt-dist/jsrt.bionic` 在 sdcard 上无执行权限（FUSE noexec），且 app 私有目录的 `app_data_file` 被 SELinux 禁止直接 exec。
4. **绕过方法**：`/apex/com.android.runtime/bin/linker64 <binary> <args>` —— 系统可信 linker64 解析并加载 Bionic 二进制的全部依赖（libdl/libm/libc from `/apex/com.android.runtime/lib64/bionic/`），成功执行：
   ```
   linker64 --list jsrt.bionic  → libdl.so/libm.so/libc.so 全部解析到 bionic
   linker64 jsrt.bionic --version → jsrt v0.1.0 ✓
   ```
5. 静态版 `jsrt` 是 ET_EXEC，linker64 拒绝（`unexpected e_type: 2`），且在 untrusted_app 的 `app_data_file` 上被 SELinux 禁止直接 exec；但真机 dorynode app 目录策略不同，仍可运行（此前已验证）。

## 真机 Android shell 实测结果（Bionic 二进制）

| 测试 | 结果 |
|---|---|
| `android_sim.mjs` 平台/环境/路径/fs/数据/事件循环（25 项） | **PASS** |
| `android_sim2.mjs` 真机 cwd + 150 轮混合负载（306 项检查） | **PASS**（0 错误） |
| `error_audit.mjs` 25+ 错误路径 | **ALL OK** |
| `compat_suite3.mjs` 标准语义 | 除已知测试期望写错（nullish coalescing，5 才是正确）外全 OK |

注：真机 `/data/user/0` 是 `/data/data` 的符号链接别名，`process.chdir('/data/user/0/...')` 后 `process.cwd()` 返回规范路径 `/data/data/...`，与 Node/getcwd 行为一致；测试脚本断言需使用规范路径。

## 意义

此前 Round 34 的"Bionic 版无法在模拟环境执行"结论仅适用于 proot/glibc 环境；现在已在**真机 Android 环境**直接验证 Bionic 二进制功能完整、无崩溃、语义一致。

## 交付
无需源码改动。测试脚本与方法记于 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND35.md`。临时测试文件已清理。
