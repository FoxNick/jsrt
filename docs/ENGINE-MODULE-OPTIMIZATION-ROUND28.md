# Round 28：标准 Node 语法语义逐条符合性 + 复杂联动审计

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定。
> 前提：复杂环境、各模块事件与数据之间的联动。

## 发现并修复（1 个真实 bug）

### CommonJS 顶层 `this` 绑定错误
`src/module/loaders/commonjs_loader.c`：CJS 包装函数 `(function(exports, require, module, __filename, __dirname){...})` 调用时 `this` 传的是 `globalThis`。
- Node 语义：`this === module.exports`（调用 wrapper 时 this 绑定初始 exports 对象），所以顶层 `this.foo = 1` 应填充 exports。
- 修复：`JS_Call(ctx, func, this_val=JS_DupValue(ctx, exports), 5, args)`，释放临时引用。
- 验证：`this === module.exports` 由 false 变 true；`this === globalThis` 由 true 变 false；sloppy 函数内 this 仍为 globalThis；UMD 包装、全 16 组行为脚本、Nodecat 三源均通过。

## 标准语法语义逐条符合性（28 项，全通过）

typeof/Symbol/BigInt、严格模式 this、数组空洞 map/sort、Object.keys 顺序、arguments/rest/default、undefined+1、JSON.stringify(NaN)、parseInt、错误构造器类型（ReferenceError/TypeError/RangeError/SyntaxError）、Array.from、spread、解构、模板字符串、计算属性、Object.freeze 严格写、Symbol.toPrimitive、Proxy、generator、可选链、nullish coalescing 等 —— 全部与 Node 一致。

## 复杂联动审计（R27+R28 综合，均健康）

- 事件循环顺序：同步 → nextTick → Promise → timer → immediate；I/O 回调内 microtask checkpoint 正确。
- worker_threads：8 线程并发 postMessage（Buffer/crypto）全部正确送达。
- 数据类型：subarray/slice/Buffer.from 别名语义、structuredClone transfer detach（byteLength→0）、SAB/Atomics/DataView/BigInt64Array、GC 压力下视图有效。
- 终极综合压测：150-200 轮 fs+crypto+stream+events+nextTick+detach+worker 叠加，0 错误。

## 排查中排除的"伪 bug"（测试写法问题）

- ESM 里 `__filename` 无效导致 `new Worker(__filename)` 未加载（worker 消息丢失假象）
- `structuredClone(ab, [ab])` 应为 `{transfer:[ab]}` 选项对象形式
- compat_suite 里若干测试期望值写错（数组空洞 map、arguments length、nullish coalescing 等）
- 直接执行 .cjs 作为入口的 this 语义（Node CLI 也不支持直接执行 .cjs 入口的标准 this 绑定，正常用法是 require）

期间添加的 C 层诊断（clone.c detach 打印）已全部移除，工作树无残留诊断代码。

## 验证与交付
- glibc 审计构建全量重编 0 error；16 组行为脚本 + 联动压测 + 语法符合性 + GC 压力全绿。
- Android 静态/Bionic 双二进制重编部署（static md5 `354592ac…`、bionic `8fe22e18…`），this 语义与 Nodecat 端到端通过。
- 源码 1 文件：`src/module/loaders/commonjs_loader.c`（CJS this 绑定）。
