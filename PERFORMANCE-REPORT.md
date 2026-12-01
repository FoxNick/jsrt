# 引擎替换与性能比较报告

**日期**：2026-11-30
**环境**：Ubuntu 22.04 / x86-64（GCC 13.3, CMake 3.28, Ninja 1.11）
**被测对象**：
- **Bellard 引擎**（替换前）：qjs_ultra / Bellard QuickJS `2026-06-04+master-19d6bd8`，C 解释器
- **Turbo 引擎**（替换后）：FoxNick/quickjs-turbo（`github.com/FoxNick/quickjs-turbo`），QuickJS-NG 0.17.0 + 原生汇编 VM

---

## 1. 结论摘要

| 维度 | 结果 |
|---|---|
| 引擎谱系 | Bellard → QuickJS-NG 0.17.0（跨谱系替换） |
| 编译可用性 | x86-64 / Android arm64 均编译通过 |
| 功能一致性 | Node 核心 + 计算输出逐字节一致（17/17 冒烟 + EQUIV 校验） |
| **整体性能（x86 端到端）** | **1.74×**（1.53s → 0.88s） |
| **JSON 密集** | **约 3.0×** |
| arm64 加速 | 受限于后端：当前用 PORTABLE(C) 后端，与 Bellard 相当；汇编 VM 后端为 Linux/glibc 专用，Android 未适配 |

---

## 2. 替换可行性分析

### 2.1 谱系差异
当前引擎是 Bellard 谱系（带大量内存安全修复），Turbo 是 QuickJS-NG 0.17.0 + 汇编 VM。
两者**不是同一引擎的不同版本**，而是两条独立演进的分支。

### 2.2 ABI 兼容性（关键）
幸运的是两者 JSValue 内存布局一致（64 位下均为 tagged pointer，低 4 位 tag、指针 `& ~0xf`），
这是 Turbo "100% quickjs.h drop-in" 承诺的基础。jsrt 使用的 194 个 API 中仅 4 类签名差异，
均可通过兼容层桥接，无需改动业务逻辑。

### 2.3 API 兼容层
新增 `deps/quickjs-turbo/include/quickjs-compat.{h,c}`，处理：
- `JS_StrictEq`/`JS_SameValue` → `JS_IsStrictEqual`/`JS_IsSameValue`
- `JS_IsArray(ctx,v)`/`JS_IsError(ctx,v)`/`JS_IsBigInt(ctx,v)` → 单参数版
- `JS_NewClassID(&id)` → 保存当前 rt 后转调 `JS_NewClassID(rt,&id)`
- `JS_NewArrayBuffer` 的 realloc 回调适配
- `JS_ThrowEvalError`/`JS_IsTypedArray` 补实现
- 中断处理器 `JSRuntime*` → `JSContext*` 签名

---

## 3. 性能对比方法

为公平对比，采用**同一个 C harness** 分别链接两个引擎库，执行**同一份 JS 基准脚本**，
唯一变量是引擎。墙钟用 `CLOCK_MONOTONIC`，JS 内部用 `Date.now()`，两引擎结果同构（校验值一致）。

基准覆盖 9 类负载：递归函数调用、深递归、数值循环、数组、字符串、对象属性、正则、JSON、闭包。

---

## 4. 性能数据

### 4.1 引擎级墙钟（harness，5 轮，毫秒；已剔除首次冷启动）

| 轮次 | Bellard | Turbo 汇编 VM |
|---|---:|---:|
| 1 | 3294 | 1783 |
| 2 | 2043 | 922 |
| 3 | 1572 | 976 |
| 4 | 1568 | 887 |
| 5 | 1533 | 885 |
| **稳定中位** | **1568** | **922** |

稳定态加速比：**约 1.70×**。

### 4.2 jsrt 端到端墙钟（含 Node 模块层，重负载基准，5 轮，秒）

| 轮次 | Bellard | Turbo |
|---|---:|---:|
| 1 | 1.53 | 0.88 |
| 2 | 1.52 | 0.87 |
| 3 | 1.59 | 0.88 |
| 4 | 1.53 | 0.88 |
| 5 | 1.53 | 0.89 |
| **中位** | **1.53** | **0.88** |

端到端加速比：**1.74×**。

### 4.3 分项性能（harness 3 轮中位数）

