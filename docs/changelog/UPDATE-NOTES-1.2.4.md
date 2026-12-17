# ZSteamTool v1.2.4 —— 移除 dwmapi.dll 代理与 D 加密切号授权修复

> 适用版本：v1.2.4（对比 v1.2.3）

## 更改

- **移除 `dwmapi.dll` 代理**：旧版随包分发的 `dwmapi.dll` 与更新后的 Steam 客户端冲突，会导致启动时报「Failed to load steamui.dll」。本版发布包只包含 `OpenSteamTool.dll`、`xinput1_4.dll` 两个 DLL，由 `xinput1_4.dll` 加载内核；删除旧代理后，Steam 会改用系统自带的 `dwmapi.dll`。

## 修复

- **D 加密游戏切号授权的凭证不完整**：授权窗口结束时，现在会保存本次验证用到的所有权票、Steam 返回过的加密票与 SteamID，三样取自同一个账号的同一次会话；Steam 未返回加密票的标题只保存其余两项。此前只保存所有权票与 SteamID，加密票不会落盘，切号后可能缺少可用加密票，或票据与身份来自不同账号。`normal` 与 `compat` 模式现在都会保存整套凭证，`normal` 在授权窗口外仍使用当前登录账号，存档与云存档归属不变。
- **有正版或家庭共享许可的账号未保存、也读不到自己的票**：Steam 将游戏认作已拥有后，内核此前会把它排除在票据处理之外，导致正版账号启动游戏时真票未落盘，授权窗口内也读不到自己保存的票。现在按游戏是否在 Lua 配置中判断，并直接认可服务端返回的有效许可，正版与家庭共享会话都能保存并读回凭证。
- **游戏未请求加密票时误报持久化不完整**：部分 D 加密游戏整场不请求加密票，凭证库没有加密票属于正常情况。现在 Debug 日志记为 `eticket=absent`，不再报 `persist incomplete`；只有实际写票失败才报不完整。

## 升级方式

- 完全退出 Steam（托盘图标也要退出）。
- 删除 Steam 根目录里的旧 `dwmapi.dll`。
- 把 `Release\` 里的 `OpenSteamTool.dll`、`xinput1_4.dll` 覆盖到 Steam 根目录，覆盖前先备份原文件。
- 重新启动 Steam。配置、Lua 与已入库游戏不受影响，无需重新入库。
- **切号授权需要重新完成一次授权**：本版才采集加密票并整套保存。此前做过切号的用户，升级后用有正版或家庭共享许可的账号启动目标游戏，等授权窗口结束，再换回自己的账号。

## 注意

- 只覆盖两个新 DLL 而保留旧 `dwmapi.dll`，启动报错仍会出现；不要从旧版发布包补回该文件。
- 旧版 OSTGUI 仍按三个 DLL 判断注入状态，只升级内核时可能显示「未注入」；需要搭配支持两 DLL 的 OSTGUI 版本。

---

[![](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)](https://github.com/deepseek-ai/deepseek-harness)
