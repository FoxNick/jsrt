# jsrt + QuickJS-Turbo 引擎

本版本将 jsrt 的默认引擎（qjs_ultra / Bellard QuickJS 2026-06-04）替换为
**QuickJS-Turbo**（FoxNick/quickjs-turbo，基于 QuickJS-NG 0.17.0 + 原生汇编 VM）。

## 引擎来源

- 仓库（上游官方）：https://github.com/rowanellis-113/quickjs-turbo
- 基线：QuickJS-NG 0.18.0 + **turbo.4**（上游 `8081d4c` 之后的 4 个提交，含 QBC v3 module、
  lazy global、GC release 循环复用；2026-12-20 合并）
- 源码：`deps/quickjs-turbo/source/`（完整仓库，排除 .git/test262；保留本地 string-key 动态键快速路径定制）
- 头文件：`deps/quickjs-turbo/include/`
- 预编译静态库（含 `QJS_BUILD_LIBC=ON` 完整符号，与旧库 100% 符号兼容）：
  - `deps/quickjs-turbo/lib/x86_64/libqjs.a` —— LINUX_X86_64 原生汇编 VM 后端
  - `deps/quickjs-turbo/lib/arm64/libqjs.a` —— Linux AArch64 原生汇编 VM 后端（AAPCS64，Android 通用）

## API 兼容层

Bellard 与 NG 的 API 命名/签名差异由 `deps/quickjs-turbo/include/quickjs-compat.{h,c}` 统一桥接，
通过 CMake `add_definitions(-include quickjs-compat.h)` 强制注入到所有翻译单元。已处理：

| Bellard | QuickJS-NG | 处理 |
|---|---|---|
| `JS_StrictEq` / `JS_SameValue` | `JS_IsStrictEqual` / `JS_IsSameValue` | 宏映射 |
| `JS_IsArray(ctx,v)` / `JS_IsError(ctx,v)` / `JS_IsBigInt(ctx,v)` | 单参数 | 宏丢弃 ctx |
| `JS_NewClassID(&id)` | `JS_NewClassID(rt,&id)` | compat 保存当前 rt 后转调 |
| `JS_NewArrayBuffer(ctx,buf,len,free,opaque,shared)` | 多 `max_len` + realloc 回调 | compat 适配 realloc |
| `JS_ThrowEvalError` / `JS_IsTypedArray` | 无对应 | compat 实现 |
| `JSNullStatic` 的 `.int32` 字段 | NG union 为 `.uint64` | 源码改为 `.uint64` |
| `JS_SetInterruptHandler` handler 首参 `JSRuntime*` | `JSContext*` | vm.c 改签名 |
| `dbuf_*` 外部符号 | NG 为 static inline | 保留 `jsrt_dbuf`（旧 cutils.c） |

## 构建

### x86_64（原生，含汇编 VM）
```sh
cmake -S . -B build-x86 -DCMAKE_BUILD_TYPE=Release
cmake --build build-x86 --parallel 8
```

### Android arm64
```sh
cmake -S . -B build-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake \
  -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=android-24 \
  -DCMAKE_BUILD_TYPE=Release \
  -DOPENSSL_ROOT_DIR=/tmp/boringssl-android-install \
  -DJSRT_STATIC_OPENSSL=ON
cmake --build build-arm64 --parallel 8
```

### 重新生成 libqjs.a
```sh
# x86_64 汇编 VM
cmake -S deps/quickjs-turbo/source/vm -B /tmp/turbo-x86 -G Ninja \
  -DCMAKE_BUILD_TYPE=Release -DQJS_FRAME_BACKEND=LINUX_X86_64 \
  -DQJS_FRAME_BUILD_TESTS=OFF -DQJS_BUILD_LIBC=ON -DQJS_PROPERTY_IC=ON
cmake --build /tmp/turbo-x86 --parallel 8

# Android arm64 PORTABLE
cmake -S deps/quickjs-turbo/source/vm -B /tmp/turbo-arm64 -G Ninja \
  -DCMAKE_TOOLCHAIN_FILE=<android-toolchain> -DANDROID_ABI=arm64-v8a \
  -DANDROID_PLATFORM=android-24 -DCMAKE_BUILD_TYPE=Release \
  -DQJS_FRAME_BACKEND=PORTABLE -DQJS_FRAME_BUILD_TESTS=OFF -DQJS_BUILD_LIBC=ON
cmake --build /tmp/turbo-arm64 --parallel 8
```

## 性能比较

见随附的 `PERFORMANCE-REPORT.md`。