| 负载 | Bellard | Turbo 汇编 | 加速比 | 说明 |
|---|---:|---:|---:|---|
| fib27（递归调用） | 14 ms | 15 ms | 0.93× | 基本持平（栈帧开销主导） |
| deeprec（深递归） | <1 ms | <1 ms | — | 太短不可比 |
| numloop（数值循环） | 40 ms | 26 ms | **1.54×** | 寄存器 VM 优势 |
| array（数组+排序） | 75 ms | 91 ms | 0.82× | Turbo 略慢（排序回调路径） |
| string（字符串拼接） | 5 ms | 6 ms | 0.83× | 基本持平 |
| object（属性访问） | 50 ms | 36 ms | **1.39×** | Property IC 生效 |
| regexp（正则） | 146 ms | 95 ms | **1.54×** | 零 JIT RegExp 优势 |
| json（序列化/解析） | 460 ms | 153 ms | **3.01×** | 提升最显著 |
| closure（闭包/高阶） | 27 ms | 20 ms | **1.35×** | — |

### 4.4 后端差异（x86，同一 harness）

| 后端 | 墙钟 | 相对 Bellard |
|---|---:|---:|
| Bellard C 解释器 | ~1530 ms | 1.00× |
| Turbo PORTABLE（纯 C） | ~1485 ms | 1.03× |
| Turbo LINUX_X86_64（汇编 VM） | ~885 ms | **1.73×** |

**结论**：Turbo 的性能优势几乎全部来自原生汇编 VM；PORTABLE 后端仅与 Bellard 持平。

---

## 5. 功能正确性验证

### 5.1 综合冒烟（17/17 通过）
基础运算、JSON、process/env、Buffer（from/toString/concat）、require(fs/path/crypto)、
MD5、URL、TextEncoder、Promise、setTimeout 全部通过。

### 5.2 功能一致性（逐字节相同）
```
Bellard: EQUIV fib20=6765|md5=6211767b8c0856a55733f93f368d0ff3|b64=aGVsbG/kuJbnlYw=|url=/p|sum=499999500000|sort=1,1,2,3,4,5,6,9|env=set
Turbo:   EQUIV fib20=6765|md5=6211767b8c0856a55733f93f368d0ff3|b64=aGVsbG/kuJbnlYw=|url=/p|sum=499999500000|sort=1,1,2,3,4,5,6,9|env=set
```

### 5.3 ESM 模块加载
drpy-core-lite.min.js（692KB）通过 ESM loader 正常加载，导出类型与 Bellard 完全一致。

---

## 6. 平台落地状态

| 平台 | 引擎后端 | 二进制 | 状态 |
|---|---|---|---|
| x86-64 | LINUX_X86_64 汇编 VM | `jsrt-turbo-x86/jsrt` | ✅ 编译+功能+性能全通过 |
| Android arm64 | PORTABLE(C) | `jsrt-arm64-turbo`（6.5MB） | ✅ 编译通过、符号/依赖校验通过；真机需在设备侧复验 |

**arm64 说明**：Turbo 的 LINUX_AARCH64 汇编 VM 依赖 Linux/glibc 私有 ABI（TLS/结构偏移），
Android 使用 bionic，未获官方支持，强行启用有真机崩溃风险。因此 arm64 采用 PORTABLE(C) 后端，
保证功能与稳定性，但**不享受汇编 VM 加速**。若后续需要在 arm64 获得加速，需针对 bionic 适配汇编 VM。

---

## 7. 交付物

- `jsrt-arm64-turbo` —— Android arm64 独立二进制（6.5MB）
- `jsrt-source-turbo.tar.gz` —— 完整源码（含 turbo 引擎源码、头文件、两平台预编译库、兼容层）
- `README-TURBO.md` —— 构建与适配说明
- 本报告

---

## 8. 建议

1. **x86-64 场景**：直接使用汇编 VM 版，可获 ~1.7× 整体提速，JSON 密集场景 ~3×。
2. **Android arm64 场景**：当前 PORTABLE 版功能完整但无性能优势；若性能优先，需专项适配 bionic 汇编 VM。
3. **稳定性**：Turbo 是 NG 谱系，不包含原 Bellard 引擎上的内存安全补丁；上线前建议做一轮真机长稳测试。
