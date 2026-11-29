# ZSteamTool v1.2.3 —— 装包许可放行与库刷新修复

> 适用版本：v1.2.3（对比 v1.2.2）

## 新增

- **装包时放行 lua 里配过的 depot 许可**（首次运行时自动生效）：Steam 在拿到 depot 列表**之前**就逐个判断"这个用户对这个 depot 有没有许可"，没有列表时一律不通过，装出来的东西是空的。现在拦下这个判断，lua 里配过的 depot 直接放行，不再依赖 Steam 先算好列表。签名表里没有这一条时这个钩子不安装，行为与之前一致。参考 @huanyuejue（`fa4b8e2`）与 @pvzcxw/OpenSteamTool-plus 的同名实现。
- **签名表新增镜像源**：首选 @huanyuejue/steam-monitor，其次它的 gh-proxy 前缀（本机直连 GitHub raw 常被 TLS 层拦），@luatools 的自动跟踪源降到第三。huanyuejue 的表比 luatools 全，本版需要的装包许可签名只在它那里有。

## 改进

- **库刷新改用「新建」语义**：新入库的 app 通知 Steam 时用 `AddedOrCreated` 而不是 `AppInfoOrConfig`。前者是"这个 app 刚出现"，Steam 会把它当新条目建进库里；后者只更新已有条目，未安装的新游戏因此一直刷不出来。参考 @huanyuejue（`4712e06`）。
- **库刷新的移除列表补完即清**：全量重建时把下架 id 补进 `removed_appid` 之后立刻清空。原先攒着不清，之后每次重建都带着"有东西被移除"的标记，Steam 会忽略同批里新增的条目。参考 @huanyuejue（`4712e06`）。
- **未安装游戏的补齐通道会重试**：许可注入发生在启动第 5 秒，那时 Steam 的 app 信息表还没建好，原先查不到就永久丢弃，整批补充静默失效。现在给 30 秒宽限期，期间每帧重试；超时才放弃并记一条警告。本机实测同一批 160 个 id，修复前 0 个推成功，修复后 60 个成功、100 个确认为纯 depot id。

## 修复

- **带壳的 D 加密游戏启动后无进程窗口**：取当前应用 ID 时，这类游戏在验票阶段管道还没建好，查出来是 0，于是许可与票据处理全部被跳过。现在启动游戏的那一刻就把应用 ID 记下来，之后现场查不到时用它兜底。参考 @huanyuejue（`138995f`）。
- **成就接口地址失效**：`stats.opensteamtool.com` 已停服（返回 403 或 Cloudflare 530），换到 `stats.luastools.xyz`。**这一条只消除日志里的报错，不解决成就显示**：新版客户端的成就请求带 schema 哈希，内核按设计直接放行，走不到取账号这一步。

## 升级方式

- 完全退出 Steam（托盘图标也要退出）。
- 把 `Release\` 里的 `OpenSteamTool.dll`、`dwmapi.dll`、`xinput1_4.dll` 覆盖到 Steam 根目录（`steam.exe` 所在文件夹），覆盖前先备份原文件。
- 重新启动 Steam。配置、lua 与已入库游戏都不受影响，无需重新入库。
- **装包许可放行需要签名表里有对应条目**：首次启动会自动从新的首选镜像源取表；若日志出现「当前签名表没有这一条，跳过安装」，把 `<Steam>\opensteamtool\pattern\steamclient\` 下对应的 toml 删掉后重启 Steam，会重新下载完整表。

---

[![](https://img.shields.io/badge/powered_by-dsh-4D6BFE?style=flat-square&logo=deepseek&logoColor=white)](https://github.com/deepseek-ai/deepseek-harness)
