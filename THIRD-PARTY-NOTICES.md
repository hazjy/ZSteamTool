# 第三方组件与来源声明（THIRD-PARTY NOTICES）

本发行版（ZSteamTool）是 OpenSteamTool 的衍生作品，按 GNU General Public License v3.0 分发（全文见 [`LICENSE`](LICENSE)）。以下为来源与第三方组件的归属说明。

## 一、代码来源

### 1. OpenSteamTool

| 项 | 内容 |
|---|---|
| 仓库 | https://github.com/OpenSteam001/OpenSteamTool |
| 许可 | GNU GPL v3.0 |
| 基线 | 提交 `2a08b0b`（本仓库的代码起点） |
| 版权 | Copyright (C) OpenSteamTool contributors |

### 2. BetterSteamTools

| 项 | 内容 |
|---|---|
| 仓库 | https://github.com/madoiscool/BetterSteamTools |
| 许可 | GNU GPL v3.0 |
| 基线 | 提交 `c7b435f`（其主体改动已对齐并入本仓库） |
| 版权 | Copyright (C) BetterSteamTools contributors |

### 3. huanyuejue/OpenSteamTool

| 项 | 内容 |
|---|---|
| 仓库 | https://github.com/huanyuejue/OpenSteamTool |
| 许可 | GNU GPL v3.0 |
| 基线 | 提交 `f09a397` |
| 版权 | Copyright (C) huanyuejue contributors |

许可一致性：该仓库的 `LICENSE` 与本仓库 `LICENSE` 逐字节一致（sha256 `3972DC9744F6499F0F9B2DBF76696F2AE7AD8AF9B23DDE66D6AF86C9DFB36986`），因此合并代码不产生额外许可义务。

照搬范围（按本仓库结构改写，非逐字复制）：

- `src/Pipe/Features/DenuvoAuth/DenuvoAuth.cpp`：授权窗口结束时整票持久化 —— 所有权票取自 Steam 的 ConfigStore（`apptickets\<appid>`）、加密票取自凭据库、身份取自所有权票内部的 SteamID 字段。
- `src/Hook/Hooks_IPC_ISteamUser.cpp`：从 `GetEncryptedAppTicket` 的原生响应里采集加密票。

本仓库相对该基线的差异：保留 `EticketClient` 铸造分支及其优先级；捕获条件改用 `HasDepot(appId, false)` 而非单参版本；未采用其删除 `CheckAppOwnership` 早期返回的改动。

本仓库对上述全部代码进行了修改（下载链路、D 加密身份模式、联机会话身份、分发层裁剪等）。修改内容与上游对齐方式见各次提交信息；逐版本变更见 `docs/changelog/`。

## 二、第三方库

随源码构建、通过 CMake 拉取的第三方组件及其许可：

| 组件 | 许可 |
|---|---|
| Microsoft Detours | MIT License |
| spdlog | MIT License |
| toml++ | MIT License |
| Lua (lua.org) | MIT License |
| Protocol Buffers (Google) | BSD-3-Clause |

构建系统会在配置阶段获取这些依赖；其版权与许可声明归各自作者所有。

## 三、可选外部组件（不随本仓库分发）

- **CloudRedirect**（云存档重定向）：MIT License。
  - 仅当用户自行提供 `cloud_redirect.dll` 并设置 `[cloud] enabled = true` 时由本工具加载；本仓库只包含自己的宿主 shim（`src/Utils/CloudRedirect/CloudRedirectHost.*`），不含其源码。
  - 上游状况：原作者仓库（`github.com/Selectively11/CloudRedirect`）已于 2026-10-16 删除，作者不可达。
  - 维护仓库（本项目使用的分支，改动在此）：`github.com/hazjy/CloudRedirect`（fork 自下面的保真分支）。
  - 保真参照（社区保留分支，源码 = 上游最终版 v2.6.5，代码零改动）：`github.com/huanyuejue/CloudRedirect`；引用保真源码请用提交 `bc5e38a`（其 v2.6.5 tag 指向自身 CI 提交，勿当上游 tag）。
  - 完整出处表与注意事项见 [`README.md`](README.md)「可选外部组件：CloudRedirect」一节。
  - 注：其实现依赖对 `steamclient64.dll` 的特征码扫描，Steam 客户端大更新后可能失效，需由该源码自行重建。

## 四、免责声明

本软件按「现状」提供，不附带任何明示或默示担保。使用者应自行确认其使用方式符合所在地法律、平台服务条款与相关软件许可协议。
