# 引擎模块优化 Round 9：node:buffer 数值读写族 C 化

> 铁律：严格 Node/WHATWG 标准 · 代码精简 · 无崩溃 · 无泄漏 · 运行稳定 · 能用引擎 API 就不自造。
> 方法沿用：先全模块量化基线，只落地实测有收益且语义可验证的改动。

## 一、全模块基准扫描（arm64 原生）

多组基准覆盖 path/util/process/TextEncoder/atob/btoa/structuredClone/URL/Buffer/
events/JSON/console 等（ns/op，Date.now 校准）：

| 项 | 读数 | 评价 |
|---|---|---|
| events.emit / JSON.parse / stringify / str.indexOf | 110–370 | 无优化空间 |
| buf.toString / byteLength / indexOf / compare | 135–240 | compare 已是 C memcmp |
| util.format | 690–710 | 正常 |
| URL ctor / reparse | 4400 / 3620 | 引擎级，另议 |
| util.inspect(obj) | 7733 | JS 格式化器成本（Round 7 已修 55µs→缓存编译） |
| **buf.equals** | **945–2075** | 纯 JS 逐字节循环，比 C compare 慢 6–13× |
| **buf 16/32 位 read*/write*** | **1080–1413** | 每次调用新建 DataView |
| **writeInt8/writeUInt8** | 697 | JS 直接索引（缺越界检查） |
| process.cwd | 96865 | proot 系统调用固有成本，不可消除 |

`getcwd` 全部调用点位于模块加载器（非热路径），不动。

## 二、发现的三类问题

1. **性能**：Buffer 数值读写族全部是 `node_compat_js.h` 里的纯 JS 包装——每次调用经历
   JS 包装 → `chk()` 边界检查 → `new DataView(...)` → DataView 方法调用。
2. **Node 语义偏差**：
   - `writeInt8(1, 99)` / `writeUInt8(1, 4)` **静默丢弃**（typed array 越界赋值无效化），
     Node 抛 RangeError —— 静默数据丢失风险；
   - 值域无校验：`writeInt8(300)` 静默截断，Node 抛 ERR_OUT_OF_RANGE；
   - `buf.equals('str')`/`equals(42)` 返回 false，Node 抛 TypeError（ERR_INVALID_ARG_TYPE）；
   - 偏移非整数（1.5/NaN）静默取 0 或 Math.abs，Node 的 validateNumber 抛 TypeError、
     非整数抛 ERR_OUT_OF_RANGE "an integer"。
3. **错误码分级**（对照 Node 官方 `lib/internal/buffer.js` 的 checkInt/boundsError）：
   值越界 → ERR_OUT_OF_RANGE('value')；偏移越界 → ERR_OUT_OF_RANGE('offset')；
   buffer 小于访问宽度 → ERR_BUFFER_OUT_OF_BOUNDS；非 number 偏移 → ERR_INVALID_ARG_TYPE。

## 三、改动

### src/node/node_buffer.c（C 实现，+330 行）
- `js_buffer_read_int`/`read_float`/`write_int`/`write_float`/`read_var`/`write_var`
  六个共享实现 + magic 位编码（宽度/LE/signed），以表驱动 `JS_NewCFunctionData2` 注册
  36 个方法（read/write × Int8/16/32/Float/Double × LE/BE + UIntLE/BE 家族）。
- 统一 `js_buffer_rw_check` 边界检查 + `js_buffer_oob_error` 按 Node 分级抛错 +
  `js_buffer_to_offset` 复刻 validateNumber/boundsError 语义（undefined→默认 0）。
- 写函数按 Node checkInt 校验值域（min/max 随宽度/符号变化）。
- `js_buffer_proto_equals`（memcmp + TypeError 参数校验）、`js_buffer_proto_compare`
  （复用 Buffer.compare）、`js_buffer_swap_words`（swap32/64，magic 选宽）。
- 注册顺序保证：Buffer C init（runtime.c:1069）先于 compat JS eval（runtime.c:1104）。

