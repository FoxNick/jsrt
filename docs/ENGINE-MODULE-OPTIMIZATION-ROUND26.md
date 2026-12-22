# Round 26：语法语义兼容性收官（shebang / sourcemap / package.json type）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。

## 本轮覆盖（全部通过，无新增 bug）

- **shebang 行** `#!/usr/bin/env node`：CJS 与 ESM 文件均能正确跳过首行解析 ✓
- **sourceMappingURL 尾注释**：行注释 `//# sourceMappingURL=` 与块注释 `/*# ... */` 均正确忽略 ✓
- **package.json type 字段**：
  - `type=module` 下 `.js` 按 ESM、`.cjs` 按 CJS ✓
  - `type=commonjs` 下 `.js` 按 CJS、`.mjs` 按 ESM ✓
- 严格模式 `"use strict"` 在文件顶部被正确识别/忽略为指令 ✓

## 语法语义兼容性审计总结（R23-R26）

构造 40+ 个 Node 编译产物样本（Babel/TypeScript/webpack/ES5/CJS/ESM），发现并修复 3 个真实 C 层 bug：

| 轮次 | bug | 修复 |
|---|---|---|
| R23 | 动态 `import()` 被误判为 ESM | content_analyzer 移除 `import(` 的 ESM 判据 |
| R23 | `createRequire` 对 undefined 取属性崩溃 | module_api 加 global.module 存在性判断 |
| R24 | `__esModule` CJS import 的 default 取错 | esm_loader wrapper 按 `__esModule` 取 `exports.default` |

确认兼容的模式（无需修改）：Babel CJS/TS 输出、`_interopRequireDefault`、`_asyncToGenerator`、`_toConsumableArray`、Symbol 计算属性、ES5 class/getter/严格模式 arguments、webpack UMD、CJS 循环引用/重赋值/别名、ESM `export *`/reexport/import.meta/class/mixed exports、primitive/array/null module.exports、动态 import Promise、shebang、sourceMappingURL、package.json type。

观察项（deps/QuickJS-Turbo 引擎层，非 jsrt 源码，合法 Babel 产物不触发，不处理）：严格模式下 `with`/`delete 变量`/八进制/重复参数/eval 隔离未报 SyntaxError。

## 验证
- 16 组行为脚本 + 全部语法样本（syntax_test/2/3/4、babel2、pkgtype、createrequire、strict 等）+ GC 压力，glibc 双平台全绿。
- Android 静态/Bionic 双二进制（R24 部署版 md5 `6ae35ed2…`/`fa2e1008…`）已含全部修复。

## 交付
本轮无新增源码改动。文档 `docs/ENGINE-MODULE-OPTIMIZATION-ROUND26.md`。
