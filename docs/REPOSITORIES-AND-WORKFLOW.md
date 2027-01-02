# 仓库地址、分支与标准工作流（单一事实来源）

本文件固化 Jsrt 各层仓库地址、分支、同步/编译/测试命令。所有操作以此为准，
不要再临时猜测仓库地址、分支名或构建参数。

## 1. 各层仓库与分支

| 层 | 仓库 | 分支 | 说明 |
|---|---|---|---|
| Jsrt 主项目（本仓库） | `https://github.com/FoxNick/jsrt.git` | `main`、`jsrt-turbo-arm64` | 两者始终指向同一提交；`jsrt-turbo-arm64` 为默认 worktree 分支 |
| 引擎 turbo 上游（PR/同步来源） | `https://github.com/rowanellis-113/quickjs-turbo` | `main` | 唯一 turbo 引擎上游；当前基线 `5361a574`，本地引擎源码在 `deps/quickjs-turbo/source/` |
| 引擎 PR fork | `https://github.com/FoxNick/quickjs-turbo.git` | `perf/tjit-dict-build` | 已向上游提交 PR #84 |
| BoringSSL（Android 构建依赖） | `https://github.com/google/boringssl.git` | `master` | 仅 Android NDK 交叉编译产物，`BORINGSSL_ROOT` |

**不要混淆**：`quickjs-ng/quickjs`、`rowanellis-113/quickjs-turbo` 是两个不同仓库；
Jsrt 的 turbo 引擎上游是后者。

## 2. 本地工作区与终端环境

- 仓库根：`/data/user/0/app.operit/files/workspaces/identities/identity-1797749309328-05e7ae1a/Jsrt`
  （VFS `/operitapp/workspaces/Jsrt`）。
- 构建与 git 操作：proot 终端 `profileId=rootfs_10a003a1c1fb4bc5873ecf110f8fb4a1`（含
  git/cmake/ninja/NDK）；**不要**在 Android shell 里访问 workspaces 路径。
- Android 真机运行：Android shell `profileId=builtin_1`，用
  `/apex/com.android.runtime/bin/linker64` 启动 Bionic 二进制：
  `/apex/com.android.runtime/bin/linker64 /data/user/0/app.operit/files/android-runtime/arm64-v8a/jsrt <script>`
- 生产二进制：`/data/user/0/app.operit/files/android-runtime/arm64-v8a/jsrt` 与
  `dist/android-arm64/jsrt` 必须 SHA256 一致；测试脚本放在
  `/data/user/0/app.operit/files/android-runtime/arm64-v8a/tjit_audit/`（从 proot 用 cp 同步过去）。
- drpy-node 运行目录：`/data/user/0/app.operit/files/android-runtime/arm64-v8a/drpy2`，
  监听端口 `5757`（`/config`、`/api/:module?do=...`）；`24567` 是 caidou 的单独测试端口。
- GitHub 访问：proot 内 `git` 使用 GnuTLS，对 github.com 的 TLS 握手会被网络干扰；
  固定加 `-c http.sslVersion=tlsv1.2`，大推送按提交分段；REST API（`api.github.com`，curl/Python）
  稳定，可用于同步上游文件与开 PR。

## 3. 上游同步（唯一标准流程）

```sh
# 远端配置
git remote add upstream https://github.com/rowanellis-113/quickjs-turbo.git

# 查看上游领先提交
curl -sS https://api.github.com/repos/rowanellis-113/quickjs-turbo/commits?per_page=8

# 用 scripts/sync-upstream.sh <base-sha> <target-sha> 按 GitHub API 逐文件同步，
# 每个文件用 git hash-object 校验 blob SHA，映射到 deps/quickjs-turbo/source/vm/...
scripts/sync-upstream.sh f65e6054 5361a574
```

