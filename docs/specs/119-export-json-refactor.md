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
