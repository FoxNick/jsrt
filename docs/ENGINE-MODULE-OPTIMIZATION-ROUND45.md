# Round 45：Android 链接策略修正 — 动态 libc + 静态 libc++（修复 DNS 不可用）

## 1. 根因

Android 上静态链接 Bionic libc 时，其 `getaddrinfo` 依赖的 netd 客户端库无法加载，且静态 Bionic 从不读取 `/etc/resolv.conf`，导致所有域名解析失败（`EAI_NONAME`）。此前项目靠 `src/node/dns/dns_fallback.c` 的 DNS wire 协议兜底绕过，但静态 libc 版本 `dist/android-arm64/jsrt`（ET_EXEC，无 INTERP）本身在真机 linker64 下亦无法加载（`unexpected e_type: 2`）。

## 2. 改动

### `CMakeLists.txt`（Android 链接策略）
- `JSRT_PLATFORM_LIBS` 固定为 `dl m log`（移除 `CMAKE_EXE_LINKER_FLAGS MATCHES "-static"` 分支，避免静态 libc 漏掉 `log` 并进入静态链接模式）。
- Android Release 分支强制从 `CMAKE_EXE_LINKER_FLAGS` / `CMAKE_SHARED_LINKER_FLAGS` 剥离 `-static` 与 `-libstdc++`（NDK r30 会注入后者，而 Android 无 `libstdc++.so`），并清空 `CMAKE_CXX_IMPLICIT_LINK_LIBRARIES`。
- 静态 libc++ 保持不变：`libc++_static.a` + `libc++abi.a` 在 `JSRT_LINK_LIBS` 末尾静态链接，无需设备端 `libc++_shared.so`。

### `src/repl.c`（R44 修复的编译错误）
- `JSRT_CmdRunREPL` 返回 `int`，R44 新增的两处 OOM 早退误写 `return NULL`，在 Android NDK clang 下触发 `-Wint-conversion` 编译错误；改为 `return 0`。

## 3. 验证

### 构建（NDK r30，即使传入 `-DCMAKE_EXE_LINKER_FLAGS=-static`）
- `INTERP = /system/bin/linker64`，`Type: DYN (PIE)`
- `NEEDED: libdl.so, libm.so, liblog.so, libc.so`（动态 Bionic libc），无 `libc++_shared.so`
- 静态内嵌 libc++ 符号 163 个（`std::__*`），`PT_TLS p_align = 0x40`
- `strip --strip-debug` 后 7.29MB，保留 `.symtab` 供 crash backtrace

### 真机 Android（`builtin_1`，linker64 加载）
- `dns.promises.lookup('www.baidu.com')` → `DNS_OK`，4ms 返回 `2409:8c20:6:1794:0:ff:b080:87f0`（IPv6），无需 fallback
- `device_env_test.mjs` → `RESULT: PASS (18 checks)`

### 宿主回归
- `/tmp/audit-arm64` 全量构建通过；8 项全量回归全部 OK

### 交付物
- `dist/android-arm64/jsrt.bionic` 与 `/sdcard/jsrt-dist/jsrt.bionic`（md5 `6aaacdb2…`）更新为动态 libc + 静态 libc++ 版本；旧静态版 `jsrt` 保留未动。