同步时必须保留本地定制（不要盲目全量覆盖）：
- `deps/quickjs-turbo/source/vm/src/common/internal/interpreter-env.c`（Register-ABI 默认关闭）
- `deps/quickjs-turbo/source/vm/src/common/value/dtoa-fast.inc`（无读者 shape 保留移除）
- `deps/quickjs-turbo/source/vm/src/common/jit/tjit_ic_stubs.inc`（unique-key O(n²) 修复）
- `deps/quickjs-turbo/source/vm/tools/windows/numeric_c.py` 的 Android NDK clang `bigint_done:;` 修复
  及 `numeric-workers.json` 契约 SHA `3a70c4a79036017d...`
- 6 个 ABI json 的 `pinned_core_sha256`（`ed81910b...` / `a0e6ebb0...`）
- ALS backport 钩子：`Backports.cmake`、`NativeWin64.cmake`、`backport-core.py`、`baseline_jit.py`

## 4. 编译（五平台 + 本地常用变体）

权威契约：`docs/BUILD-TOOLCHAIN-CONTRACT.md`；统一入口：`scripts/build-platforms.sh`。

```sh
# Linux x86_64 / arm64（使用预编译 libqjs.a）
scripts/build-platforms.sh linux-x86_64        # -> build/linux-x86_64/jsrt
scripts/build-platforms.sh linux-arm64         # -> build/linux-arm64/jsrt

# Linux x86_64 源码构建引擎（与 Android/Windows 同源，用于核对引擎补丁）
scripts/build-platforms.sh linux-src           # -> build/linux-src/jsrt

# Android（需 ANDROID_NDK_HOME 与 BORINGSSL_ROOT）
export ANDROID_NDK_HOME=/opt/android-sdk/ndk/30.0.16248370
export BORINGSSL_ROOT=/tmp/boringssl-android-install
scripts/build-platforms.sh android-arm64       # -> build/android-arm64/jsrt
scripts/build-platforms.sh android-x86_64
```

**禁止**无复现地修改 `CMakeLists.txt`、`scripts/*.cmake`、`scripts/build-platforms.sh`、
`.github/workflows/ci.yml`（见 `docs/BUILD-TOOLCHAIN-CONTRACT.md` 铁律）。

## 5. 测试与回归（标准命令）

```sh
# Linux Node 套件（基线 PASS=183 FAIL=1 TIMEOUT=0 TOTAL=184；
# 唯一失败 test/node/dns/test_basic.js 为环境相关）
scripts/run-node-tests.sh build/linux-src/jsrt

# ALS / 语义回归（Linux 或 Android）
./build/linux-src/jsrt bench/als-async-local-storage.cjs
./build/linux-src/jsrt bench/als-methods.cjs

# Android 真机（linker64 + tjit_audit 脚本）
A=/data/user/0/app.operit/files/android-runtime/arm64-v8a
L=/apex/com.android.runtime/bin/linker64
$L $A/jsrt $A/tjit_audit/als.cjs              # pass=7 fail=0
$L $A/jsrt $A/tjit_audit/biz_path.js          # FAILURES 0
$L $A/jsrt $A/tjit_audit/rsa_all.js           # RSA 1024/2048/SUBTL OK
$L $A/jsrt $A/tjit_audit/noparams_test.js     # CREATE/SUBTLE OK
$L $A/jsrt $A/tjit_audit/wexai_path.js        # 真实 WexAiGuaZi 密钥导入 OK
$L $A/jsrt scripts/run-node-tests.sh ...      # 见 run-node-tests.sh 注释

# drpy-node 端到端（:5757）
cd $A/drpy2 && $L $A/jsrt index.js &
curl -s http://127.0.0.1:5757/config
curl -s -X POST 'http://127.0.0.1:5757/api/360影视[官]?do=home'
```

## 6. 提交、同步与部署检查清单

1. 跟踪文件无意外改动；不提交 `build/`、`target/`、`dist/`、`.operit/`、`caidou/`、`drpy-node-run/` 下的运行产物。
2. `main` 与 `jsrt-turbo-arm64` 指向同一提交；推送 `origin`（FoxNick/jsrt）。
3. 生产二进制：`build/android-arm64/jsrt` → `arm64-v8a/jsrt` 与 `dist/android-arm64/jsrt`，SHA256 三处一致。
4. 上游 turbo 有更新时先按第 3 节同步，再跑第 4/5 节验证；本地定制逐条核对不丢。
