# process.env 空白容错修复：解决 "export PHP_PATH = path" 读不到 php（2026-12-13）

## 问题

App 的终端初始化命令写成 `export PHP_PATH = %APPFILES%/bin/php`（等号两边带空格）。App 已把 `%APPFILES%` 展开为真实 files 目录，但 php 仍报 `[phpEnv] Error details` / `spawn php ENOENT`。

## 根因（已实测复现）

一些 App 的初始化命令解析器把 `export PHP_PATH = <path>` 的空格也写进进程环境：

| 写法 | 环境里实际存储 | process.env.PHP_PATH | 结果 |
|---|---|---|---|
| `PHP_PATH=<path>`（标准） | key=`PHP_PATH`, value=`<path>` | `<path>` | ✓ |
| `PHP_PATH =<path>`（key 带空格） | key=`PHP_PATH `，value=`<path>` | undefined → fallback `php` | ✗ spawn php ENOENT |
| `PHP_PATH= <path> `（value 带空格） | key=`PHP_PATH`, value=` <path> ` | ` <path> ` | ✗ spawn 带空格路径 ENOENT |

后两种精确复现了用户报错。

## 修复（C/jsrt 层，仅 `src/node/process/env.c`）

1. **移除硬编码占位符展开**：删除原 `[JSRT-ENV-EXPAND]` 段落（`%APPFILES%`/`%APPDIR%` → jsrt 目录的硬编码展开）。按用户要求，jsrt 不再认识/处理 `%APPFILES%`——它由 App 在 export 前展开为真实路径，jsrt 忠实读取。
2. **通用空白 trim**：新增 `jsrt_trim` / `jsrt_trim_len`，在 process.env 的 Proxy trap 层对 key 和 value 做首尾空白 trim：
   - `env_get`：查 key 时精确匹配失败后，遍历 environ 做 trim 后匹配（解决 key 带空格）；value 读出后 trim（解决 value 带空格）。
   - `env_set` / `env_del`：写入/删除前 trim key/value。
   - `env_keys`：枚举 key 时 trim，避免 `"PHP_PATH "` 暴露给 JS。
   - Win32 分支同步处理（`GetEnvironmentStrings` / `GetEnvironmentVariableA`）。

对正常环境变量（key/value 无首尾空格）trim 是 no-op，零影响。

## 验证

| 场景 | 结果 |
|---|---|
| 标准 `PHP_PATH=<path>` | ✓ php -v 成功 |
| key 带尾空格 `PHP_PATH =<path>` | ✓ trim 后读到路径，php -v 成功 |
| value 带前后空格 | ✓ trim 后读到路径，php -v 成功 |
| `%APPFILES%` 字面量 | ✓ 原样保留，不再硬编码展开 |
| App 展开的真实路径 | ✓ 直接读取 |
| 完整功能冒烟 / env spread / execFile env 传递 | ✓ 全部通过，无回归 |

## 重编与交付

5 平台 jsrt 全部重编（x86_64/arm64 全静态、Android arm64、Win x64/ARM64），SHA256 5/5 通过。
