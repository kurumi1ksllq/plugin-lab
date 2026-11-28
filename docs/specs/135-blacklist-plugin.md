# Spec: blacklistPlugin IPC 命令（#92 路径 B，issue #135）

grade: standard（3 代码文件 + 1 测试文件 + 3 文档文件；新增协议命令）

## 目标

新增 IPC 命令 `blacklistPlugin`：把一个插件路径登记进持久黑名单并立即落盘，使宿主杀手插件（UADx 1176 等）无需手改 `pluginlist.xml` 即可路由到子进程托管（#92 代码侧评估的「推进路径 B」）。

## 请求/响应契约

- 请求：`{"cmd":"blacklistPlugin","path":"<插件路径或文件名>"}`
- 成功：`{"ok":true,"blacklisted":true,"name":"<文件名去扩展名>"}`
- 失败：`path required`（空 path）/ `no plugin manager`（未接线）
- 语义：
  - 只做**登记**（`addToBlacklistLocked` + `saveCache()`），不终止、不卸载已加载插件
  - path 原样登记（bundle 键规范化是 Main.cpp onCrash/loadPlugin 的既有职责，不重复）
  - 幂等：重复登记同一路径结果不变（KnownPluginList::addToBlacklist 语义）
  - 非 control 命令——走 worker 线程（同 loadPlugin/setParam），不改 PipeServer 控制集

## 边界

- 不改 UI（Clear BL 按钮不动）；不加「列出黑名单」命令（getScanStatus 已回 blacklisted 计数）
- 不动 loadPlugin 的黑名单回退寻址与 measure 的子进程路由（#116/#118 已锁）
- 不加 isBlacklisted 查询命令（消费端是 loadPlugin 路由本身）

## 验收

1. 红绿测试：空 path → `path required`；无 PM → `no plugin manager`；登记后 `getScanStatus.blacklisted` 计数 +1 且 `loadPlugin` 对该名返回 `blacklisted:true`（路由生效的证据链）
2. 全量单测绿（本机 Linux 导出层 + 云端 Windows CI 全量）
3. 四件套同步：Protocol.h 常量 + CommandParser 路由/handler + SPEC.md 变更记录 + source/ipc/AGENTS.md 协议表

## 裁剪

- TDD 正常红绿（无裁剪）；本机 Linux 无法编译 CommandParser 全闭包（Win32 依赖），红灯验证用导出层闭包外的语法检查 + 云端 CI 全量红绿
- 双轴 review 正常执行（standard 档）