### src/runtime/node_compat_js.h（净 −70 行）
- 删除被 C 版接管的全部 JS 实现（read*/write* 32 个、equals、compare、swap32/64、
  var-length 读写及 chk/view/oob 辅助函数）。`def()` 只在缺失时定义，故 JS 版从未再
  生效——保留即为死代码。
- 保留：toJSON、slice/_isBuffer 共享视图、alias 小写 u 拼法（alias 到 C 函数）、
  inspect 十六进制转储、toLocaleString，及非 Buffer 的 Web Stream/crypto 部分。

## 四、验证（arm64 原生，63 项语义断言）

- **63/63 PASS**（旧基线 44/63）：
  - roundtrip ×LE/BE 全族（含 24/48 位 var-length、浮点、负数、边界值 127/-128/255/2^32-1）；
  - 字节序字节模式（U32LE→[DD,CC,BB,AA] 等）；
  - OOB 全抛 RangeError（读/写/负偏移/端点），`writeDoubleLE` 到 4 字节 buffer 得
    ERR_BUFFER_OUT_OF_BOUNDS 分级；
  - 值域校验（writeInt8(300)、writeUInt8(-1)、writeUInt16BE(70000)、byteLength 0/7）；
  - 非整数偏移（1.5/NaN/Infinity）→ ERR_OUT_OF_RANGE；字符串偏移 → ERR_INVALID_ARG_TYPE；
  - equals：相同/空/长度不等/内容不等 + 非法参数抛 TypeError；
  - compare/Buffer.compare/-1/0/1/长度序；swap16/32/64 + 奇数长度抛错；
  - 小写 u 别名、Uint8Array 直接作为接收者、subarray 视图共享。
- 构建零警告（增量编译 node_buffer.c 定向确认）。
- fuzz/regression：9 套全部退出码 0（见第七节发布级验证）。

## 五、铁律对照

- 标准：全部行为以 Node 官方 lib/internal/buffer.js 源码为准逐条核对落地。
- 精简：JS 层 −70 行死代码；C 层 6 个共享实现替代 36 个独立方法，表驱动注册。
- 无崩溃：所有越界/非法输入均以 JS 异常形式安全抛出，无指针越界路径。
- 无泄漏：纯值操作无新分配；错误对象由 GC 管理。
- 稳定：异常分级与官方一致，消息与官方模板同构。
- 不自造：复用 jsrt_typed_array_data/get_buffer_data/node 错误基础设施；
  未引入任何新抽象。

## 六、实测结果（arm64 原生 clean 重建，Date.now 校准，30 万次/项）

| 项 | Round 8 前 | Round 9 后 | 提升 |
|---|---|---|---|
| readInt16BE/32/Float/Double | 823–830ns | 133–137ns | **~6×** |
| readUInt8 | 327ns | 163ns | 2× |
| readUIntBE(3) | 450ns | 140ns | 3.2× |
| writeUInt32LE | 1130ns | 553ns | 2× |
| writeInt8 | 533ns | 553ns | 持平（新增完整校验） |
| equals(8B) | 987ns | 157ns | 6.3× |
| equals(4KB) | 328µs | 1.4µs | **234×** |
| compare | 120ns | 117ns | 持平 |
| swap32 | 955ns | 710ns | 1.3× |
| oob-readU8（异常路径） | 2240ns | 1590ns | 1.4× |
| path.relative | 281µs | 840ns | 335×（Round 8 再确认） |

## 七、发布级整体验证（clean --clean-first 重建双平台）

- **构建**：arm64 原生 + x86_64 交叉全量 clean 重建，退出码 0；本次改动文件
  （node_buffer.c / node_compat_js.h / node_path.c）零警告；余留警告仅 crypto EVP
  宏重定义与 deps/quickjs-turbo 上游（既有基线，与本次改动无关）。
- **语义**：63/63 断言 PASS（旧实现 44/63）。
- **回归**：path×3、smoke、comprehensive、sem、fuzz×3 共 9 套全部退出码 0。
- **发布冒烟**：39 个 node:* 模块清单 37 个加载成功（inspector 未实现、udp 非真实
  Node 模块，均非回归）；path.relative/equals/inspect/URL 功能抽查通过；
  进程启动平均 38ms（含 proot 系统开销）。

