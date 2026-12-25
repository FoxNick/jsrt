# Round 51：ALS 引用计数崩溃修复 + Android arm64 Ada 交叉构建验证

> R50 收尾时按审计 §2.8 实测「0010 async-local-storage 补丁」对应能力，发现
> `AsyncLocalStorage` 跨任务使用即 SIGSEGV——JS 层可捕获场景下的段错误，最高
> 严重级。本轮修复并补齐 R50 的两个未验证项。

## 1. ALS 崩溃修复（`src/node/async_hooks/async_hooks.c`）

复现（基线二进制即崩，非 R50 引入）：`als.run()` 内调度微任务/定时器回调 →
回调执行或运行时 teardown 时 SIGSEGV；`await` 后 `getStore()` 返回 `{}`（对象
已被释放）。

根因是两处引用计数错误（Minimal ALS 把 store 存在 `_storage._current_context`）：

1. `run()`：`store = argv[0]`（**借用引用**）直接传给 `JS_SetPropertyStr`——
   该 API **消耗**一个引用。未 `JS_DupValue` 导致 store 对象提前释放（UAF）。
   修复：`JS_DupValue(ctx, store)`。
2. `exit()`：`current_store` 是 `JS_GetPropertyStr` 返回的 **owned 引用**，
   `JS_SetPropertyStr` 消耗它之后又 `JS_FreeValue` 一次 → **double free**。
   修复：删去多余 `JS_FreeValue(ctx, current_store)`。

修复后：`run` 内微任务/定时器回调正常拿到 store，`await` 链传播正确，
`exit()` 清空-恢复语义正确。回归测试 `bench/als-async-local-storage.cjs`
（7 项断言：同步、store 存活、微任务、定时器、await 链、exit 清空/恢复、
exit 后不损坏）修复版 7/7，修复前基线二进制 SIGSEGV（rc=139）。

顺带发现：quickjs-turbo 的 `JS_DupValue` 签名是 `(ctx, val)`（与上游
`(val)` 不同），单参写法 gcc 报错，已按引擎头文件修正。

## 2. Android arm64 交叉构建（补 R50 未验证项）

NDK r30 (`/opt/android-sdk/ndk/30.0.16248370`)，`-DANDROID_ABI=arm64-v8a
-DANDROID_PLATFORM=android-24 -DBORINGSSL_ROOT=/tmp/boringssl-android-install
-DQJS_TURBO_LIB=/tmp/turbo-android/libqjs.a`（bionic 版引擎库；仓库内
`deps/quickjs-turbo/lib/arm64/libqjs.a` 是 glibc 版，直接用会链出
`__isoc23_*`/`__*_chk` 未定义符号）。

产物 `/tmp/android-ada-build/jsrt`（42MB, PIE, /system/bin/linker64）验证：
- glibc 专有未定义符号 **0**；NEEDED 为 bionic 标准库
- Ada 符号（`ada_parse`/`ada_get_href`/`ada_free`）已链入（clang + C++20
  编译 `deps/ada/singleheader/ada.cpp` 通过）
- PT_TLS 对齐 **0x40**（Android 16KB 页兼容）

## 3. worker recovery 可移植性修复（`src/node/worker_threads.c`）

Android clang 拒绝 R48 代码对普通 `uint64_t started_ms` 的 C11 原子操作
（gcc 容忍 GNU 扩展）。字段改为 `_Atomic uint64_t`。native（gcc）重建 +
worker recovery 三专项（退避/熔断/默认兼容）复测通过。

## 4. 验证汇总

- `bench/als-async-local-storage.cjs`：7/7（修复前基线 SIGSEGV）
- 8 项回归（audit_r19_21 等）：逐字节 IDENTICAL
- `sem_p0` 21/21；worker recovery 三专项通过
- Android arm64：交叉构建成功 + 产物静态属性全部达标
- 本轮为 clang 首次编译 jsrt 全量 C 源（含 Ada 适配层），未暴露其他问题

## 未验证部分

- Android 二进制未在真机运行（沙箱无设备；与 R35/R45 同等验证强度：
  链接/符号/属性静态验证）。
- ALS store 的**跨 job 传播**（capsid 0010 补丁的 ALS 快照随 job 入队语义）
  仍未实现：jsrt 的 ALS 只是「全局槽位」模型（`run` 设置、getStore 读取），
  微任务/定时器回调恰好在 `run` 同步调用后仍读同一全局槽，故本测试通过。
  并发交错（如两个 ALS 并发 run 交错回调）会互相污染。真正的按-async-resource
  上下文传播需要引擎级 job 集成（quickjs-turbo 补丁），成本高，超出本轮范围。
