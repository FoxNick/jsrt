# 引擎级 JS_GetDataViewBuffer 移植与 jsutils 全面原生化

> 触发：用户提供 quickjs-ng 2026 版 `JS_GetDataViewBuffer` / `JS_IsArrayBuffer`（含 SAB）/
> `JS_IsTypedArray` / `JS_GetUint8Array` / `JS_NewUint8Array` 实现，要求"结合引擎修改"用起来。
> 上一轮在"引擎库不可动"前提下判定 `JS_GetDataViewBuffer` 不可用；本轮用户明确授权改引擎，
> 故完整移植并重编两平台库。铁律全程保持。

## 一、引擎源码改动

### 1. `JS_IsArrayBuffer` 覆盖 SharedArrayBuffer

```c
bool JS_IsArrayBuffer(JSValueConst obj) {
    return JS_GetClassID(obj) == JS_CLASS_ARRAY_BUFFER ||
           JS_GetClassID(obj) == JS_CLASS_SHARED_ARRAY_BUFFER;
}
```

与 `JS_GetArrayBuffer`（本就接受 AB+SAB）对齐，消除了"guard 漏 SAB"的语义分歧。

### 2. 新增 `JS_GetDataViewBuffer`

在 `dataview_is_oob()` 定义之后插入（用户提供的 2026 实现，适配项目宏）：

```c
JSValue JS_GetDataViewBuffer(JSContext *ctx, JSValueConst obj,
                             size_t *pbyte_offset, size_t *pbyte_length,
                             size_t *pbytes_per_element) {
    JSObject *p; JSTypedArray *ta;
    if (JS_VALUE_GET_TAG(obj) != JS_TAG_OBJECT) { JS_ThrowTypeError(ctx, "not a DataView"); return JS_EXCEPTION; }
    p = JS_VALUE_GET_OBJ(obj);
    if (p->class_id != JS_CLASS_DATAVIEW) { JS_ThrowTypeError(ctx, "not a DataView"); return JS_EXCEPTION; }
    if (dataview_is_oob(p)) return JS_ThrowTypeErrorDetachedArrayBuffer(ctx);
    ta = p->u.typed_array;
    if (pbyte_offset) *pbyte_offset = ta->offset;
    if (pbyte_length) *pbyte_length = ta->length;
    if (pbytes_per_element) *pbytes_per_element = 1;
    return js_dup(JS_MKPTR(JS_TAG_OBJECT, ta->buffer));
}
```

自带 detached/OOB 检查——这是手写属性读取做不到的引擎级能力。

### 3. 头文件声明

`include/quickjs.h` 与 `source/quickjs.h` 均补 `JS_GetDataViewBuffer` 声明。

## 二、turbo codegen SHA 链（关键工程点）

quickjs-turbo 的 native VM 后端用一套严格的 SHA 绑定防止上游源码被意外改动。
改动 quickjs.c/.h 后必须同步刷新以下绑定，否则 configure/codegen 直接报错：

| 层 | 文件 | 处理 |
|---|---|---|
| upstream pin | `cmake/QuickJSUpstreamPin.cmake` | 更新 quickjs.c/.h 的 SHA |
| backport 输入 | `tools/common/backports/backport-core.py` (`SOURCE_SHA256`) | 更新 |
| wire 生成物 | `src/common/wire/wire.c` | 用 `generate-wire.py` 重新生成（仅头部 SHA 注释变） |
| ABI 输入指纹 | 19 个 `src/{arm64,x86,common}/**/abi/*.json` 的 `source_sha256` | 批量更新为新 SHA |
| fast-vm owner | `src/arm64/linux/abi/fast-vm.json` 的 `source_owners.quickjs.h` | 更新 |
| constructor owner | `src/arm64/linux/abi/constructors.json` 的 `bellard_backports.py` | 更新文件自身 SHA |

全部刷新后，两平台 codegen 正常重测 ABI（x86: 180 constants/20 bitfields；arm64 同步），
证明新增普通 API 函数不改变任何结构体布局。

arm64 codegen 全量重生成还暴露一个既有脆弱点：`quickjs-linux-numeric.h` 中
`bigint_done:` 标签后紧跟声明，clang 严格模式报 "expected expression"。按项目惯例
在构建目录生成物里给 label 加空语句 `;` 修复（仅生成物，未改源码语义）。

## 三、两个平台引擎库重编

| 平台 | 构建目录 | 配置 | 结果 |
|---|---|---|---|
| x86_64 | `/tmp/turbo11-x86-libc` | `QJS_BUILD_LIBC=ON`, `LINUX_X86_64` | BUILD=0 |
| arm64 | `/tmp/turbo11-build-android-arm64` | `ANDROID_ARM64`, NDK r26c Bionic | BUILD=0 |

**x86 库符号对比（vs 旧库）**：零丢失，仅新增 `JS_GetDataViewBuffer`；
`js_std_dump_error` 等 quickjs-libc 符号保持原生可用（用对 LIBC=ON 的目录）。

## 四、jsutils 全面原生化

- `jsrt_get_dataview_buffer`：从手写 "3 次属性读取 + 2 次 ToInt64 + 异常清理"（约 35 行）
  简化为 "JS_IsDataView guard + 一次 JS_GetDataViewBuffer"（约 8 行），自带 OOB 检查。
- `jsrt_array_buffer_data`：因 `JS_IsArrayBuffer` 现含 SAB，改回无副作用 guard 模式
  （贴合 njs），去掉上一版的"调用后清异常"探测，更简洁。

`JS_IsTypedArray`/`JS_GetUint8Array`/`JS_NewUint8Array` 项目源码已存在且签名一致，
无需重复移植；`jsrt_compat_is_typed_array` 宏保持不动（等价于原生 `JS_IsTypedArray`）。

## 五、验证结果

| 项目 | 结果 |
|---|---|
| jsutils 正确性（String/TypedArray/DataView byteOffset/AB） | 8/8 |
| monkey-patch global.DataView 后 DataView 仍正确 | PASS |
| gzipSync/crypto 错误类型 300+ 次探测后 JSON 正常 | 4/4 |
| DataView detached（structuredClone transfer）安全路径 | 5/5，无崩溃、无污染 |
| 500 轮压力（btoa/DataView/错误探测） | STRESS_OK，不增长 |
| drpy-node catvod 24 源 | ENGINE_500=1（源自身缺 music.db），CRASH=0，服务存活 |
| 关键 cat 源（猫测试/河南电视代理） | HTTP 200 OK_OK |
| ASAN 泄漏 A/B | 16687B/19、15527B/19 与基线完全一致，零新增；无 UAF/double-free |

## 六、改动文件

引擎：`source/quickjs.c`, `source/quickjs.h`, `include/quickjs.h`,
`lib/x86_64/libqjs.a`, 以及 codegen SHA 链相关 JSON/py/wire.c（见上表）。
jsrt：`src/util/jsutils.c`, 本文档。

Dart/Flutter 上游合并层、其他 jsrt 模块未改动。
