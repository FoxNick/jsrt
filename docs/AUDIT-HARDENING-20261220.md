# 逐模块逐方法审计加固报告（2026-12-20）

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。
> 基线：`opt/engine-modules` @ `3a022cd`（turbo.4 上游合并后）。

## 方法

1. **全量警告构建**：`-Wall -Wextra -Wshadow -Wcast-qual -Wstrict-prototypes -Wmissing-prototypes
   -Wformat=2 -Wsign-compare -Wfloat-equal -Wlogical-op -Wswitch-default -Wdangling-pointer
   -Wnonnull -Warray-bounds` 全量重建（384 个 target）。从 4118 条警告中筛出**真实缺陷类**
   （use-after-free / double-free / 数组越界 / 函数指针类型不匹配 / 误导缩进），
   忽略 4000+ 条风格类（unused parameter / cast-qual / strict-prototypes）。
2. **逐条核实**：每个候选点读上下文、判定是否可达、是否改变语义，再决定改或否决。
3. **实测验证**：构造针对性用例 + 对抗性 fuzz 输入，新旧引擎输出对比；双平台重编。

## 修复清单（14 文件）

### 崩溃 / 内存安全（P0）

| # | 文件 | 缺陷 | 实测 |
|---|---|---|---|
| 1 | `src/node/node_path.c` | `path.resolve()` 对超长路径 `strcpy(resolved, path)` 到 4096 定长栈数组 → **栈溢出 SIGABRT**。改为堆缓冲 + 按需 realloc | 修复前 `path.resolve('x'.repeat(9000))` 触发 `*** buffer overflow detected ***`；修复后返回 9005 字符，9 组常规用例输出与旧版逐字节一致 |
| 2 | `src/node/node_path.c` | `path.relative()` 同样用 4096 定长栈数组 + 无界 `strcpy/strcat`，绝对路径超长时崩溃。改为堆缓冲 + 边界安全追加 | 修复前 `path.relative('/a'+'a'*9000,'/b')` SIGABRT；修复后正常，9 组常规用例输出一致 |
| 3 | `src/url/parser/url_main_parser.c` | `parse_absolute_url()` 错误路径 **double free**：`scheme` 在前面已 `free`，失败分支又 `free(scheme)` | 删除重复释放，保留注释说明 |
| 4 | `src/node/http/http_server.c` | `createServer` 异常路径 `free(server)` 后 `return server->net_server` → **use-after-free** | 先把异常值存入局部再 free |
| 5 | `src/std/ffi.c` | 回调返回 FLOAT/DOUBLE 时 `*(uintptr_t*)&float_val` 从 4 字节 float 读 8 字节 → **越界读**（`-Warray-bounds`）；DOUBLE 用 `*(uintptr_t*)&` 严格别名违规 | 改用 `memcpy` 按位复制，语义不变 |
| 6 | `src/node/tty/tty_module.c` + `tty.h` | 6 个 WriteStream 方法声明 5 参数（含 `magic`），却以 `(JSCFunction*)` 强转注册到只接受 4 参数的 `JS_NewCFunction` → **函数指针 ABI 不匹配 UB**。这些方法均未使用 `magic` | 去掉 unused `magic` 参数，直接注册，无强转；TTY 方法实测正常 |

### 逻辑 / 语义正确性（P1）

| # | 文件 | 缺陷 | 实测 |
|---|---|---|---|
| 7 | `src/node/crypto/node_crypto_cipher.c` | `js_node_cipher_encode_output` 的 UTF-8 完整性判断：`else expected=1` 后的 `if` 因缩进缺失实际不受 else 控制链约束（误导缩进），逻辑意图与代码不符 | 重排缩进使 `if` 明确属于判定块；多字节 UTF-8 分片 update/final 往返测试通过 |
| 8 | `src/node/child_process/child_process_options.c` | `shell`/`kill_signal` 默认值是字符串字面量，用户提供值来自 `JS_ToCString`，释放时用**指针比较**判断归属 → C 标准未定义行为，可能误释字面量或泄漏 | 改为 `strcmp` 内容比较；spawnSync shell/killSignal 默认与显式路径实测一致 |
| 9 | `src/node/node_https.c` | `BIO_free` 真实签名 `int(BIO*)`，存为 `void(*)(void*)` 再强转 → 函数指针类型不匹配 | 存储类型改为 `int(*)(void*)`，直接赋值无强转 |
| 10 | `src/module/module.c` | `cwd_file[4100]` + `snprintf("%s/__main__.js")` 在长 cwd 下可能截断（`-Wformat-truncation`） | 缓冲区按 `cwd + 1 + 11 + 1` 精确 sizing |

### 代码规范（P2，误导缩进）

- `src/node/node_buffer.c`、`src/node/perf_hooks_ext.c`、`src/node/websocket.c`、
  `src/node/http2/http2_client.c`：单行 `if(...); stmt;` 拆成规范多行，消除 `-Wmisleading-indentation`，
  不改变任何语义。

## 明确否决（论证后不改）

- **数千条 unused-parameter**：QuickJS C 函数签名强制要求 `ctx/this_val/argc/argv`，无法删除，是接口约定非缺陷。
- **cast-qual（990 条）**：绝大多数是把 `const char*` 交给免费函数/引擎 API 的既有模式，逐一改动收益低、回归面大，违背「稳定」铁律。
- **switch-default（107 条）**：枚举已穷举，default 缺失是无害的风格问题。
- **ASan 动态验证**：本 proot 环境 ASan 分配器初始化失败（`sanitizer_allocator_primary64` CHECK），无法运行，故采用静态警告 + 针对性行为测试替代。

## 验证

- 全量重建（arm64 + x86_64 交叉）无 error；目标缺陷类警告从 8 处降为 0。
- 回归测试：`comprehensive_test.mjs`、`sem_test.mjs`（URL/Buffer/crypto/events/timers/clone/USP）、
  `path_test/resolve_test/path_long`、`cipher_test`、`tty_test`、`cp_test`、`gc_stress.mjs` 全通过。
- 对抗性 fuzz：URL/USP/Buffer/crypto/querystring/util/path 各 10+ 组极端输入（空串、NUL、
  10 万字符、超长数字、非法编码）零崩溃。
- 新旧引擎对比：所有常规语义用例输出逐字节一致，仅崩溃路径由 SIGABRT 变为正常返回。

## 结论

本轮修复 **2 个可复现的栈溢出崩溃**、**2 个内存生命周期错误（double-free / use-after-free）**、
**1 个越界读**、**1 个函数指针 ABI UB**，以及若干语义与规范问题。全部按铁律处理：
以引擎/标准 API 为准，改动最小化，行为可验证，稳定优先。
