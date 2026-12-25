# Round 52：AsyncLocalStorage 跨 job 快照传播（capsid 0010 引擎补丁落地）

> 授权：「能优化增强 jsrt 的都可以借鉴使用，有需要引擎补丁该打就打，完成后还要按铁律进行审计测试修复」，实施路径「capsid 是咋用的补丁照着做就行」。
> 前轮 R51 明确标注的未实现能力边界：**AsyncLocalStorage 跨 job 上下文传播需引擎级集成**。本轮按 capsid `patches/txiki/0010-async-local-storage-slots.patch` 的做法，为 jsrt 引擎（quickjs-turbo，QuickJS-NG 0.18.0）打 ALS 快照传播补丁，实现真正的异步上下文传播。

## 一、capsid 0010 补丁机制（照此实现）

完整研读 939 行补丁后，机制为「一个中心捕获点 + promise 反应例外 + 执行换入/换出 + 生命周期闭环 + 快路径守门」：

1. **中心捕获点**：内部入队函数升级（`js_enqueue_job_ex2` → `ex3`，多 `(JSValue als_snapshot, bool has_als_snapshot)` 参数），入口一行默认捕获创建者当前快照；旧包装函数透传 `(JS_UNDEFINED, false)`，调用点零改动。
2. **Promise 反应例外**：`.then()` 时把快照 dup 进 `JSPromiseReactionData.als_snapshot`（随反应链挂起、GC mark、free 释放）；settle 时把 `rd->als_snapshot` **move 进 job entry**（`has_als_snapshot=true`），保证 settle job 跑在 **.then() 创建者**的上下文。
3. **执行换入/换出**：`JS_ExecutePendingJob` 在 `job_func` 前换入快照、跑完恢复。
4. **生命周期闭环**：`JS_FreeRuntime`/`js_cancel_jobs_in_list` 释放 job 快照；`JS_NewContextRaw` 初始化、`JS_MarkContext` mark、`JS_FreeContext` free；公共 C API `JS_GetAsyncLocalSnapshot`（dup 出去）/`JS_SwapAsyncLocalSnapshot`（双向所有权转移）。
5. **快路径守门**：所有绕过 `JS_EnqueueJob` 直发 job 的快路径（async await fast、async-generator enqueue、direct reaction fire、attach-pending），条件加 `!JS_IsUndefined(ctx->current_als_snapshot)`——快照激活时禁用快路径，回落到标准路径自然传播；且所有手工构建 `JSJobEntry`/反应数据处显式 `= JS_UNDEFINED`（**池复用不复位字段**，否则陈旧指针污染下个 job）。

## 二、引擎侧落地（quickjs-turbo backport overlay）

jsrt 引擎管线约束（R51 已查明）：`backport-core.py` 以**精确文本锚点 + 行数守恒**改写上游原版 `quickjs.c`（生成 `build/generated/backports/quickjs.c`），`QuickJSUpstreamPin.cmake`/ABI receipts 锁定 `quickjs.c` 哈希。capsid 的 vendor patch 是无条件的；本引擎采用等价的官方补丁机制（turbo overlay），新增 overlay 模块 **`vm/tools/common/backports/async_local_storage.py`**（18 处锚点，全部「合并到已有行」的行数中性写法），接入 `backport-core.py`（density hooks 之后、portable_regexp 之前）、`Backports.cmake`（`QJS_ASYNC_LOCAL_STORAGE` option + launcher `--async-local-storage` + OBJECT_DEPENDS）。

**与 capsid 的唯一结构差异及处理**：capsid 直改 vendor 源码，fast-path 函数（`qjs_async_direct_reaction_fire`/`js_async_function_await_fast`/`js_async_promise_try_attach_pending`）在 `vm/src/common/*.inc` 源文件里。本实现不改动 vendor 源，而是把打补丁的 `.inc` 副本输出到 **`<build>/generated/backports/src/...`** 影子路径——`Backports.cmake` 已有 `BEFORE` 的 `-I build/generated/backports`，`turbo-runtime.inc` 对 fastpaths 的引号包含与 quickjs.c 对 async-output.inc 的包含都会先命中影子，等价于直接改源（内容不变时跳过写入，mtime 稳定不触发重建循环）。`generator-capability.inc` 在 turbo 中是死文件（无 include 者），无需处理；quickjs.c 内 keyed_async 生成的一行式 async-generator 快路径由 overlay 直接锚定。

快照语义：引擎槽为**每个 JSContext 一个快照**（capsid `JSContext.current_als_snapshot`），job 入队捕获、执行换入；reaction 在 `.then()` 捕获、settle 时随 `js_enqueue_reaction` 入队后写入队尾 job entry。

## 三、宿主侧落地

