# 第三方组件与来源声明（THIRD-PARTY NOTICES）

本发行版（ZSteamTool）按 GNU General Public License v3.0 分发，全文见 [`LICENSE`](LICENSE)。

## 一、代码来源

| 项目 | 仓库 | 许可 | 基线 |
|---|---|---|---|
| OpenSteamTool | https://github.com/OpenSteam001/OpenSteamTool | GPL-3.0 | `2a08b0b` |
| BetterSteamTools | https://github.com/madoiscool/BetterSteamTools | GPL-3.0 | `c7b435f` |
| huanyuejue/OpenSteamTool | https://github.com/huanyuejue/OpenSteamTool | GPL-3.0 | `f09a397` |

上述三项的 `LICENSE` 与本仓库为同一份 GPL-3.0 文本。版权归各项目贡献者所有。

本仓库对上述代码有修改；改了什么见 git 提交信息，逐版本变更见 `docs/changelog/`。

## 二、第三方库

随源码构建、通过 CMake 拉取的组件：

| 组件 | 许可 |
|---|---|
| Microsoft Detours | MIT |
| spdlog | MIT |
| toml++ | MIT |
| Lua (lua.org) | MIT |
| Protocol Buffers (Google) | BSD-3-Clause |

构建期获取，不随源码分发；版权归各自作者。

## 三、可选外部组件

**CloudRedirect**（云存档重定向，MIT）：不随本仓库分发。仅在用户自行提供 `cloud_redirect.dll` 且设置 `[cloud] enabled = true` 时加载；本仓库只含自己的宿主 shim（`src/Utils/CloudRedirect/CloudRedirectHost.*`）。

出处与取件说明见 [`README.md`](README.md)「可选外部组件：CloudRedirect」一节。其实现依赖对 `steamclient64.dll` 的特征码扫描，Steam 客户端大更新后可能失效，需自行重建。

## 四、免责

本软件按「现状」提供，不附带任何明示或默示担保。使用者应自行确认其使用方式符合所在地法律、平台服务条款与相关软件许可协议。
