# Round 44：异常处理与 OOM 空指针防御审计

> 铁律续审：异常处理正确、无内存泄漏、无崩溃 bug。本轮聚焦此前未系统覆盖的「异常路径资源释放」与「分配失败解引用」两类。

## 1. 全项目审计结论（无新增修改的部分）

- `JS_GetException`：116 处，逐处核对释放/返回，无未释放的异常对象。
- `JS_ToCString` / `JS_FreeCString`：全项目配对检查，仅 `src/util/json.c` 4 处差值为正，但均为「返回 CString 由调用方释放」的 API 契约，唯一调用点 `module.c:601` 已正确 `JS_FreeCString`。
- 异常路径 `JS_ToCString` 提前 `JS_Throw` 的 30 处初筛 + 8 处精筛，逐处确认均已在 `if (!var)` 或相邻分支释放，**无实数泄漏**（R42 修复的 `console.c` 4 处是该族唯一实例）。
- 15 项 C 层异常语义（URL / Buffer / JSON / crypto / fs / path / querystring / VM / EventEmitter / timers / console / TextDecoder / atob）与 R39 基线**逐字节 IDENTICAL**。

## 2. 已修复的 OOM 空指针解引用

全项目扫描出 37 处 `malloc/calloc/strdup` 后未判空即写字段、1 处 `realloc` 直接赋自身。按范围约束，修复其中核心路径且可被 JS 层放大分配的 3 处：

- `src/node/stream/event_emitter.c:148` `stream_emit`：`malloc(sizeof(JSValue)*(argc+1))` 未判空直接写 `args[0]` → 判空后释放 `emit_method`/`event_emitter` 并返回。
- `src/node/process/process_ipc.c:303` `js_process_on`：`listener = malloc(...)` 未判空且 `listener->event_name = strdup(...)` 未判空 → 两级判空并释放 `event_name`，返回 `JS_ThrowOutOfMemory`。
- `src/repl.c:365`：初始 `malloc` 与续行 `realloc` 均未判空直接 `strcpy` → 用临时指针 `grown` 接受 `realloc`，失败时释放原缓冲与 `input_line` 并返回 `NULL`。

其余 34 处为既有 OOM 防御缺口（常规内存下不可复现），记录不猜测性扩散改动。

## 3. 验证

- 全量构建通过，无编译错误。
- `/tmp/r38/reg/` 8 项全量回归全部 OK；15 项异常语义逐字节一致；`ffi_sem` 13/13；`sem_dc` 逐字节一致。
