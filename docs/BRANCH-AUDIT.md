# 分支审计（2026-12-28；2027-01-02 更新）

> **2027-01-02 状态更新（以 `docs/REPOSITORIES-AND-WORKFLOW.md` 为准）**：
> 下文 2026-12-28 的分支表已过时。当前 `main` 与 `jsrt-turbo-arm64` 均指向同一提交
> （含 QuickJS-Turbo 引擎、ALS backport 与上游同步），并已推送至
> `https://github.com/FoxNick/jsrt.git`；`opt/engine-modules` 仅保留为历史分支。
> 引擎 turbo 上游为 `https://github.com/rowanellis-113/quickjs-turbo`（`main`）。
> 不要再依据下文旧表判断主线。

目标：确认所有分支的更新是否已进入最新主分支。

## 结论：项目主分支是 `jsrt-turbo-arm64`

2026-12-28 按用户要求，把已验证的最新代码（`opt/engine-modules` @ `57db31c`，
五平台 CI 全绿）**覆盖**到 `jsrt-turbo-arm64`，并把该分支作为项目主分支。

- 旧 `jsrt-turbo-arm64` 尖端已存档为 tag `archive-jsrt-turbo-arm64-2026-12-14`
  （`f218af8`，含 2 个浏览器 DOM 提交）。
- 旧 `main`（2026-03-01，`520b348`，旧 quickjs/wamr 引擎）已存档为 tag
  `archive-main-2026-03-01`，不再作为主线。
- `opt/engine-modules` 保留为历史开发分支，内容与 `jsrt-turbo-arm64` 一致。

`jsrt-turbo-arm64` 使用 QuickJS-Turbo、wasm3、内置 vendored 依赖，五平台
CI 全绿。`origin/main` 还停在 2026-03-01（`520b348`，合并 auto-format），
代码库仍是旧引擎（`deps/quickjs` + `deps/wamr`，未内置源码，只有 gitlink）。

**两个分支的提交历史互不相关**（root 提交不同：main `abb99ac`，
opt `6a0f7b4`），`git merge-base` 为空，不是简单的分叉，而是历史被重写过。
因此不能用普通 `git merge` 把 opt 推成 main：需要用户明确选择（见文末）。

## 各分支状态（相对 origin/main）

| 分支 | ahead | behind | 末次提交 | 结论 |
|---|---|---|---|---|
| `main` | 0 | 0 | 2026-03-01 合并 auto-format | 旧引擎基线 |
| `opt/engine-modules` | 145 | 918 | 2026-12-28 冻结五平台工具链 | **当前主线，最新代码** |
| `jsrt-turbo-arm64` | 37 | 918 | 2026-12-14 browser 阶段2b | 有 2 个提交未进 opt（见下） |
| `qjs-final-arm64` | 2 | 0 | 2026-12-01 inline vendored | 已被 opt 取代（Bellard 引擎 + 旧 deps） |
| `auto-format` | 0 | 2 | 2025-11-16 格式化 | 已合入 main |
| `refactor/rust` | 4 | 909 | 2024-07-27 | 旧分支，无关 |
| `copilot/fix-*`（12 个） | 2–16 | 698–899 | 各 fix | 均已被 main/opt 取代 |

## `jsrt-turbo-arm64` 的 2 个未合并提交

与 opt 同源（merge-base `61eed9f`），只有 2 个提交不在 opt 里：

- `af98ef1` browser env（阶段1+2）：DOM 树 / HTML 解析 / document / window /
  无头脚本执行，+1264 行 `src/std/dom.c`、`src/std/browser_loader_js.h`、
  `rt->dom_state` 字段。
- `f218af8` browser 阶段2b：navigator / style / window 事件 / cookie / Image，
  再 +116 行。

**未合入，原因**：这是 1400+ 行的浏览器 DOM 环境，与 jsrt 的 Node 兼容
定位无关；opt 当前 `src/std/dom.c` 只有 287 行（DOMException + 少量基础
API），没有 `querySelector`/`dom_state`/`loadPage`。opt 后续 110 个提交
也没有引用这些功能。是否合入需产品决策，不能静默塞进主线。

## `qjs-final-arm64`（2 个提交）

基于 main，把 Bellard 引擎 + 旧 deps 内联进仓库。opt 已用 QuickJS-Turbo
替代引擎，且 deps 早已内置，这两个提交无剩余价值。

## copilot/fix-*（12 个分支）

都是基于旧 main 的修复，提交数 2–16，落后 698–899 个提交。opt 已经包含
同等或更好的修复（异常捕获、微任务顺序、数据类型、线程、GC、越界、
worker 模块面、DNS 缓存、node:test 等）。无需合并。

## 铁律补充（同步合并）

1. **每次优化/修改验证后，必须同步合并提交到主线**（当前 `jsrt-turbo-arm64`），
   不得把改动留在临时分支或本地工作树里。
2. **不得新建一次性分支**；确需试验，验证后立即合回并删除，
   保证「唯一最终代码」只有一处。
3. 提交前确认 `git branch --show-current` 是主线，`git log origin/main..HEAD`
   能说清楚每个提交的去向。
4. 推送后确认远端与本地一致（`git ls-remote` 与 `git log` 对照）。

## 待用户决策

`main` 与 `opt/engine-modules` 历史不相交。三个选项：

1. **把 opt 推为 main**（推荐）：`main` 指到 `99cd6b6`，opt 代码成为
   仓库默认分支。老 main 的 918 个提交保留在 `origin/main` 历史里可追溯。
2. 保持 `jsrt-turbo-arm64` 为主分支，`opt/engine-modules` 仅作历史归档（当前状态）。
3. 强制合并两个历史（会产生大量冲突，不建议）。

在用户确认前不主动改 main。
