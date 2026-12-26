# Round 55：系统模块面审计——node:test 内置测试运行器 + webcrypto/blob 模块别名

## 一、审计方法

对照 Node 标准内置模块清单（37 项）逐个 `require('node:*')` 探测 + 全局面探测：

- **36/37 已存在**：assert/async_hooks/buffer/child_process/console/constants/crypto/dgram/diagnostics_channel/dns/domain/events/fs/http/http2/https/module/net/os/path/perf_hooks/process/punycode/querystring/readline/repl/stream/string_decoder/timers/tty/url/util/v8/vm/wasi/worker_threads/zlib；
- **真实缺口**：`node:test`（Node 18+ 内置测试运行器，稳定 API）；
- **缺模块别名**：`node:webcrypto`、`node:blob`（Web Crypto 实例与 Blob 构造器已作为 `node:crypto.webcrypto` / `node:buffer.Blob` 与全局存在，仅缺独立模块说明符）；
- 探测中的 `inspector`/`sea`/`expect`/`module_internals` 为 V8/打包器专有，不属兼容范围。

## 二、实施

### 1. node:test 内置测试运行器（`src/node/node_test_js.h` + node_modules.c 注册）

内嵌纯 JS 模块（punycode/util-types 先例，IIFE 返回导出对象），覆盖 Node 核心 surface：

- `test(name, fn)` / `it` 别名，`test.skip` / `test.only` / `test.todo`；
- `describe(name, fn)` 嵌套套件（同步注册闭包），`describe.skip` / `describe.only` / `describe.serial`；
- 作用域钩子 `before` / `after` / `beforeEach` / `afterEach`（按套件链展开，beforeEach 外层→内层，afterEach 逆序）；
- async 测试（await fn）、skip 不执行、only 过滤；
- 顶层测试经零延迟 timer 在脚本尾自动执行（对齐 Node「顶层测试在退出前运行」语义）；
- `run()` 返回 `{ pass, fail, skip, total }` 摘要，失败置 `process.exitCode = 1`；
- TAP 风格输出（✔/✘ 计数行）。

明确不实现（保持最小面）：`mock()`、`timeout` 选项、子进程隔离 runner。

### 2. webcrypto / blob 模块别名（node_modules.c）

`JSRT_InitNodeWebCrypto` / `JSRT_InitNodeBlob`：从已实现的 `node:crypto.webcrypto` / `node:buffer.Blob` 取对象作为模块导出。`require('node:webcrypto').subtle` / `require('node:blob')` 现在与 Node 一致可用。

## 三、验证

- `bench/node-test-runner.cjs`（入库回归资产）：test/describe/it、before/beforeEach/afterEach/after 执行顺序精确断言、async 测试、skip、run() 摘要（total=4 pass=3 skip=1 fail=0）、node:webcrypto.subtle、node:blob——全部通过；
- 8 项回归全 IDENTICAL；ALS 7/7、ALS 方法 8/8、worker-module-surface OK；sem_p0 21/21、sem_scheme 44/44。

## 四、边界

- node:test 为纯 JS 单运行时 runner：不做子进程隔离、不支持 `--test` CLI 模式发现文件（Node 的完整 runner 形态）；mock/timeout 未包含；
- webcrypto/blob 别名复用现有对象，无独立实现。
