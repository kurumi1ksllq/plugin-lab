# Spec: Export.cpp 手写 JSON 整理（#119，含字节 golden 测试）

grade: standard（新增 golden 测试文件 + Export.cpp 重构；多文件、接口内部）

## 目标

1. **先补字节 golden 测试**锁住当前导出输出（票面要求「导出字节等价测试全绿」，而现有 25 个导出用例是 data-equivalent，不是逐字节——用户已确认口径 A）
2. 在 golden 保护下重构 Export.cpp：消除 15 处 `dropLastCharacters` 手工逗号管理，收敛 scan/compression 两段同构复制

## 边界

- **不改导出字节**：golden 测试是契约，重构后必须逐字节相同（含空格/换行/字段顺序/精度）
- 不改 `Export.h` 公开接口（14 个公开函数——13 个 `*ToJSON` + `writeToFile`——签名与语义不变）
- 不动 `body-equiv` 契约（dataset 块 ↔ 独立导出 data-equivalent，现有测试已锁）
- 不动调用方（CommandParser / Main / tests）

## 验收

1. golden 测试在**重构前**跑绿（锁住当前输出）
2. 重构后 golden 测试仍绿（逐字节相同）+ 现有 25 个导出用例全绿
3. `dropLastCharacters` 手工逗号点从 15 处降到 0（或仅剩不可消除的 1 处并注释）
4. 云端 Windows CI 全量绿

## 计划（先 plan，本 spec 即 plan）

**阶段 1（本票核心，低风险）**：`dropLastCharacters` → 分隔符辅助
- 引入 `appendField(json, first, "key": value)` 或成员收集器（`std::vector<juce::String>` + `joinInto`），按块收集再拼接
- 每改一处跑 golden 测试

**阶段 2（同票，中风险）**：scan family 同构收敛
- `scanToJSON` 与 `datasetToJSON` 的 scan-family 块（values/param_texts/family 三段同形）抽成一个 `appendScanFamilyBody`
- compression_family 的显式逗号策略一并统一

**不做**：表驱动/JSON builder 类库化（票面「预案」级，超出最小改动；如后续需要另开票）

## 裁剪

- 双轴 review 正常执行
- 本机 Linux 可完整验证 Export.cpp（纯 JUCE 跨平台，无 Win32 依赖）→ 红绿与 golden 均在本机完成，CI 兜底

## 变更点

1. **22 → 14 个公开函数**：spec 初稿写的「22 个函数」把源码里的 static helper 也算进去了；
   实际 `Export.h` 只声明 13 个 `*ToJSON` + `writeToFile` = 14。边界本身没被破坏（diff 未碰 Export.h），
   只是数字口径错了，已更正。

2. **一处有意的字节变更（轴1 审查发现，原本会静默）**：`scanToJSON` 的 `grTimeline` / `stereoWidth`
   两个防御分支，旧实现先写 `"result": {\n` 再 `dropLastCharacters(2)`，会把开括号也削掉，
   产出**非法 JSON**（`"result": \n      }`）。新 `dropTrailingSeparator` 带 `endsWith` 守卫只削 `,\n`，
   产出合法 JSON。方向是修 bug，但确实改了字节——已补 2 条 golden 锁住新字节 + 断言 `JSON::parse` 不返回 undefined，
   并在 golden 注释里写明来龙去脉。生产路径不可达（`scan` 命令拒绝这两 type），仅公开 API 层可见。

3. **golden 覆盖面按轴1 的变异测试补强**：初版 10 条 golden 被变异测试验出 3 个盲区
   （dataset 只覆盖 4/10 个块、scanToJSON 只覆盖 1/3 个可达 type、context 全默认值导致
   `appendSourceBlock` 条件逗号零覆盖）。现为 18 条，覆盖全部 10 个公开 `*ToJSON`、scan 的 3 个可达 type、
   dataset 的全块填充与 grTimeline-无-tau 分支、满配 context、以及两个防御分支。
   两个变异（dataset else 分支加空格、scan harmonic 缩进多一空格）已验证会变红。

4. **`.gitattributes` 的 `eol=lf`**：轴1 指出我的注释理由不成立（C++ 翻译阶段 1 会把 CRLF 规范成 LF，
   raw literal 里不会真的出现 `\r\n`）。pin 保留，但理由改为「避免 literal 区域的无意义 diff」。

5. **`AGENTS.md` 补 `refactor/*` 分支前缀**：超出 #119 票面边界的小改动，但属于连续三票
   （#116/#117/#119）已经在用的既有惯例，单独开 docs 票成本高于收益，故随票带上并在 PR 描述里声明。