1. **`src/node/async_hooks/async_hooks.c`**：重写 ALS 为快照模型。引擎槽存**全局快照 Map（实例→store）**；`run()` 克隆当前快照、写入 `this→store`、换入引擎槽、回调结束后换回；`getStore()` 用 `Map.get(this)` 读当前快照；`exit()` 克隆后把实例置 undefined 再换入（对齐 Node：exit 回调期间不可见本实例 store）。快照 Map 克隆用 `new Map(snapshot)`（`new Map(undefined)` 即空 Map，语义正确），全部所有权按引擎 API 约定显式转移（Swap 消耗入参、返回值归持有者释放）。R51 修复的引用计数问题在新模型下自然消解。
2. **`src/std/timer.c` + `src/node/node_timers.c`（宿主桥接）**：jsrt 的 setTimeout/setInterval（uv_timer 回调）与 setImmediate（uv_check 回调）是 libuv **直接 `JS_Call`**，不走引擎 job 队列，引擎补丁无法覆盖。按 capsid 宿主层（`node_compat.cc` 的 C API 薄封装）的做法：**定时器/immediate 结构体携带创建时快照**，uv 回调触发时换入（Swap 消耗入参故 dup 一份，interval 多次触发字段保持有效）、回调结束换回，`immediate_release`/`jsrt_timer_close_callback` 释放快照引用。这覆盖了 capsid `test_nodejs_compat.cc:962` 明确断言的 timer 传播语义。
3. **`bench/als-async-local-storage.cjs`**：`store-after-run` 断言对齐 Node 标准语义（run 返回后快照恢复，store 不再可见——旧断言按 R51 全局槽位模型编写，已过时）。

## 四、引擎管线收尾

- **receipt 同步**（照 capsid）：`bellard_backports.py` 的 quickjs.h 哈希改动触发 `constructors.json` 的 `source_owners` 校验（"Review complete constructor/cleanup owner"），按守卫要求把该文件 sha256 同步为实际值（`4a4905b4...`，仅此一处引用）。
- **生成管线验证**：`backport-core.py --generate-only` 以真实旗标集（portable-regexp/hybrid-gc/map-pointer-hash/property-ic/realm-isolation/coroutine-segments/async-local-storage）跑通——quickjs.c 65071 行逐行守恒，两个 `.inc` 影子生成。注意：`--source-root` 必须传 `vm/`（`src/` 前缀映射在 `vm/` 下，`paths.py` 有 upstream 回退）。
- **`.inc` 无行号校验**：ABI receipts 只锁 `quickjs.c`/`quickjs.h` 哈希，`.inc` 影子改动无 line-table 约束，与 capsid 直改源等价。

## 五、铁律审计结果（全部实测）

| 检查项 | 结果 |
|---|---|
| ALS 专项（7 项，含 timer/await/exit） | **7/7 通过**（旧二进制 5/7 → 宿主桥接补齐后全过） |
| ALS 并发交错压力（8 项：交错 timer×3、await 双链、嵌套 run、setImmediate、Promise.all 扇出、exit+await、50 timer 并发、顶层恢复） | **8/8 通过**，无崩溃、无串扰 |
| 8 项回归逐字节（audit_r19_21、audit_r23_24、eventloop_order、data_consistency、return_type_audit、error_audit、clone_test、linkage_stress） | **全部 IDENTICAL**（对 `_base.txt`） |
| sem 套件（p0/scheme/ipv4_host/exceptions/symlink） | p0 21/21、ipv4_host/exceptions/symlink 全过；**sem_scheme 2 个 FAIL 与基线二进制逐项一致**（R50 遗留的 URL scheme 校验，非本轮引入） |
| worker-recovery / text-decoder-multibyte bench | 与基线逐字节一致（拒绝路径 rc=1 为测试设计，输出仅脚本路径展示差异） |
| arm64 引擎库重编（gcc-13，Release，ALS on） | 成功；`JS_GetAsyncLocalSnapshot`/`JS_SwapAsyncLocalSnapshot` 导出 |
| Android 引擎库重编（NDK r30r，ANDROID_ARM64） | 成功；生成文件 15 处 ALS 标记，符号导出 |
| Android jsrt 完整交叉构建（BORINGSSL_ROOT + turbo-android 库） | 358/358 成功，PIE、PT_TLS 对齐 0x40、**`__isoc23` 符号 0**，ALS 符号链入 |

## 六、结论与边界

- **能力达成**：`AsyncLocalStorage` 跨 job/跨 timer/跨 await 的上下文传播按 capsid ALS-ISO-01 模型完整落地，R51 标注的未实现能力边界消除。行为符合 Node.js 标准（run/exit/getStore 语义、多实例隔离、嵌套、并发交错）。
- **未验证部分**：JS 侧 `enterWith`/`bind`/`snapshot`/`disable` 静态方法未实现（铁律范围外的 Node 表面扩展，R51 状态不变）；Android 设备端实机运行（仅静态链接验证）；`QJS_ASYNC_LOCAL_STORAGE=OFF` 的配置路径未经构建验证（本引擎交付恒为 ON，capsid 也是无条件 patch）。

改动文件：引擎 `async_local_storage.py`（新）、`backport-core.py`、`Backports.cmake`、`QuickJSUpstreamPin.cmake`、`bellard_backports.py`、`constructors.json`、`fast-vm.json`、`profile.json`、`native-frozen.json`、`quickjs.h`×2、`lib/arm64/libqjs.a`；宿主 `async_hooks.c`、`node_timers.c`、`timer.c`、`bench/als-async-local-storage.cjs`。
