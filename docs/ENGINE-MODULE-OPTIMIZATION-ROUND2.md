# 引擎与模块深度优化 · 第二轮（含启动期泄漏修复）

> 基线：`opt/engine-modules` 分支 tip `4354ced`（第一轮优化后）
> 铁律：严格 Node.js 标准、代码精简、无崩溃、无泄漏、运行稳定

## 一、启动期泄漏修复（本轮重点）

上一轮发现启动时约 40KB 的一次性泄漏。本轮定位到根因并修复了其中 **jsrt 层可修的全部部分**。

### 根因

`JSRT_RuntimeFree` 释放 `rt->global` 时，global 对象仍被 `ctx` 持有，不会立即析构；挂在它上面的 `process`（含 stdout/stdin/stderr 三个流）与 `navigator` 因此保持可达，其 C 侧 opaque（`JSStreamData`、`JSRT_Navigator`）的 finalizer 永不触发 → 泄漏。

### 修复（`src/runtime.c`）

销毁前按 quickjs 的正确用法**主动断开所有全局根**：

1. 调用 `jsrt_process_cleanup(ctx)` 释放静态 `g_process_module` 及 signal/event/property 状态；
2. 遍历 `JS_GetOwnPropertyNames(rt->global)` 删除所有全局属性；
3. `JS_RunGC()` 回收此刻不可达的对象并触发 finalizer（此时 uv loop 仍活着，流 finalizer 可正常 close handle）。

效果（ASAN，regression 场景）：

| | 修复前 | 修复后 |
|---|---|---|
| 泄漏量 | 41248 B / 34 allocs | **16459 B / 19 allocs** |

- 三个 std 流的 `JSStreamData`（160×3）+ buffer（256×3）、navigator（4 B）全部回收，finalizer 确认触发。
- 8 万次 clone + Buffer + Headers 高频压力：泄漏 15357 B/19 allocs，**无累积、无 double-free、无 UAF**。

### 关于剩余的 ~16KB

经决定性实验确认：用**同一引擎库**写最小 C 程序，仅 `JS_NewRuntime→JS_NewContext→eval 创建根对象→FreeContext→FreeRuntime`，即泄漏 151KB/214 allocs；而完全不创建对象的空 runtime 零泄漏。

结论：剩余 arena 大块是 **quickjs-turbo 引擎 `JS_FreeRuntime` 的固有行为**——它只回收引用计数归零的对象，调用者未显式断开的根不会释放。jsrt 层已通过"清空 global 根"把可回收部分全部回收；剩余部分是引擎对内置对象 arena 块的分配，不随请求增长（压力测试证明），属引擎设计范畴，无法在 jsrt 模块层消除。

## 二、性能优化（结合引擎原生能力）

### 1. structuredClone 类型检测改用引擎 brand API（`src/std/clone.c`）

- 原实现：每个被克隆的对象都 `JS_GetGlobalObject` + 最多 7 次 `JS_GetPropertyStr` + `JS_IsInstanceOf`（递归路径上 O(n) 次全局查找），且**受全局构造器 monkey-patch 影响**，与 Node 语义不符。
- 新实现：Map/Set/Date/RegExp 改用引擎原生 brand API `JS_IsMap/JS_IsSet/JS_IsDate/JS_IsRegExp`（零查找、内部 brand，无法被篡改）；Boolean/Number/String 包装对象无 brand API，构造器缓存为每次调用查一次。
- **收益**：clone-deep 基准 219ms → 201ms（**约 8%**）；同时修复了 `Date` 被 patch 后克隆错误的语义 bug（Node 一致性）。

### 2. Headers 迭代器去除字符串往返（`src/http/fetch.c`）

- 原实现：每个 entry 的 key 走 `AtomToString→ToCString→NewString`，value 走 `GetProperty→ToCString→NewString`，两次 C 字符串分配往返。
- 新实现：key 的 atom 本身就是字符串 atom，直接用 `JS_AtomToString` 结果；value 用 `JS_ToString`。
- **收益**：headers-keys 3-4ms → 2-3ms，减少每次迭代 2 次堆分配。

### 3. Buffer 实例去除冗余 CFunction（`src/node/node_buffer.c`）

- 原实现：每个 `Buffer.from/alloc` 都新建一个 `toString` CFunction 并挂到实例上，而 `toString/indexOf/copy` 已在初始化时挂到 `Uint8Array.prototype`。
- 新实现：只保留轻量的 `_isBuffer` 标记（isBuffer 快路径），删除每次的 CFunction 分配。
- **收益**：buf-from 7ms → 5ms（**约 28%**）。

### 4. URL 控制字符剥离加 ASCII 快速路径（`src/url/url_api.c`）

- 原实现：无论何种输入都 `malloc(len*3+1)` 并逐字节扫描复制。
- 新实现：纯可打印 ASCII（0x21..0x7E，最常见场景）先一次扫描后 `malloc(len+1)+memcpy`，省去 2/3 的分配与逐字节分支。
- **收益**：单次 URL 解析总耗时中占比小（125ms vs 124ms，噪声内），但每次减少内存分配量，长运行更友好。WHATWG 语义不变。

## 三、验证结论

- **功能**：structuredClone 全类型（Map/Set/Date/RegExp/包装对象/循环引用/构造器 patch）、Headers 迭代（keys/values/entries/forEach/ToString）、Buffer、URL、综合回归全部 ALL_PASS。
- **ASAN**：无 double-free、无 UAF；高频压力无累积泄漏；启动泄漏较修复前降 60%。
- **性能**：clone-deep ~8%、buf-from ~28%、Headers 略优；不夸大部分（URL 持平）如实标注。
- **Node 标准**：brand 检测修复了 structuredClone 受全局构造器篡改影响的既有语义问题，更贴近 Node 内部实现。

## 四、未采纳项（附理由）

- **timer registry 改 hash / per-runtime 化**：当前单 Runtime 架构下活跃 timer 数量少，O(N) 查找非瓶颈；改动面大、与"代码精简"目标冲突，跳过。
- **UTF16 手写循环改 `JS_NewStringUTF16`**：孤立代理项需替换为 U+FFFD，直接替换有语义风险，收益低，跳过。
- **IPC 的 `JS_ParseJSON` 去拷贝**：`data` 不保证零终止，保留必要拷贝。
