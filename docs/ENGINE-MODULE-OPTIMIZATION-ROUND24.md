# Round 24：Node 编译产物 ES5/CJS↔ESM 互操作语义修复

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。
> 本轮聚焦：Babel/TypeScript 编译的 ES5 产物中 `__esModule` 标记的 CJS↔ESM default 互操作。

## 发现并修复

### `__esModule` CJS 被 import 时 default 取错
`src/module/loaders/esm_loader.c`：CJS→ESM wrapper 生成时写死 `export default __cjs;`（整个 module.exports）。
- Node 语义：若 CJS 模块带 `__esModule: true`（Babel/TS 标配）且存在 `exports.default`，则 import 的 `default` 应取 `exports.default`，而非整个导出对象。
- 后果：Babel 编译的模块被 `import` 时，`default` 是 `{named..., default:{...}}` 而非真正的默认导出，导致 `import X from 'babel-module'` 拿到错误对象。
- 修复：wrapper 的 default 改为
  `(__cjs && __cjs.__esModule && Object.prototype.hasOwnProperty.call(__cjs,'default')) ? __cjs.default : __cjs`
  同时扩大 wrapper_size 余量（512→768）。

### 过程中修正的自身失误
初次打补丁时把 C 字符串注释行写成了独立参数（`,` 结尾而非 `\n"` 拼接），导致 snprintf 参数错位、生成 wrapper 语法错误（"unexpected end of string"）。已修正为正确的 C 字符串拼接。

### 排除项
- `fn_cjs.js`（`module.exports = function`）import 的 default 显示 undefined：经单独验证 `typeof esm.default === 'function'` 正确，是测试脚本 `JSON.stringify(function)` 返回 undefined 的显示假象，非引擎 bug。

## 覆盖并确认兼容的 Babel/ES5 模式
- Babel `_asyncToGenerator`（generator→Promise，异步返回 42）✓
- Babel `_toConsumableArray`、`_interopRequireDefault`、Symbol 计算属性 ✓
- ES5 class（function+prototype）、getter/setter、严格模式 arguments、Function.bind、Array 方法 ✓
- Promise 链、webpack UMD、CJS 循环引用/重赋值/exports 别名 ✓
- `__esModule` CJS import default = exports.default ✓（本轮修复）
- 普通 CJS import default = module.exports ✓（保持不变）

## 验证
- glibc 审计构建全量重编 0 error；16 组行为脚本 + 语法样本（syntax_test/2/3）+ createRequire + GC 压力全绿。
- Android 静态/Bionic 双二进制重编部署（static md5 `6ae35ed2…`、bionic `fa2e1008…`），互操作样本在 Android 上同样通过。

## 交付
- 源码 1 文件：`src/module/loaders/esm_loader.c`（CJS→ESM wrapper 的 __esModule default 语义）。
- 双二进制已部署 `dist/android-arm64/` 与 `/sdcard/jsrt-dist/`。
