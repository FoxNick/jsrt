# jsutils 引擎原生化精简（参考 njs qjs_utils.c）

> 触发：用户提供 nginx njs 的 `qjs_utils.c`（`qjs_to_bytes` / `qjs_typed_array_data`）
> 及 quickjs-ng 2026 版 `JS_GetDataViewBuffer` 实现，要求评估能否用于精简 jsrt 各模块。
> 结论：**两点可利用、一点明确不可用**，均已论证并落地。铁律全程保持。

## 一、引擎符号事实（决定可用性的前提）

对 turbo11 头文件 + x86_64/arm64 两个静态库逐一核实：

| 符号 | 头文件声明 | x86_64 库 | arm64(NDK) 库 | 可用于 jsrt |
| --- | --- | --- | --- | --- |
| `JS_IsDataView` | ✅ | ✅ T | ✅ T | ✅ 可用 |
| `JS_IsTypedArray`(compat) | ✅ | ✅ | ✅ | ✅ 可用 |
| `JS_IsArrayBuffer` | ✅ | ✅ T | ✅ T | ✅ 可用（仅 AB） |
| `JS_GetTypedArrayBuffer` | ✅ | ✅ T | ✅ T | ✅ 可用 |
| `JS_GetArrayBuffer` | ✅ | ✅ | ✅ | ✅ 可用（AB+SAB） |
| `JS_GetDataViewBuffer` | ❌ | ❌ | ❌ | ❌ 不可用 |

`JS_GetDataViewBuffer`（用户提供的 2026 版）依赖引擎内部符号 `dataview_is_oob`、
`JSTypedArray`、`JS_CLASS_DATAVIEW`，只能在 quickjs.c 内部使用；jsrt 模块层链接的是
预编译静态库，拿不到这些内部结构，也无法调用一个引擎根本未导出的函数。
**为它改引擎源码并重编两个平台库的风险远大于收益，不采用。**

## 二、可利用点 1：`JS_IsDataView` 替换手写判定（精简 + 正确性）

旧 `jsrt_get_dataview_buffer` 用约 40 行手写代码：

```c
global = JS_GetGlobalObject(ctx);
dv_ctor = JS_GetPropertyStr(ctx, global, "DataView");   // 可被 monkey-patch
is_dv = JS_IsInstanceOf(ctx, value, dv_ctor);           // 走原型链/跨 realm 失效
```

问题：
- 依赖全局 `DataView` 构造器，被 `globalThis.DataView = ...` 替换后误判；
- 跨 realm 的 DataView 判不出来；
- 多次属性查找 + IsInstanceOf 走原型链，比 class_id 判定慢。

引擎原生 `JS_IsDataView` 是纯 `class_id == JS_CLASS_DATAVIEW` 判定，无副作用、不受
全局污染、跨 realm 正确。替换为 1 行 guard：

```c
if (!JS_IsDataView(value)) return -1;
```

配套补齐 `JS_ToInt64` 返回值检查与异常清理（原代码未检查，失败会残留异常）。

**A/B 实测证据**：同一测试脚本
- 基线（HEAD 未修改）：`FAIL: DataView detected after global.DataView patched`
- 优化版：`pass=8 fail=0`

## 三、可利用点 2：无副作用类型 guard（修复同类异常残留 bug）

njs 的 `qjs_to_bytes`/`qjs_typed_array_data` 严格先用 `JS_IsXxx` 判定再取值。
对照发现 jsrt 的 `jsrt_to_bytes` 在 cat 源修复轮已按此改造，但 **`jsrt_typed_array_data`
仍是裸调**（第 155/183 行），且被 60+ 处 crypto/zlib/fs 调用：

```c
ab = JS_GetTypedArrayBuffer(ctx, value, ...);   // 非 TypedArray -> 抛 TypeError 残留
data->start = JS_GetArrayBuffer(ctx, &data->length, value);  // 非 AB -> 抛残留
```

这与 catvod `ArrayBuffer object expected` 是**完全同类**的异常残留隐患（turbo11/NG 的
`JS_GetArrayBuffer` 类型不匹配会抛异常并残留在 ctx，污染后续无关操作）。

修复：`jsrt_typed_array_data` 全程无副作用 guard；并统一抽象出
`jsrt_array_buffer_data()` 探测 helper（调用 `JS_GetArrayBuffer` 后清理异常）。

### 一个必须避开的坑：SAB 语义回归

`JS_IsArrayBuffer` 只匹配 `JS_CLASS_ARRAY_BUFFER`，**不匹配** `SHARED_ARRAY_BUFFER`；
但 `JS_GetArrayBuffer` 两者都接受。若简单用 `JS_IsArrayBuffer` 做 guard，会丢失
SharedArrayBuffer 输入（行为回归）。引擎又不导出 `JS_IsSharedArrayBuffer`。

解法：用 `jsrt_array_buffer_data()` —— 直接 `JS_GetArrayBuffer` 探测（兼容 AB+SAB），
仅在返回 NULL 时 `JS_FreeValue(ctx, JS_GetException(ctx))` 清掉错误类型的 TypeError。
既保留 SAB 支持，又消除异常残留。`jsrt_to_bytes` 的 AB 分支同样改用此 helper。

## 四、验证结果

| 项目 | 结果 |
| --- | --- |
| jsutils 正确性（String/TypedArray/DataView byteOffset/ArrayBuffer） | 8/8 通过 |
| monkey-patch global.DataView 后 DataView 仍正确 | 基线 FAIL → 优化版 PASS |
| gzipSync/crypto 错误类型 300+ 次探测后 JSON 正常 | 4/4 通过 |
| drpy-node catvod 批量 24 源 | ENGINE_500=1（源自身缺 music.db，非 ArrayBuffer 问题），ENGINE_CRASH=0，服务存活 |
| 关键 cat 源（猫测试/河南电视代理） | HTTP 200 OK_OK |
| ASAN 泄漏 A/B（优化版 vs 基线） | 完全一致 16687B/19 allocs，零新增 |
| ASAN 500 轮压力 | 14817B/19 allocs，不随迭代增长，无 UAF/double-free/越界 |

## 五、改动文件

- `src/util/jsutils.c`（唯一源码改动）
- `docs/JSUTILS-NJS-BORROW-REPORT.md`（本文档）

Dart/Flutter 上游合并层、引擎源码、其他模块均未改动。
