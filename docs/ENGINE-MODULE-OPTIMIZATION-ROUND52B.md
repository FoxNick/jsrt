# Round 52b：AsyncLocalStorage 完整 Node.js 表面（enterWith / disable / bind / snapshot）

> R52 落地了引擎级快照传播与 run/getStore/exit，报告标注的未验证边界：**JS 侧 `enterWith`/`disable`/`bind`/`snapshot` 未实现**。本轮按铁律「严格按 Node.js 标准」补齐，实现路径仍对照 capsid `js/node/observables.js` 参考实现。

## 实现（`src/node/async_hooks/async_hooks.c`）

快照模型沿用 R52：引擎槽存全局快照 Map（实例→store）。

1. **`enterWith(store)`**：克隆当前快照、写入 `this→store`、换入引擎槽（swap 返回值立即释放，不落属性）。返回实例（可链式）。
2. **`disable()`**：从当前快照 Map 中 `delete(this)`，使本实例的 store 对后续异步执行不再生效，返回实例。
3. **`bind(fn)` / `snapshot()`（静态方法，挂在构造器函数对象上，Node.js 形态）**：返回**JS 闭包**（构造器函数 `alsBound`/`alsSnap` 的返回值），闭包天然持有捕获时的 fn/快照，生命周期与返回函数一致（GC 安全，无需 C 侧引用跟踪——`JS_SetFunctionData` 在该 QuickJS API 面不存在，且 C 函数普通调用时 `this_val` 为 `undefined`，拿不到自身函数对象，属性挂载方案同样行不通，闭包是唯一正确途径）。
4. **`_alsCallUnder` 全局隐藏 helper**：闭包捕获的 fn/快照经它执行——换入快照、调用 fn（数组 args 展开后逐个取值、逐个释放）、恢复外层快照。闭包签名：bind 返回 `(...a) => g(f, s, a)`，snapshot 返回 `(f, ...a) => g(f, s, a)`（与 Node `snapshot()` 语义一致：返回的函数第一个参数是待执行 fn）。

实现细节修正过程（已按根因修复）：
- maker_src 必须是**返回函数的表达式** `(function ...{...})`，函数声明式在全局 eval 求值为 undefined；
- `jsrt_cached_fn` 需要 include `util/jsutils.h`（此前隐式声明返回 int 导致 `invalid initializer`）；
- 快照数组展开用 API 面实际存在的 `JS_GetLength`（`JS_GetArrayLength` 不在链接符号中）；
- 静态方法必须挂构造器而非实例（否则调用 `AsyncLocalStorage.bind()` 命中构造器原型链抛 "must be called with new"）。

## 铁律审计结果（全部实测）

| 检查项 | 结果 |
|---|---|
| ALS 方法专项（8 项：enterWith 可见性、disable 移除、链式返回、bind 捕获快照、snapshot 捕获快照、bind 参数传播与恢复、bind 空快照语义、enterWith+run 遮蔽/恢复） | **8/8 通过**（`bench/als-methods.cjs`，已入库为回归资产） |
| ALS 专项（R52 的 7 项） + 并发交错压力（8 项） | **7/7 + 8/8 通过**，无回归 |
| 8 项回归逐字节 | **全部 IDENTICAL** |
| sem 套件 | p0 21/21、ipv4_host/exceptions/symlink 全过；sem_scheme 2 个 FAIL 与基线二进制一致（R50 遗留，非本轮引入） |
| worker-recovery / text-decoder-multibyte | 与基线一致（rc=1 为测试设计） |
| Android 完整交叉构建（NDK r30，ALS 引擎库） | 3/3 成功，新方法符号已链入 |

## 结论

AsyncLocalStorage 的 Node.js 公开表面（run/getStore/exit/enterWith/disable/bind/snapshot）全部实现并通过语义专项测试；引擎级快照传播（R52）与宿主桥接（timer/immediate，R52）无回归。剩余未验证部分与 R52 相同：Android 设备端实机运行、`QJS_ASYNC_LOCAL_STORAGE=OFF` 构建路径。
