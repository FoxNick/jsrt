# Android arm64 构建变体对比：-O3 vs -O3 + ThinLTO

## 一、问题

用户要求「清理 tmp 二进制编译到项目 dist 目录，开启编译优化」，并询问
**哪种优化性能更好、体积更小**。本轮用实机基准给出答案，而不是凭经验判断。

## 二、基线事实（先核实，避免改错东西）

Android Release 的实际编译标志是 **`-O3`** 而不是 `-O2`：

- `CMakeLists.txt` 在 Android Release 分支追加 `-O2 ...`（第 61-62 行）
- NDK toolchain 的 `CMAKE_C_FLAGS_RELEASE` 默认带 `-O3`
- 链接行中 `-O2` 在前、`-O3` 在后，clang 取**最后一个** `-O` → 实际生效 `-O3`

验证方式：`ninja -t commands` 取真实编译命令，`-O2` 在第 35 位、`-O3` 在第 41 位。

即 **编译优化本来就已经开启在 `-O3`**，真正没开的是 **LTO**：
`CMakeLists.txt` 中 `CMAKE_INTERPROCEDURAL_OPTIMIZATION` 从未设置，
`-flto=thin` 只出现在 `deps/libuv.cmake`（libuv 目标）和 BoringSSL 的独立构建里，
**jsrt 自身（jsrtcore 静态库 + jsrt 可执行文件）没有参与 LTO**。

## 三、两个变体

| 变体 | 编译 | 链接 | 说明 |
|---|---|---|---|
| A `nolto` | `-O3` | 无 LTO | 改动前的默认行为 |
| B `lto` | `-O3` | `-flto=thin` | 本轮新增 `JSRT_ENABLE_LTO` 开关（默认 OFF，opt-in） |

为 jsrt / jsrtcore 目标加 `-flto=thin` 时，`src/android_tls_align.c` 必须排除：
它依赖 `-fno-emulated-tls` 生成 64 字节对齐的 PT_TLS 块，LTO 可能改变其布局。

两个变体都按 `dist/android-arm64/README.md` 的发布约定做 `llvm-strip --strip-debug`
（保留 `.symtab`，保证 on-device backtrace 可符号化）。

## 四、实测结果

### 4.1 体积

| 变体 | strip-debug 后 | 相对 |
|---|---|---|
| A `-O3` | 8,896,768 B (8.48 MiB) | 基准 |
| B `-O3` + ThinLTO | 8,965,712 B (8.55 MiB) | **+69,944 B (+0.78%)** |

**ThinLTO 让二进制更大，不是更小。**

### 4.2 性能（Android arm64 真机，3 轮取中位数，单位 ms）

| 用例 | A `-O3` | B `-O3`+LTO | 差异 |
|---|---|---|---|
| numeric-loop | 86 | 84 | -2.3% |
| string-concat | 18 | 18 | 0% |
| array-churn | 77 | 76 | -1.3% |
| object-props | 108 | 104 | -3.7% |
| call-overhead | 202 | 205 | +1.5% |
| json-roundtrip | 687 | 691 | +0.6% |
| regex | 939 | 950 | +1.2% |
| map-set | 746 | 753 | +0.9% |
| gc-pressure | 271 | 269 | -0.7% |

**全部落在 ±4% 以内，即噪声范围**，没有可判定的性能差异。

### 4.3 为什么 LTO 对 jsrt 无效（根因）

`deps/quickjs-turbo/lib/arm64/libqjs.a` 是**已编译的机器码**（`file` 显示
`current ar archive`，成员为 `quickjs-aarch64.c.o` 等普通目标文件），
**不是 LLVM bitcode**。因此：

- 引擎核心（`JS_CallInternal` 字节码分发循环、`js_std_*`、GC）**完全无法参与 LTO**；
- 而 jsrt 的性能瓶颈恰恰在引擎的解释器热路径上，不在 jsrt 自己的胶水层；
- LTO 只能在 jsrt 自身的跨 TU 内联上做文章，收益本就有限，
  反而因为跨模块内联改变了代码布局，使体积略增。

## 五、结论与取舍

| 目标 | 建议 |
|---|---|
| **体积更小** | 选 `-O3` **不开 LTO**（小 69KB，且更简单稳定） |
| **性能更好** | 两者**无实质差异**（±4% 噪声）；不要为 LTO 付构建时间和体积成本 |

**结论：维持 `-O3` 不开 LTO。** LTO 开关保留为 opt-in（`JSRT_ENABLE_LTO=ON`），
默认 OFF，不改变现有构建行为，也不影响 CI。

若确实要进一步瘦身，收益更大的方向是：
- `--gc-sections` + `-ffunction-sections`（已在用）
- 关闭未用模块的静态注册
- `llvm-strip --strip-debug`（已在用）

而不是 LTO。

## 六、本轮附带完成

1. **清理 `/tmp`**：删除 10 个过期构建目录（约 570MB）、`ndk_shim.o`、探针二进制等；
   保留 arm64 Android 构建目录、Linux arm64 测试基线、x86_64 Android 源码构建目录。
2. **产物落到 `dist/android-arm64/`**：按 README 约定（Release `-O2`→实际 `-O3`
   + `--strip-debug`，保留 `.symtab`）输出发布二进制。
3. **Android arm64 构建自包含**：`src/android_glibc_compat.c` 取代了仓库外的
   `/tmp/ndk_shim.o`，干净检出即可编译出 arm64 二进制（提交 `08077ea`）。
