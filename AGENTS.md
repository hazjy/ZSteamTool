# AGENTS.md

本文件供在本仓库工作的代码代理使用。开始改动前先读 [开发文档入口](docs/dev/README.md) 和 [架构总览](docs/dev/architecture.md)，再按任务查阅对应子系统文档。

## 常用验证

- 构建 Debug 和 Release：`build.bat`。
- 家庭并发策略自检：`cmake --build build --config Release --target family_policy_selftest`，运行 `build\Release\family_policy_selftest.exe`，退出码必须为 0。
- 文档检查：`powershell -ExecutionPolicy Bypass -File tools\doc-check.ps1`。
- 真实客户端或服务端行为只能通过实机确认；不要用纯逻辑自检给未执行的实机效果背书。

详细步骤见 [开发与验证](docs/dev/testing.md)。

## 修改原则

- 事实以当前源码和可复现结果为准；推断、历史实测和未验证风险要明确区分。
- 改动 Hook、签名目标、Lua/配置语义、票据或会话行为时，同步更新所属子系统文档及相关验证记录。
- 不把日志流水账、逐行地址、一次性运行数据写进长期文档；代码入口使用路径、类型名和函数名。
- 调试与 Release 的日志能力不同，涉及排障的改动要保证按文档路径能看到可诊断信息。
- 旧实现被替代后直接更新文档，不保留多份互相矛盾的说明。
