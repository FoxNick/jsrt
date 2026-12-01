# jsrt-turbo 真机启动失败根因与修复（FST_ERR_PLUGIN_TIMEOUT）

## 一、结论先行

真机上 `drpy-node` 启动报 `FST_ERR_PLUGIN_TIMEOUT`、堆栈指向 `find-my-way/index.js:141 addNewRoute` 的**根本原因**是：

> **QuickJS-Turbo（QuickJS-NG 0.17 + native asm VM）存在字符键 atom 转换 bug：**
> `String.prototype.charAt()` 及字符串数字索引 `s[0]` 产生的**单字符数字串**，用作对象属性键时属性查找失败（返回 `undefined`）；而字符串字面量、`substr`/`substring`、`Reflect.get` 正常。

`find-my-way` 的路由树用 `this.staticChildren[path.charAt(0)]` 建树，命中该 bug 后路由注册静默失败，级联成 fastify 插件启动超时。此前"QEMU 6/6 成功"是在 **qjs_final（Bellard）引擎**上测的，不覆盖 turbo 引擎，所以一直没暴露。

## 二、根因证据链（交叉验证，已排除测试副作用）

最小复现（`o={'0':'ZERO'}; s='0'`）：

| key 来源 | 纯 JS `o[key]` | C `JS_GetPropertyValue` | C `JS_GetProperty(JS_ValueToAtom(k))` |
|---|---|---|---|
| `s.charAt(0)` | **undefined ✗** | **undefined ✗** | ZERO ✓ |
| `s[0]` | **undefined ✗** | **undefined ✗** | ZERO ✓ |
| `s.substr(0,1)` | ZERO ✓ | ZERO ✓ | ZERO ✓ |
| `s.substring(0,1)` | ZERO ✓ | ZERO ✓ | ZERO ✓ |
| 字面量 `'0'` | ZERO ✓ | ZERO ✓ | ZERO ✓ |
| `Reflect.get(o,s.charAt(0))` | ZERO ✓ | — | — |

进一步规律（哪种字符串生成方式触发）：

| 生成方式 | 底层实现 | 结果 |
|---|---|---|
| `charAt` / `s[0]` / `String.fromCharCode` | `js_new_string_char` → `js_new_string8_len`（NORMAL 短串） | **失败** |
| `substr` / `substring` / `split` / `match` / `replace` / `join` / `JSON.parse` | 切片/派生串（SLICE 等） | 正常 |

底层机制：turbo 引擎把 `JS_ValueToAtom` 内联成 `JS_ValueToAtomInternal.constprop.0` fast path，对 `js_new_string_char` 生成的 NORMAL 短数字串走了错误的 atom 编码分支，得到与对象字面量属性键（整数 atom `JS_ATOM_TAG_INT|0`）不一致的 atom；而 `JS_GetProperty`(显式 C API) 走未内联路径，atom 正确。任何 JS 层的"结果规范化"（`''+c`、`String(c)`、模板串、`c.substr(0)`）都无法修复，因为坏的字符串表示一路传递。

## 三、修复方案（双层，零内存风险）

### 层 1：引擎层根治（主）

在 `jsrt-turbo-clean/src/runtime.c` 的 `JSRT_RuntimeNew()` 中（Error.stack fix 之后、runtime ready 之前），注入 `String.prototype.charAt` 兼容实现：用 `substring(i,i+1)` 生成切片串，走正确 atom 路径；完整保留 charAt 语义（ToInteger、越界返回空串）。

- 对所有 runtime 实例、所有模块全局生效，不依赖 drpy-node。
- 纯 JS 兼容层，不改动引擎 C 代码，不引入内存泄露/崩溃风险。

### 层 2：应用层保底

- `drpy-node-turbo/index.js` 顶部注入同样的 charAt patch（兼容未替换二进制的部署）。
- `drpy-node-turbo/controllers/fastlogger.js`：两个 Fastify 实例加 `pluginTimeout: 60000`，规避真机慢速 IO 的启动超时。
- 保留 `find-my-way/lib/node.js` 已有的 `charAt`→`substr` 规避（双保险）。

## 四、验证结果

### 1. 修复后二进制（jsrt-turbo-clean，2026-12-01 重编）

```
RESULT={"lit0":"ZERO","charAt0":"ZERO","substr0":"ZERO","charAt1":"ONE","charAtSlash":"SLASH","reflect":"ZERO",...}
```

`charAt0` / `charAt1` 由修复前的 **undefined** 变为正确值。

### 2. 端到端启动（QEMU + AOSP bionic + 真机同款 arm64 二进制）

```
FST_ERR_PLUGIN_TIMEOUT 计数: 0
🚀 Server started in 1736.31ms
Server listening at http://[::]:5757
Server listening at http://[::]:57575
🚀 服务器启动成功
路由错误(at_on/addNewRoute/find-my-way): 0
```

## 五、交付物

- `jsrt-turbo-clean`：重编后的 arm64 二进制（含引擎层 charAt 修复）。
- `drpy-node-turbo.tar.gz`：含应用层保底修复的完整 drpy-node。
- 本报告。

## 六、部署

真机上用新的 `jsrt-turbo-clean` 替换原 `bin/jsrt`，`drpy-node-turbo.tar.gz` 解压替换 `bin/drpy-node`，照常 `start.sh` 启动即可。
