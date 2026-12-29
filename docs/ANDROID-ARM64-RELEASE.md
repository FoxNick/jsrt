# jsrt Android arm64 发布二进制

## 产物

`jsrt` — ARM aarch64 PIE，interpreter `/system/bin/linker64`

- **系统库动态**（任何 Android 设备自带）：libc (bionic)、libm、libdl、liblog
- **第三方库全静态编入**：BoringSSL（TLS/crypto 全量）、zlib、brotli、llhttp、
  nghttp2、wasm3、libuv、quickjs-turbo（ANDROID_ARM64 VM，ALS 引擎补丁）、
  libc++/libc++abi 静态运行时
- 生产环境构建：Release **`-O3`** + `--strip-debug`，保留 `.symtab` 与 Build ID
  便于 on-device backtrace 符号化
- 运行环境：Android 7.0+（ANDROID_PLATFORM=android-24）
- 大小：8,896,768 字节（8.48 MiB，strip-debug 后）

## 优化配置（实测结论，勿随意调整）

Android Release 的实际优化等级是 **`-O3`**，不是 `-O2`：

- `CMakeLists.txt` 的 Android Release 分支追加 `-O2 ...`
- NDK toolchain 的 `CMAKE_C_FLAGS_RELEASE` 默认带 `-O3`
- 链接行中 `-O2` 在前、`-O3` 在后，clang 取最后一个 `-O` → 生效 `-O3`

**不开 ThinLTO。** 实测（arm64 真机，3 轮中位数）：

| 变体 | 体积 | 性能 |
|---|---|---|
| `-O3`（当前，默认） | 8,896,768 B | 基准 |
| `-O3` + `-flto=thin` | 8,965,712 B (+0.78%) | ±4% 噪声内，无实质差异 |

根因：`deps/quickjs-turbo/lib/arm64/libqjs.a` 是**已编译机器码**而非 LLVM bitcode，
引擎核心（字节码分发循环、GC）无法参与 LTO，而 jsrt 的性能瓶颈恰在引擎解释器热路径上。
LTO 只能在 jsrt 自身胶水层做跨 TU 内联，收益有限反而使体积略增。

LTO 开关保留为 opt-in：`-DJSRT_ENABLE_LTO=ON`（默认 OFF，不改变现有构建行为）。
详细对比见 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND57.md`。

## 为何没有全静态 libc 版本

R45（`46e83d9`）实测：静态 bionic libc 破坏 Android 的 getaddrinfo/DNS（netd
client 无法在静态链接下工作），网络栈全部失效。CMakeLists.txt 在 Android Release
分支强制剔除 `-static` 并静态链入 libc++。系统库动态 + 第三方库静态就是本平台的
标准发布形态。

## 构建（复现）

```sh
NDK=/opt/android-sdk/ndk/30.0.16248370

# 1. BoringSSL（arm64 静态，一次性）
#    产物：/tmp/boringssl-android-install

# 2. jsrt（动态 bionic libc + 静态第三方库；不要传 -static）
cmake -S . -B /tmp/jsrt-android-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 \
  -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR=/tmp/boringssl-android-install
cmake --build /tmp/jsrt-android-arm64 -j$(nproc)

# 3. 发布产物（保留 .symtab，去掉 DWARF）
cp /tmp/jsrt-android-arm64/jsrt dist/android-arm64/jsrt
$NDK/toolchains/llvm/prebuilt/linux-arm64/bin/llvm-strip --strip-debug \
  dist/android-arm64/jsrt
```

> 干净检出即可直接编译 arm64：`src/android_glibc_compat.c` 提供了预编译引擎库
> 所需的 glibc 兼容符号（提交 `08077ea`）。此前依赖仓库外的 `/tmp/ndk_shim.o`，
> 无法在干净环境复现。

## 设备运行

```sh
adb push dist/android-arm64/jsrt /data/local/tmp/
adb shell /data/local/tmp/jsrt script.js
```

## 性能基准

`scripts/bench-runtime.js` 是用于对比构建变体的运行时基准（数值循环、字符串、
数组、对象属性、调用开销、JSON、正则、Map/Set、GC 压力）：

```sh
jsrt scripts/bench-runtime.js
```
