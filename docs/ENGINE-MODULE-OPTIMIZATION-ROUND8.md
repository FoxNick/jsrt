# 引擎模块优化 Round 8：node:path.relative

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。
> 方法沿用 Round 6/7：先量化基线，只落地实测有收益且语义可验证的改动。

## 一、基线与热点定位

arm64 原生多轮基准（µs/op）：`path.join` 0.5–1.0、`path.resolve` 0.4–0.6、
`path.dirname` 0.2–0.3、`path.normalize` 0.3–0.6 —— 均无优化空间。
唯一显著热点：**`path.relative(abs, abs)` 55–200µs**，而 `relative(rel, rel)` 仅 0.9–2.0µs。

原实现（HEAD=f145910）的代价来源：
1. `cwd_ptr = (isAbs(from) || isAbs(to)) ? getcwd(...) : NULL` —— 两个绝对路径（调用方最常见形态）时也无条件执行 `getcwd` 系统调用，而结果从不进入计算。proot 下单次 60–90µs，是热点主体。
2. 每个 path segment 一次 `strdup` + 末尾逐个 `free`。
3. 结果缓冲按需 `realloc` 增长（多次分配）。

## 二、改动（src/node/node_path.c，+110/−76）

### 性能（实测有效）
- `getcwd` 仅在**输出真正依赖它**时执行：混合形态（一绝对一相对）必须真实 cwd；两个相对路径无前导 `..` 时两侧以相同隐含基线解析、前缀在公共前缀比较中抵消，可整体跳过；相对路径带前导 `..` 时会在文件系统根截断（cwd `/tmp`、`../../x` → `/x`），须与 `resolve()` 一致，此时才需要 cwd。abs/abs 直接跳过。
- segment 指针改为指向 `strtok` 原地切片，删除逐段 `strdup`/`free`（256 段上限不变）。
- 结果缓冲改为按最坏情况一次性分配（`..` 段数 × (2+sep) + to_abs 全长 + sep × to 段数 + 2），删除增长循环。

### 语义修正（对齐 Node，均有 JS oracle 断言证明）
1. **cwd 前缀拼接后重新归一化**：原先 `"../../x"` 相对输入加 cwd 前缀后 `..` 残留为字面段，Node 语义应先 resolve 抵达根（`/w` + `../../x` → `/x`）。修复后与 `resolve()` 语义一致。
2. **空结果返回 `""`**：`path.relative(a, a)` Node 返回 `""`，原实现返回 `"."`。
3. **`rel(''/'.' , x)`**：`resolve('')`/`resolve('.')` 即 cwd，相对输入天然与 cwd 同基线，公共前缀应消解为 `a/b`（Node），原实现输出 `../a/b`。
4. 顺带修复：`JS_NewString` → `JS_NewStringLen`（结果串可含任意字节，长度已知）。

### 修复上一轮未提交编辑引入的缺陷
- `from_abs`/`to_abs` 布尔量与 `char*` 同名冲突 → 改名 `from_abs_is`/`to_abs_is`。
- `strtok` 切分后残留的 `free(from_abs); free(to_abs);`（double-free / use-after-free）→ 删除，释放点归一为结果构建后的唯一一处。
- **堆溢出**：结果上界用输入 `to_len` 估算，但 to 段实际来自含 cwd 前缀的 `to_abs`（本环境 cwd 85 字符），溢出触发 glibc `*** buffer overflow detected ***` 崩溃 → 改用 `strlen(to_abs)`（在 `strtok` 切割前采集，切割会插入 NUL）。

## 三、实测结果（arm64 原生，Date.now，50k 次迭代/组）

| 场景 | 旧 | 新 | 提升 |
|---|---|---|---|
| relative abs/abs | 5527ms | 63ms | **~88×** |
| relative abs/abs 深 | 5351ms | 85ms | **~63×** |
| relative 同路径 | 6472ms | 37ms | **~175×** |
| relative rel/rel | 59ms | 40ms | 1.5× |
| join（对照组） | 29ms | 29ms | 不变 |

折算单次：abs/abs ~110µs → ~1.3µs（与本机 `path.join` 同量级），热点消除。

## 四、验证

- **编译**：arm64 原生与 x86_64 交叉均零警告（`node_path.c` 定向确认，全仓 clean 重建余留警告均出自 deps/quickjs-turbo 上游源，与既有基线一致）。
- **语义 oracle**：25 项断言（以引擎 `resolve()` 按 Node 文档构造参照实现）覆盖同路径/空串/`.`/混合形态/`..` 根截断/unicode/尾分隔符等，全部 PASS；旧实现下 5 项失败即上述语义修正的证明。
- **A/B 逐字节对比**：35 用例新旧输出 diff，差异仅为已论证的 5 处 Node 标准修正，其余逐字节一致。
- **回归**：`path_test.js`（9000 字符长路径）、`path_long.js`、`path_resolve_test.js`、`smoke.js` 输出与改动前一致；fuzz×3、`comprehensive_test.mjs`、`sem_test.mjs` 全部退出码 0。
- **边界**：300 段路径（触发 256 段上限）、`starts_with_dotdot` 前导 `..` 判定、OOM 路径均有用例；ASan 受 proot 限制不可用（既有结论），内存安全依赖编译警告零输出 + 行为验证 + 显式释放路径审读（每个 `malloc` 恰一个释放点，崩溃/OOM 分支均先释放）。

## 五、铁律对照

- 标准：5 处偏差以 JS oracle 实测证明并修正；其余行为逐字节不变。
- 精简：净 −76/+110 行中含 3 个缺陷修复；去掉逐段 strdup 与增长 realloc，路径与 HEAD 等价处保持同构。
- 无崩溃：glibc 堆溢出崩溃（上一轮编辑遗留）已修复并有复现用例。
- 无泄漏/double-free：释放点归一，OOM 分支审读通过。
- 稳定：双平台构建零警告，fuzz/回归全绿。
- 不自造：全部复用既有 `normalize_path`/`is_absolute_path`/`JS_NewStringLen`，无新增抽象。

x86_64 交叉产物在 box64 下因环境限制无法运行（改动前后行为一致，既有结论）；arm64 原生为完整验证平台。
