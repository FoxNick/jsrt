# Round 46：按 capsid 审计方案实施 P0（运行时限额 / 编码合规）与 P1（require 路径缓存）

> 依据 `docs/CAPSID-JSRT-CROSS-AUDIT.md` 的 P0–P3 实施顺序。本轮完成 P0 全部 + P1 的 require 路径缓存。
> 原则：每项都先实测定位真实瓶颈，再改；收益不成立的项目明确跳过并记录。

## 1. P0-1 运行时 JS 堆上限（`src/runtime.c`、`src/runtime.h`）

**审计修正**：capsid 通过 `TJSRunOptions.mem_limit` 限制堆。初查以为 jsrt 栈也无限制，实读引擎源码确认：引擎默认 `rt->stack_size = JS_DEFAULT_STACK_SIZE`（1 MiB），栈溢出经 `js_check_stack_overflow` 转为可捕获的 `RangeError`，**不是崩溃**。真实缺口只有堆：`malloc_limit` 默认为 0（无限）。

**改动**：
- 新增 `JSRT_RuntimeSetMemoryLimit(rt, bytes)` 与 `JSRT_RuntimeApplyMemoryLimitFromEnv(rt)`。
- `JSRT_RuntimeNew()` 在 `JS_NewRuntime()` 之后立即调用环境变量 `JSRT_MAX_HEAP_MB`（单位 MiB）；未设置或为 0 时保持引擎默认（无限），**不改变现有嵌入者的行为**。
- 非法值（`abc`、`12x`、`0`）一律忽略并保持无限，避免误伤。

**实测**：
- `JSRT_MAX_HEAP_MB=32` + 持续分配 4 MiB 字符串 → 引擎抛出可捕获的 `InternalError: out of memory`，**进程存活**（不崩溃）。
- 未设置时同样脚本分配 804 MiB 正常完成 → 默认行为未变。
- `--version` 在 `abc`/`0`/`64` 三种取值下均正常。

## 2. P0-2 TextDecoder 未知编码抛 RangeError（`src/std/encoding.c`）

**缺陷**：jsrt 的 `get_canonical_encoding()` 对**任何**未知标签都回退到 `utf-8`。`new TextDecoder('no-such-encoding')` 不报错，却按 UTF-8 解码——WHATWG Encoding Standard 要求抛 `RangeError`。这是静默的语义错误（capsid 用真实编码表实现，不存在该回退）。

**改动**：`get_canonical_encoding()` 未知标签返回 NULL；`JSRT_TextDecoderConstructor` 收到 NULL 时抛 `RangeError`（消息在释放 CString **之前**构造，避免 use-after-free）。
已知但本运行时未实现解码的标签（gbk/big5/euc-jp 等）**保持原行为**（不抛错、按 UTF-8 替换行为解码），待 P3 补齐解码器。

**实测**：`sem_p0.cjs` 21 项编码标签（utf-8/utf-16le/gbk/gb18030/big5/shift_jis/euc-jp/iso-8859-1/x-user-defined/replacement 等 + 4 个非法标签）→ 21 pass / 0 fail。

## 3. P1 require 路径缓存（`src/module/resolver/symlink_cache.{c,h}` 等 4 文件）

**实测定位**（非猜测）：
- `require()` 命中模块缓存时仍需 ~2.07 ms/次；缓存条目从 1 增到 256 时耗时几乎不变 → **线性扫描不是热点**（原审计报告「O(n) 查找」表述不准确，已更正为：模块缓存本身是哈希表，问题在别处）。
- gprof（3000 次重复 require）显示 `jsrt_load_module` 被调用 3001 次、self-time 20%。
- 定位到 `jsrt_load_module` 的 **Step 2.5 在缓存检查（Step 3）之前**执行 `jsrt_resolve_symlink()` → `realpath()`。
- 独立 C 基准：`realpath("/tmp/r41")` = **395 µs/call**（嵌入式/proot 文件系统），是 require 的主导开销。

**改动**：
- 新增 `JSRT_SymlinkCache`：开放寻址哈希表（2 的幂容量、负载因子 <50%、线性探测、按需扩容、上限 4096 条），键=原始路径，值=realpath 结果。
- `JSRT_ModuleLoader` 新增 `symlink_cache` 字段，随 loader 创建/释放（**per-runtime，不跨 runtime**）。
- `jsrt_load_module` Step 2.5 改为：先查缓存，命中直接复用；未命中才调用 `realpath` 并写入缓存。

**实测**：
- `require` 重复命中（256 个已缓存模块）：**2074019 → 323063 ns/op（-84.6%，6.4×）**；三轮 323063 / 325741 / 317316。
- symlink 语义专项（`sem_symlink.cjs`）：符号链接仍正确解析到 realpath，`__dirname`/`__filename` 与优化前逐项一致。

## 4. 明确跳过 / 更正的项目

- **module_cache 哈希表改造**（原 P1-1）：实测线性扫描占比 <0.5%（n=1 与 n=256 耗时几乎相同），收益不成立，跳过。
- **compile_cache 哈希表**（原 P1-1 另一项）：实读代码确认它是**磁盘缓存**（key→文件路径），查找无内存哈希表；真实开销是每次命中的 2×access + 2×文件读 + 1×stat，属文件系统 I/O，不是 O(n) 扫描。已更正审计报告表述。
- **TextEncoder 标签校验**：WHATWG 规定 TextEncoder **忽略** label 参数，jsrt 现有行为正确，无需改动。

## 5. 验证汇总

- 全量构建通过（新增文件自动纳入 GLOB）。
- `/tmp/r38/reg/` 8 项全量回归：全部与基线逐字节 IDENTICAL。
- `ffi_sem` 13/13；`sem_p0.cjs` 21/21；symlink 专项与基线一致。
