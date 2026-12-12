# string-key：上游方案 vs 本分支定制方案 A/B 结论（2026-12-12）

## 问题

上游 quickjs-turbo 与本分支各有一套 string-key 属性访问加速。到底哪个更好、用哪个？

## 两套方案的关系（先厘清）

属性访问加速在此引擎里分三层：

1. **通用 C string-key**（`vm/src/common/property/string-key-lookup.inc`）
   - `js_try_get_property_string` / `_set` / `_has`，基于 `StrKeySlotCache`（shape+hash → slot）
   - 上游与本分支**逐字节完全一致（0 差异）**
   - 开关：`QJS_DISABLE_STRING_KEY_FAST`
2. **上游 fast-slow op**（`fast-slow-ops.inc` 的 `JS_FastGetArrayElStrObj` / `JS_FastPutArrayElStrObj`）
   - 零 C 帧 TLS cache 查找，上游自带，受 `QJS_DISABLE_STRING_KEY_FAST` 控制
3. **本分支定制的汇编 fast path**（**上游完全没有**）
   - x86 linux `JS_FrameObjectStringKeyStep`、arm64 `QJS_AARCH64_OBJ_STRING_KEY_FAST`、win64 `QJS_WIN64_OBJ_STRING_KEY_FAST`
   - 在 `interp_slow` 的 C 激活里直接调 `js_try_get_property_string`，省掉解释器重建
   - 开关：`QJS_DISABLE_OBJ_STRING_KEY_FAST`

所以真正的选择是：**要不要保留第 3 层（本分支汇编定制）**，第 1、2 层两者共有。

## A/B 实测（Linux x86_64 全静态二进制，同机交替多轮取中位数）

| 配置 | 动态键读 med (R1/R2) | 动态键写 med (R1/R2) |
|---|---|---|
| 本分支全开（汇编+通用C） | 124 / 125 ms | 174 / 174 ms |
| 上游方案（关汇编，只有通用C/fast-slow op） | 126 / 125 ms | 173 / 174 ms |
| 全关基线（无任何 string-key） | 197 / 198 ms | 171 / 173 ms |

负载：1000 键普通对象，`o[k]` 读写各 300 万次，预热后 8 轮取中位数。静态属性 `o.field`（property-IC 主场）三配置一致 ~41ms，作为无关对照。

## 结论

1. **string-key 机制本身价值很大**：动态键读开 vs 全关快 **约 58%**（125ms vs 198ms）。必须保留。
2. **本分支的汇编 fast path 相对上游方案几乎没有增益**：动态键读 124-125ms vs 125-126ms，差异 ≤1-2ms（噪声内）；动态键写两者完全一致（它本就不走汇编读路径）。上游的零 C 帧 fast-slow op 已经覆盖了绝大部分收益，本分支汇编注入只是在 `interp_slow` 里少一次解释器重建，边际收益可忽略。
3. 汇编定制还带来额外成本：三套后端 codegen 注入、与上游 ABI 哈希契约耦合（已导致 Android ARM64 codegen 不兼容，当前 Android 只能用 turbo11 库）、每次上游合并都要三方手动保留。

## 建议

- **动态字符串键 `o[k]` 这类负载**：用**上游方案**（通用 C + fast-slow op）即可，性能与本分支汇编定制持平。本分支汇编层属于低收益、高维护成本的定制。
- 若追求**长期可维护性与跟随上游**：可在后续版本移除本分支汇编 fast path（第 3 层），完全对齐上游 string-key 实现——性能无可观测回退，还能消除 Android codegen 不兼容、简化上游合并。
- 若当前版本**不追求重构**：保留现状也无妨（默认全开即是最优配置），只是这层定制基本不产生实际收益。

一句话：**string-key 要用上游那套就够，本分支多加的汇编 fast path 在本测试里没有可观测收益，属于可以砍掉的冗余定制。**

> 注：本报告结论基于 x86_64；ARM64/Win64 后端机制同构（同样在 interp_slow 调 C helper），预期一致，但本沙箱无法直接运行这两个平台的二进制做实测。

---

## 执行对齐（2026-12-12 下午）

已按建议**移除本分支汇编 string-key fast path，对齐上游**：

- 用上游 HEAD 版本覆盖 5 个注入文件（x86 `string_workers.py`、arm64 `strings.py`/`literals.py`/`prepare_vm.py`、win64 `prepare_win64_native.py`），删除 262 行注入代码
- 保留全部其它本地定制（DataViewBuffer/SHARED_ARRAY_BUFFER、ABI SHA 契约、clang/NDK `_Atomic` 兼容、Android 后端、abi_layout 校验加固）——逐文件核验
- 通用 C string-key（`string-key-lookup.inc` + fast-slow op）完整保留

### 对齐后实测（x86_64 全静态，同一基准）

| 配置 | 动态键读 med |
|---|---|
| 对齐后默认 | 126 ms |
| 对齐后 + `QJS_DISABLE_OBJ_STRING_KEY_FAST=1` | 128 ms（开关已失效，证明汇编层删除干净）|
| 对齐后 + 全关 string-key | 183 ms（证明通用 C 机制仍工作，快 31%）|

对齐前"本分支全开"为 124-125ms → 对齐后 126ms，**无性能回退**（差异在噪声内）。功能冒烟 `ALL_SMOKE_PASS`。

### 各平台重编

4 平台引擎库（x86_64/arm64 glibc 原生 + Win x64/ARM64 portable）与 4 个 jsrt 二进制已重编。汇编 string-key 符号消失，通用 C `js_try_get_property_string` 保留。Linux 双架构全静态冒烟通过、0 NEEDED。

Android arm64：尝试用对齐后 source 重编，上游 codegen 生成的 `quickjs-linux-numeric.h` 仍有既有缺陷（`old_local` 未声明），与本次对齐无关，继续沿用已验证的 turbo11 bionic 库。
