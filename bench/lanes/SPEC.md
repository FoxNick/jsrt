# jsrt 性能测量泳道协议（jsrt-bench-lane-v1）

> 借鉴 capsid 的 `bench/SPEC.md` + `bench/perf-evidence.md` 方法论，按 jsrt 规模裁剪。
> 目的：让性能结论**可复现、可审计、可跨机器比较**，而不是一次性本机 A/B。

## 1. 原则

1. **协议固定**：泳道参数（轮数、每轮迭代、统计量、计时器）写死在 `lane.json` 的 `protocol` 字段，任何测量都必须原样记录。
2. **证据完整才封存**：测量失败或 JSON 不合法时 runner **拒绝**产出归档（exit 3），不发布半成品数据。
3. **身份绑定**：每个归档记录 git commit、tree 是否干净、内核/架构/CPU 数、二进制 sha256。
4. **保留原始样本**：`rounds` 数组保存每一轮的原始纳秒值，报告中位数，但原始数据可复核。
5. **一次弃权轮（warmup）**：第一轮用于预热（模块缓存、JIT、页缓存），不计入统计。
6. **抗单轮噪声**：报告**中位数**而非均值，单轮抖动不会掩盖系统性回归，也不会伪造提升。

## 2. 泳道内容

| 组 | 工作项 | 覆盖模块 |
|---|---|---|
| `url` | `url`、`url-scheme`、`url-relative`、`url-percent` | `src/url`（WHATWG URL 解析/序列化） |
| `node-compat` | `buffer`、`buffer-alloc`、`path`、`json`、`events`、`crypto` | `src/node`、`src/std`（Node 兼容层） |
| `startup` | `startup` | 运行时/全局对象构建开销 |

计时器统一为 `process.hrtime.bigint()`（单调、纳秒）。

## 3. 使用

```sh
# 单个二进制
bash bench/lanes/run-lane.sh --out /tmp/lane --binary /path/to/jsrt --label mylabel

# A/B：同一协议下测两个二进制
bash bench/lanes/run-lane.sh --out /tmp/lane-ab \
    --binary /path/to/jsrt.before --binary /path/to/jsrt.after --label roundNN

# 只测指定组
bash bench/lanes/run-lane.sh --out /tmp/lane --binary ./jsrt --groups url
```

参数通过**环境变量**传给 workload（`JSRT_BENCH_ROUNDS` / `JSRT_BENCH_GROUP_ITERS` / `JSRT_BENCH_GROUPS`），因为 jsrt CLI 只识别固定的开关集合，其余 `--xxx` 会被当作脚本参数。

## 4. 归档结构

```
<out>/
  lane.json              # 协议 + 身份 + 每个二进制的汇总与原始轮次
  <binary>.samples.json  # 单个二进制的完整样本
  <binary>.stderr        # 该次测量的 stderr（原样保留）
  sha256sums.txt         # 除自身外每个文件的 sha256（POSIX 相对路径）
```

校验：`cd <out> && sha256sum -c sha256sums.txt`

## 5. 版本化证据

正式发布的测量归档到 `docs/evidence/<version>/`，与代码版本一一对应（对应 capsid 的 `docs/evidence/vX.Y.Z/` 惯例）。当前首份归档见 `docs/evidence/r46/`。
