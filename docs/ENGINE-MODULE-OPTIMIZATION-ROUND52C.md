# Round 52c：sem_scheme 断言标准对齐 + ALS 引擎补丁性能开销实测

## 一、sem_scheme 的 2 个 FAIL：结论为测试断言错误，非引擎偏差

R52/R52b 遗留：`/tmp/r41/sem_scheme.cjs` 有 2 个 FAIL：
- `FAIL invalid scheme "ht\ttp:": Expected function to throw`
- `FAIL invalid scheme "ht\n:": Expected function to throw`

基线二进制同样 2 FAIL，非本轮引入。

### 核对 WHATWG 规范

WHATWG URL Standard 的 scheme 解析前处理为两步：
1. **Remove any leading and trailing C0 control or space from input**（首尾移除 C0 控制或空格，含 U+0020、\v、\f）；
2. **Remove all ASCII tab or newline from input**（**仅**移除 ASCII tab（U+0009）、LF（U+000A）、CR（U+000D））。

因此 `ht\ttp:` / `ht\n:` 中的 tab/LF 在 scheme 解析前被移除，得到合法 scheme `http:` / `ht:`，**不应抛错**——测试断言与标准相反。

### 实测确认（当前二进制逐字符验证）

| 输入 | jsrt 行为 | WHATWG 预期 |
|---|---|---|
| `ht\ttp://x` | `http://x/` | `http://x/` ✓ |
| `ht\n://x` | `ht://x` | `ht://x` ✓ |
| `ht\r://x` | `ht://x` | `ht://x` ✓ |
| `ht tp://x`（空格） | 抛错 | 抛错 ✓（空格不在 tab/newline 移除集内） |
| `ht\vtp://x` / `ht\ftp://x` | 抛错 | 抛错 ✓ |
| `\vhttp://x` / `\fhttp://x`（首尾） | `http://x/` | `http://x/` ✓（首尾 C0/空格移除） |
| `  http://x` / `http://x\n` | `http://x/` | `http://x/` ✓ |

**jsrt（Ada 实现）行为与 WHATWG 完全一致，无引擎偏差。**

### 修正

`/tmp/r41/sem_scheme.cjs` 断言修正：
- `ht\ttp:`、`ht\n:` 从「非法 scheme 断言抛错」改为「合法解析断言」：`ht\ttp://x` → `http:`、`ht\n://x` → `ht:`；
- 保留真正的非法集 `ht tp:` / `h;t:` / `1http:` / `h_:` 的抛错断言。

修正后 **pass=44 fail=0**。修正版作为回归资产入库：`bench/sem-scheme.cjs`（44/44，已验证）。

## 二、ALS 引擎补丁性能开销实测

### 基线构建

`git worktree` 检出 R51（`e28b3ca`）到 `/tmp/jsrt-pre52`，补齐 gitignore 的构建依赖（llhttp 生成文件、zconf.h），指定 arm64 引擎库构建成功。

**基线有效性核验**：`nm` 符号比对——基线库与 ALS 库仅差 `JS_GetAsyncLocalSnapshot` / `JS_SwapAsyncLocalSnapshot` 两个符号（ALS overlay 注入），其余完全一致；基线库无 ALS 符号。

### 测量方法

微基准每泳道 20 轮（含预热），取每文件 min 的中位数；另测进程启动耗时。首轮测量曾出现 200–500% 的伪差异，根因是每文件第 1 轮为巨大离群值（预热/调度噪声）污染 5 轮中位数，且设备本身噪声大（同版本稳定轮之间可有 3–10 倍波动）。改用带预热的稳健测量后差异收敛到噪声内。

### 结果（ns/次，多轮）

| 泳道 | 基线（R51） | ALS 版（R52b） | 差异 |
|---|---|---|---|
| startup 模块加载 | ~5500 | ~5560 | ≈ 0（噪声内） |
| buffer | ~5650 | ~5700 | ≈ 0 |
| buffer-alloc | ~8500 | ~8400 | ≈ 0 |
| json | ~7000 | ~6900 | ≈ 0 |
| events | ~10600 | ~10600 | ≈ 0 |
| crypto-hash | ~4700 | ~4750 | ≈ 0 |
| timers | ~1350 | ~1320 | ≈ 0 |
| promise-jobs | ~860 | ~940 | ≈ 0（噪声内） |
| **als-run（run() 快照传播）** | ~664 | **~910** | **+37%（~250ns/次）** |
| 进程启动 | 0.0499 s | 0.0567 s | +13.6%（绝对 +6.8ms，含一次进程级噪声） |

### 结论

- **通用泳道（startup / node-compat / eventloop）无显著回退**，均在设备噪声内；
- `als-run` 的 +37%（约 250ns/次）是引擎快照捕获/换入换出传播的**固有功能代价**——基线没有传播能力，该开销正是 R52 所交付能力的成本，可接受；
- 进程启动 +6.8ms 绝对值，多轮观察在噪声范围（单次进程调度噪声影响），无功能回退。

## 三、审计状态

- sem 套件：sem_p0 21/21、sem_scheme 44/44（修正后）、sem_ipv4_host / sem_exceptions / sem_symlink 全部 rc=0；
- 回归资产：`bench/sem-scheme.cjs` 新增入库（44/44）；
- 性能：ALS 补丁无通用回退，als-run 固有 +37% 功能代价已量化。

## 四、未验证 / 边界

- `QJS_ASYNC_LOCAL_STORAGE=OFF` 构建路径未做性能对比（交付恒为 ON，与 capsid 无条件 patch 一致）；
- 设备为单臂 CPU，微基准噪声大（3–10 倍轮间波动），性能结论以多轮稳健统计为准，非精确计时。
