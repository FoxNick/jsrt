# jsrt 浏览器环境差距审计与补齐路线图

> 原则：以 jsrt 主框架和现有 std 为基础，参照标准/nordstjernen **补齐**（不是照搬、不引入 glib）。
> 目标：加载页面地址 → 执行页面全部 JS（含懒加载）→ 拿到运行后 DOM → 执行播放器自解密 → 把解密后流交给代理。

## 一、jsrt std 现状（已审计）

| 模块 | 已提供 | 缺口 |
|---|---|---|
| `dom.c` | DOMException（完整：name/code/legacy 常量/Error 继承） | **无 Node/Element/Document/document/window/HTML 解析** |
| `event.c` | Event/EventTarget/CustomEvent/addEventListener/removeEventListener/dispatchEvent | 缺 Event 子类细节（InputEvent 等，按需） |
| `fetch.c` | fetch/Request/Response/Headers + arrayBuffer/text/json/blob | 缺 redirect/credentials/signal 细粒度（视目标页需求） |
| `streams.c` | ReadableStream/WritableStream/TransformStream/getReader/pipeThrough/pipeTo/tee | 基本够用 |
| `blob.c` | Blob/File + arrayBuffer/text/slice/stream | 够用 |
| `crypto`（node/crypto） | crypto.subtle（AES/RSA/HMAC/digest/KDF） | 够用（自解密主力） |
| `encoding.c` | TextEncoder/TextDecoder | 够用 |
| `abort.c` | AbortController/AbortSignal | 够用 |
| `navigator.c` | navigator | 缺 userAgent 细节（按需补） |
| `url` | URL/URLSearchParams | 够用 |
| 全局 | location / Worker / performance / queueMicrotask / timer / atob/btoa / structuredClone | 缺 `window`/`document` |

**结论**：核心 Web API（网络/流/密码学/事件/编码）已齐。真正缺的是 **DOM 层（document/window/Element/HTML 解析/script 执行）** 和 **媒体层（MediaSource/SourceBuffer 数据流）**。

## 二、需补齐的模块（在 std 现有基础上）

### A. DOM 层（扩展 dom.c / dom.h）
1. Node 基础：nodeType/nodeName/nodeValue/parentNode/childNodes/appendChild/removeChild/insertBefore/cloneNode
2. Element：tagName/id/className/classList/attributes/getAttribute/setAttribute/removeAttribute/innerHTML/outerHTML/textContent/querySelector/querySelectorAll/getElementsByTagName/getElementsByClassName/getElementById
3. Document：documentElement/head/body/title/cookie/location/createElement/createTextNode/querySelector(All)/getElementById
4. HTML 解析：轻量 HTML5 tokenizer + tree builder（script/style rawtext、属性、自闭合、注释、doctype）
5. window 全局：window/self/globalThis 别名 + window.document/location/navigator

### B. 脚本执行（复用 quickjs-turbo JS_Eval）
6. 遍历 DOM 里的 `<script>`：内联脚本 eval；`src=` 外链脚本 fetch + eval（同步/async/defer）
7. 懒加载：MutationObserver 或 appendChild hook 触发新插入 script 执行；监听 DOMContentLoaded/load

### C. 媒体层（新建 std/media*.c，jsrt-native）
8. MediaSource / SourceBuffer（纯数据流版）：appendBuffer 捕获解密后的 fMP4 段，不做真实解码渲染
9. isTypeSupported / SourceBufferList / updateend 事件

### D. 代理层
10. 输入页面 URL → 跑 A/B/C → 输出解密后的 fMP4 流（HTTP 流式代理或写文件）

## 三、实现顺序（每步可独立验证）

1. **A1-A5 DOM 核心 + HTML 解析 + document/window** → 验证：解析含 script 的页面，querySelector 拿到元素
2. **B6-B7 脚本执行 + 懒加载** → 验证：跑一个会 `document.write`/动态插 script 的测试页
3. **C8-C9 MediaSource 数据流** → 验证：跑 hls.js 风格的 appendBuffer，捕获 fMP4
4. **D10 代理 + CCTV 点播/直播实测** → 验证：ffprobe 能解出解密后流

## 四、边界与约束

- 不照搬 nordstjernen 源码；参照其 DOM/HTML 设计思路，用 jsrt 风格（js_malloc/js_free、JSClassID opaque、QuickJS API）重写
- glib 禁用；不新增第三方运行时依赖
- 复用现有 fetch/streams/crypto/event/url/encoding
- 渲染/CSS/layout 不做（无头，只取 DOM 与解密数据流）
- 目标网站先聚焦 CCTV 点播/直播

## 五、说明

本文档是补齐前的范围对齐；后续每一步实现都会在对应 std 文件上改动，并在每步给出可验证结果。
