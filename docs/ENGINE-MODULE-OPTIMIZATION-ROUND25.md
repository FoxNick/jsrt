# Round 25：Node 编译产物语法语义审计收官

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。
> 本轮聚焦：`export *`、`primitive module.exports`、动态 import、严格模式语法边界。

## 覆盖并确认兼容

全部通过（无需修改）：
- `export * from './base'` 星号重导出（含混合 named export）✓
- `module.exports` 为 primitive/string/array/null/bool 时 import default 正确 ✓
- 动态 `import()` 返回 Promise、namespace 含正确导出 ✓
- `__esModule` 标记不泄漏为 named export ✓
- Babel `_asyncToGenerator` / `_toConsumableArray` / `_interopRequireDefault` / Symbol 计算属性 ✓
- ES5 class / getter / 严格模式 arguments / Function.bind / Array 方法 / Promise 链 ✓
- CommonJS 循环引用 / module.exports 重赋值 / exports 别名 / 条件导出 ✓

## 观察项（不改，均在 deps/QuickJS-Turbo 引擎层）

严格模式 `"use strict"` 下 QuickJS-Turbo 未对以下非法语法报 SyntaxError（Node 会拒绝）：
- `with` 语句（strict_with：静默执行）
- `delete <变量>`（strict_delete_var：静默执行）
- 八进制字面量 `010`（strict_octal：静默解析为 8）
- 重复函数参数 `function f(a,a)`（strict_dup_param：静默接受）
- `eval("x=2")` 在严格模式下改变了外层变量（应隔离）

这些属于引擎解析器语义（deps/quickjs-turbo），不在 jsrt 源码范围；且**合法 Babel/TS 编译产物不会生成这些语法**（Babel 输出严格遵守严格模式），因此对"Node 编译产物兼容性"无实际影响。改动引擎解析器风险极高，按铁律不处理。

## 交付

本轮无新增源码改动（R23/R24 已修复 3 个真实 C 层 bug：动态 import 格式检测、createRequire ESM guard、__esModule default interop）。文档固化审计结论。
二进制沿用 R24 部署版。
