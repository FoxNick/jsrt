# Round 23：语法语义兼容性审计（Node 编译产物 ES5/CJS/ESM）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。
> 本轮聚焦：Node 编译产物（Babel/TypeScript/webpack ES5 输出）能否被 jsrt 正确解析、检测格式与加载。

## 方法

构造 20 个典型编译产物样本（Babel CJS/TS 输出、动态 import、UMD、ES5 class/getter/严格模式、ESM class/reexport/import.meta、CJS 循环引用/重赋值/exports 别名），分别用 require 与 import 加载，对比 Node 语义。

## 发现并修复（2 个真实 C 层 bug）

### 1. 动态 `import()` 被误判为 ESM（格式检测）
`src/module/detector/content_analyzer.c`：内容分析器把 `import(` 当作静态 ESM 标记（原判据 `next == '('`）。
- 后果：含动态 import 的 CJS 文件（Babel lazy chunk、webpack 异步加载）被判为 ESM，用 ESM 加载器执行 → `exports is not defined` / `module is not defined`。
- 修复：动态 import 表达式在 CJS 与 ESM 中都合法，从 ESM 判据中移除；只有静态 import（`import x`/`import {`/`import *`/`import '...'`）才算 ESM。
- 验证：`cjs_dynamic_import.js`、`mixed_import_cjs.js` 用 import 加载由 ERR → OK（`default,promise`），require 路径不变。

### 2. `module.createRequire()` 对 undefined 取属性崩溃
`src/node/module/module_api.c`：`jsrt_module_createRequire()` 无条件 `JS_GetPropertyStr(ctx, module_ns, "Module")`，当全局 `module` 不存在（纯 ESM 入口）时对 undefined 取属性抛 "cannot read property 'Module' of undefined"。
- 修复：先判断 `module_ns` 非 undefined/null 再取 `Module`；require 本体已可用，仅跳过可选的 resolve/cache/extensions 增强。
- 验证：`createRequire(import.meta.url)` 与 `createRequire('file://...')` 两种 Node 标准用法均 OK（返回 function，能 require 内建模块，require.resolve 可用）。

## 覆盖并确认兼容的模式（无需修改）

- Babel/TS CJS 产物：`"use strict"` + `Object.defineProperty(exports,"__esModule",...)` + `exports.foo` ✓
- Babel interop `_interopRequireDefault`（依赖存在时）✓
- webpack UMD 包装 `(function(root,factory){...})(this,...)` ✓
- ES5 class（function+prototype）、getter/setter、严格模式 arguments、Function.bind、Array 方法、Object.create(null) ✓
- ESM class / named+default 混合导出 / re-export / import.meta.url（file:// 格式正确）✓
- CJS module.exports 重赋值、exports 别名、循环引用、条件导出 ✓
- 注释/字符串中的 import/export/require 关键字不误触发检测 ✓

## 未纳入修改的观察项

- `arguments.callee` 在非严格模式报 "invalid property access"：属 QuickJS-Turbo 引擎层语义（deps/），不在 jsrt 源码范围，且现代 Node 严格模式同样禁用，改动风险高，暂不处理。

## 验证
- glibc 审计构建全量重编 0 error；16 组行为脚本 + 语法样本 + createRequire + GC 压力全绿。
- Android 静态/Bionic 双二进制重编部署（static md5 `980baf9c…`、bionic `7b2359ac…`），语法样本与 createRequire 在 Android 上同样通过。
- Nodecat 端到端（静态二进制）：启动正常、三源有数据、退出无崩溃。

## 交付
- 源码 2 文件：`src/module/detector/content_analyzer.c`、`src/node/module/module_api.c`。
- 双二进制已部署 `dist/android-arm64/` 与 `/sdcard/jsrt-dist/`。
