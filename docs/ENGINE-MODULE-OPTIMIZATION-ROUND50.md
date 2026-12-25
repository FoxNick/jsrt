# Round 50：P3-4 Ada URL 替换自研 URL（capsid 方案落地）

> 依据 `docs/CAPSID-JSRT-CROSS-AUDIT.md` §2.1（P3 最后一项）：用 Ada（WHATWG URL
> 参考实现）替换 jsrt 自研的 10854 行 URL 解析器，同时获得规范一致性与性能收益。

## 改动

- **vendor Ada 4.1.1** 到 `deps/ada/singleheader/`（`ada.h` / `ada.cpp` / `ada_c.h`，
  amalgamation 由上游 `singleheader/amalgamate.py` 生成），
  `deps/ada/LICENSE-MIT` + `LICENSE-APACHE`（MIT / Apache-2.0 双许可，与审计记录一致）。
  `simdutf` 为可选（`ADA_USE_SIMDUTF` 未定义，用内置标量路径，无额外依赖）。
- **`src/url/url_ada.c`（新增）**：实现 `parse_absolute_url()`（唯一绝对解析入口，
  仅 `url_core.c:108` 调用）。用 `ada_parse()` 解析后，把 Ada 的规范组件映射进
  `JSRT_URL` 字段契约：`search`/`hash` 带分隔符、`host` 含端口、origin 用 Ada
  的 tuple-origin 语义（含 blob 内层 URL、IDNA 主机名、IPv4 规范形式）。
  三个 jsrt flag 语义化映射：
  - `has_password_field`：`username_end + 1 < host_start`（存在显式 `:` 密码段）；
  - `has_authority_syntax`：href 的 scheme 后有 `//`；
  - `opaque_path`：无主机且 path 不以 `/` 开头（WHATWG cannot-be-a-base URL，
    如 `mailto:`、`data:`、`foo:bar`）。
  `double_colon_at_pattern` 是 jsrt 特定 quirk，Ada 按规范处理此类输入，保持 0。
- **`src/url/parser/url_main_parser.c`**：删除旧的手写 `parse_absolute_url()`
  （保留 `detect_url_scheme` / `create_url_structure`）。
- **`CMakeLists.txt`**：`project(jsrt C CXX)`；全局 include 加
  `deps/ada/singleheader`；`ada` 静态库（`-O2` + C++20 固定：GCC 13 在 `-O1`/默认
  下对 `always_inline` + `std::ranges` 间接调用有已知编译错误，`-O2` 通过）；
  加入 `JSRT_LINK_LIBS`（位于 BoringSSL 的 C++ 运行时之前）。

保留 jsrt 侧全部前置逻辑（控制字符剥离、相对解析、`//` 协议相对、空串回 base、
Windows drive letter / `file:` 特判、URLSearchParams 解析），这些 WPT 定制行为
不变。setter 路径（`url_api.c`）只做字符串重建不经解析器，未改动。

## 验证

- **编译**：`/tmp/audit-arm64`（Release, gcc/g++ 13.3）全量构建通过；
  Ada 单体编译 ~22s、目标文件 ~947KB。
- **功能 A/B（逐字节）**：4 条 URL 泳道（url / url-scheme / url-relative /
  url-percent）用 workload.mjs 对基线二进制（HEAD `d2c2a1d` 构建）与 Ada 版
  对比，**输出逐字节一致**（仅时序字段不同）。
- **setter 冒烟**（`url_setter.cjs`：hostname/pathname/port/search/hash/href setter
  与 URLSearchParams 联动）与基线**逐字节一致**。
- **语义测试**：8 项回归（audit_r19_21 / audit_r23_24 / eventloop_order /
  data_consistency / return_type_audit / error_audit / clone_test / linkage_stress）
  **逐字节 IDENTICAL**；`sem_p0` 21/21；`sem_scheme` 42/2、`sem_ipv4_host` 38/38、
  `sem_exceptions`、`sem_symlink` 均与基线一致（`sem_scheme` 2 个 FAIL 为既有偏差，
  与基线相同）。
- **性能泳道（run-lane.sh，7 rounds）**：

  | 泳道 | 基线 ns/op | Ada ns/op | Δ |
  |---|---|---|---|
  | url | 3633 | 2436 | **-33.0%** |
  | url-scheme | 4312 | 2581 | **-40.2%** |
  | url-relative | 7130 | 4702 | **-34.1%** |
  | url-percent | 3389 | 1939 | **-42.8%** |

  startup / node-compat 全部在 ±3% 噪声内（静态代码增加 ~1MB 未影响启动）。
- 证据归档：`docs/evidence/ada-url-r50/`（url-lane-ab.json、
  startup-nodecompat-ab.json、功能对比输出）。

## 未验证部分

- Android arm64 NDK 交叉编译未在本机重跑（本次改动只影响 C++ 编译与链接，
  CMake 的 C++ 运行时链接路径沿用 BoringSSL 已有配置，理论上适用，但未实际构建）。
- 未跑完整 WPT URL 套件：以泳道功能对比 + 既有 sem 套件作为回归面。
