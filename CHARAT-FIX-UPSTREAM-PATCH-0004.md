# jsrt-turbo 字符键 atom Bug —— 升级为官方补丁 0004（快速路径保留）

日期：2026-12-01

## 1. 本次变更（按用户要求）

用户提供了 turbo 上游的针对性修复补丁 `0004-fix-vm-resolve-numeric-string-object-keys-returning-undefined.patch`，要求**用这个补丁解决、不关闭字符串键快速路径**。

据此做了三件事：

1. **撤销上一版的 C 层 kill switch**：删除 `src/main.c` 中 `main()` 开头的 `setenv("QJS_DISABLE_STRING_KEY_FAST","1",0)`，删除 `src/runtime.c` 中相关说明。快速路径不再被强制关闭。
2. **应用官方补丁 0004 并重编引擎库**：补丁打到 arm64 / x86_64 两个 turbo 源码树的 `vm/src/common/property/string-key-lookup.inc`，重编出新的 `libqjs.a`，替换 `deps/quickjs-turbo/lib/{arm64,x86_64}/`。
3. **重编 arm64 jsrt**：用新库 + 无 kill switch 的源码重新链接，产出交付二进制。

JS 项目（drpy-node）保持零改动。

## 2. 补丁原理（为什么不用关快速路径）

上一版的做法是"绕开"：设置 `QJS_DISABLE_STRING_KEY_FAST`，让 `js_try_get_property_string()` 直接返回 false，所有字符串键回退到标准 atom 路径。正确但牺牲了快速路径。

补丁 0004 是"根治"——修正快速路径本身的错误：

### 2.1 Bug 本体

turbo 注入的"无 atom 字符串键快速查找"（`js_try_get_property_string` / `js_find_existing_string_atom`）有两个缺陷：

- `js_find_existing_string_atom()` 在 `atom_type == JS_ATOM_TYPE_STRING` 时**提前返回字符串 atom**，跳过数字串检测。`charAt(0)` / `s[0]` / `fromCharCode()` 产生的单字符数字串（JSString 由 `js_new_string_char` 创建）会被 intern 成普通字符串 atom，而对象字面量 `{'0':...}` 用的是 **tagged-int atom**（`__JS_AtomFromUInt32`）。两者不一致 → 查找 miss → undefined。
- `js_try_get_property_string()` 在 `may_num` 分支只认 Array 的 fast element，普通对象直接 `return false`，没有去查 tagged-int atom 对应的 shape 属性。

### 2.2 补丁修正（41 行新增 / 11 行删除）

1. **数字串检测提前**：`js_find_existing_string_atom()` 把数字串判定移到 `atom_type` 早退之前，无论字符串是普通 atom 还是原始 JSString，只要是合法数字串且 `n <= JS_ATOM_MAX_INT`，统一返回 `__JS_AtomFromUInt32(n)`（tagged-int atom），保证两种表示一致。
2. **get 快路径补查 tagged-int**：`js_try_get_property_string()` 在 `may_num` 分支新增——对非 exotic 普通对象，用算出的 atom 直接 `find_own_property()` 命中则返回值。
3. **has 快路径同样处理**：`js_try_has_property_string()` 对 `may_num` 分支用 tagged-int atom 查 own property。

效果：数字串键在快速路径内就能被正确解析，**不再需要关闭快速路径**，性能与正确性兼得。

## 3. 验证结果

### 3.1 引擎库层（x86_64 + arm64，均不设 kill switch）

| 访问方式 | 修复前 | 修复后（补丁库） |
|---|---|---|
| `o['0']` | ZERO | ZERO ✓ |
| `o[s.charAt(0)]` | **undefined** | ZERO ✓ |
| `o[s[0]]` | **undefined** | ZERO ✓ |
| `o[String.fromCharCode(48)]` | **undefined** | ZERO ✓ |
| `o['1'.charAt(0)]` | ONE（部分正常） | ONE ✓ |
| `o['/'.charAt(0)]` | SLASH | SLASH ✓ |

arm64 库用 QEMU 验证，与 x86_64 完全一致。

### 3.2 快速路径保持开启（关键）

- 引擎库内 `js_try_get_property_string` 符号仍存在（快速路径代码在）。
- `src/main.c` 中 `QJS_DISABLE_STRING_KEY_FAST` setenv 调用为 **0 处**（应用层不再强制关闭）。
- 二进制内残留的 `QJS_DISABLE_STRING_KEY_FAST` 字符串是引擎自带的 getenv 开关分支（保留可切换能力），并非应用层触发。
- 运行时**未设置**任何环境变量，atom bug 已修复 → 证明补丁在快速路径开启状态下生效。

### 3.3 端到端 drpy-node 启动（arm64 + QEMU）

- `FST_ERR_PLUGIN_TIMEOUT`：**0**
- `🚀 Server started in 1373.10ms`
- TLS 段对齐 `R 0x40`（满足真机 Bionic TLS 要求）
- turbo native VM 特征（`JS_FrameAArch64`）11 个，后端完好

### 3.4 构建说明

arm64 增量重编时，backport 重新生成的 `quickjs-linux-numeric.h` 出现一个与补丁无关的 codegen 语法问题（标签 `bigint_done:` 后直接声明变量，C11 严格模式报错），已在该生成文件中补一个空语句解决；不影响补丁逻辑，也不产生内存/行为风险。

## 4. 交付物

- `jsrt-turbo-clean`：重编后的 arm64 二进制，含官方补丁 0004，快速路径开启，无 kill switch，JS 项目零改动。
- 引擎库：`deps/quickjs-turbo/lib/{arm64,x86_64}/libqjs.a`（补丁版，原库备份为 `.bak-nopatch`）。
- 本报告。

## 5. 部署

真机用新 `jsrt-turbo-clean` 替换 `bin/jsrt` 即可。无需设置任何环境变量，无需改动 drpy-node。快速路径正常开启，atom bug 已从引擎层根治。
