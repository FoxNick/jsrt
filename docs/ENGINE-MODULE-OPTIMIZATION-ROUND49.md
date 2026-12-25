# Round 49：P3 真实多字节 TextDecoder（capsid WHATWG 索引表移植）

> 依据 `docs/CAPSID-JSRT-CROSS-AUDIT.md` §2.3 / P3。此前 jsrt 接受 gbk/big5 等标签但按 UTF-8 解码（R46 已让未知标签抛 RangeError，已知标签仍是静默错误）。本轮落地真实解码。

## 1. 改动

- `src/std/encoding_tables.h`（新增，~750KB `.rodata`）：WHATWG Encoding Standard 锁定索引表（WPT `1985b47aa8972a970f005957f2bfa036da1787c6`），来源 capsid `src/worker/encoding_data/*.inc`：GB18030 双字节索引（23940）、Big5（19782）+ Big5 astral 扩展（1713）、JIS0208（11280）、JIS0212（8836）、EUC-KR（23940）、GB18030 ranges（207 段）。
- `src/std/encoding.c`：
  - 新增 WHATWG 多字节解码器：GBK/gb18030（含 0x80→U+20AC、四字节 range + 7457 特例）、Big5（含 1133/1135/1164/1166 组合音标）、Shift_JIS（半角片假名 + PCE 8836–10715）、EUC-JP（0x8E/0x8F + JIS0212）、EUC-KR、ISO-2022-JP（转义状态机，跨片保持）、x-user-defined（0xF780 映射）。
  - 完整支持 `stream`（不完整 lead 序列保留到下一片）、`fatal`（TypeError + `ERR_ENCODING_INVALID_ENCODED_DATA`）、`ignoreBOM`、非法序列 U+FFFD + 按规范 prepend 回退（双字节 trail <0x80 时回退一字节重解码）。
  - 解码走独立 `JSRT_DecodeMultibyteChunk`，UTF-8/UTF-16 路径不变；修复过程发现的 U+FFFD 后 prepend 双重回退（曾导致死循环）与 ISO-2022-JP 状态机实现。
  - 错误助手签名收敛为 `(decoder, out)`，`ctx` 参数移除。

## 2. 实测检查

- `bench/text-decoder-multibyte.cjs` 26 项断言全部通过：GBK「中文」、GB18030 欧元/四字节 BMP 与 astral（0x90 30 81 30 → U+10000）、Big5「繁體」+ 组合音标特例、Shift_JIS「あい」、EUC-JP 全角/半角、ISO-2022-JP 转义序列、EUC-KR「가나」、x-user-defined、GBK/Big5/GB18030 流式跨片、BOM/ignoreBOM、fatal TypeError、非 fatal U+FFFD 与 prepend 回退、UTF-8 回归。
- 既有回归 8 项逐字节 IDENTICAL；`sem_p0` 21/21（未知标签 RangeError 语义不变）。
- 构建：零新增有效告警（残留 7 处为既有 unused-parameter）。

## 3. 未验证部分

- WPT 完整编码套件未跑（本仓库无 WPT 资产）；测试向量由 WHATWG 索引表推导并交叉核对 capsid 观察夹具。
- 单字节 legacy 编码（windows-125x 等）仍按既有 UTF-8 回退行为，未在本轮范围。
- Android 真机未验证（本轮未改链接配置；`.rodata` 增加约 0.75MB）。
