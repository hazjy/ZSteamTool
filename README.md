<div align="center">
  <img src="docs/logo/logo-animated.svg" width="180" alt="ZSteamTool logo">

  <h1>ZSteamTool</h1>

  <p>
    <strong>Steam 解锁工具内核（OpenSteamTool 定制发行版）</strong>
  </p>

  <p>
    <img src="https://img.shields.io/badge/C%2B%2B-20%2B-2ea44f?logo=cplusplus&logoColor=white" alt="C++ 20+">
    <img src="https://img.shields.io/badge/CMake-3.20%2B-2ea44f?logo=cmake&logoColor=white" alt="CMake 3.20+">
    <img src="https://img.shields.io/badge/Windows-only-d73a49?logo=windows&logoColor=white" alt="Windows only">
    <img src="https://img.shields.io/badge/License-GPL--3.0-blue" alt="GPL-3.0">
  </p>

  <p>
    配套图形界面：<a href="https://github.com/hazjy/OSTGUI"><b>OSTGUI</b></a>
  </p>
</div>

## 这是什么

ZSteamTool 是一个注入 Steam 客户端的内核（三个 DLL），用来解锁并下载未入库的游戏 / DLC、处理联机会话身份、以及让 D 加密游戏按你**自己的账号**保存进度。

| 组件 | 作用 |
|---|---|
| `OpenSteamTool.dll` | 主逻辑（Hook、配置、Lua 解析、票据与身份处理） |
| `dwmapi.dll` / `xinput1_4.dll` | 加载器（Steam 启动时自动加载 `OpenSteamTool.dll`，无需手动注入） |

配套的图形界面 **[OSTGUI](https://github.com/hazjy/OSTGUI)**（清单源管理、入库、联机启动、D 加密模式开关等）；本内核是它的运行后端，两者配合使用。

## 与上游的关系（必读）

本仓库是以下项目的**衍生作品**，全部按 **GPL-3.0** 分发：

| 项目 | 说明 | 基线提交 |
|---|---|---|
| [OpenSteamTool](https://github.com/OpenSteam001/OpenSteamTool) | 原始上游，本仓库的代码起点 | `2a08b0b` |
| [BetterSteamTools](https://github.com/madoiscool/BetterSteamTools) | 同源 fork，主体改动已对齐并入 | `c7b435f` |
| [huanyuejue/OpenSteamTool](https://github.com/huanyuejue/OpenSteamTool) | 切号授权的整票持久化与 eticket 采集取自这里 | `f09a397` |

- 许可证与版权归属见 [`LICENSE`](LICENSE) 与 [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)；
- 改了哪些地方、后续如何跟上上游：**见本仓库的 git 提交信息**（每个适配 / 移植提交都写明依据）；
- 上游原始文档与技术说明不在本仓库，需要时直接从上游仓库读取。

## 本发行版相对上游的差异

| 领域 | 差异 |
|---|---|
| 下载 / 请求码 | 服务器收口环境下以**清单投喂 depotcache**为正路（`<depot>_<gid>.manifest` 放入 `steam\depotcache\`，客户端只读根目录）；858 `OwnershipTicket` 增加 **Forge 兜底**，manifest 请求码等待窗口 12s → 30s |
| D 加密身份 | 新增 `[denuvo] mode`（**normal 默认** / compat），决定游戏在授权窗口外看到哪个 SteamID —— 关系到存档 / 云存档绑定到哪个账号，详见下文 |
| 联机会话身份 | `-onlinefix` 默认 Spacewar(480)；`-onlinefix=<appid>` 可自定义会话身份（挑带 Steam Input 手柄配置的免费 AppID） |
| 联机一致性 | 保留本地三件套：LobbyInvite 回调改写、覆盖层保持 480、Persona 好友数据改写 |
| 分发层 | 剔除 Tokeer（`bst://` 兑换码桥）与内核自更新，改为手动部署三 DLL；未启用 eticket 在线铸造后端 |

## 安装

1. 备份 Steam 根目录下现有的 `OpenSteamTool.dll`、`dwmapi.dll`、`xinput1_4.dll`；
2. 从发布包的 `Release\`（日常）或 `Debug\`（排障，日志更全）取三个 DLL，复制到 Steam 根目录覆盖；
3. 配置模板 `opensteamtool.toml` 放到 Steam 根目录（**升级用户不必替换**：缺少 `[denuvo]` 段时默认即 `normal`，覆盖反而会丢掉你已改过的配置）；
4. Lua 配置放到 `<Steam>\config\lua\`；要换目录就在 OSTGUI 的「Lua 路径」里改，或直接写 `opensteamtool.toml` 的 `[lua] paths`（**内核只扫描一处**，`config\stplug-in` 永不读取）；
5. 重启 Steam。

## 配置

`<Steam>\opensteamtool.toml`，**改动后热重载，无需重启 Steam**（`ConfigFileWatcher` 监听整文件变更）。完整模板与注释见 [`opensteamtool.example.toml`](opensteamtool.example.toml)。

| 小节 | 作用 |
|---|---|
| `[denuvo] mode` | `normal`（默认）= 仅 D 加密授权握手期间使用票据身份，其余时间按**你当前登录的账号**运行 → 游戏存档 / 云存档绑定你自己的账号；`compat` = 整场使用票据账号（严格标题用，**代价是该游戏用户数据绑定出票账号**） |
| `[manifest]` | 请求码源与超时；若 `config/lua/manifest.lua` 定义了 `fetch_manifest_code(_ex)`，Lua 优先 |
| `[log] level` | 日志级别（Debug 版写 `<Steam>\opensteamtool\*.log`） |
| `[lua] paths` | Lua 配置目录；**非空时只扫描这里**（GUI 改「Lua 路径」会自动写入本行并热重载），留空则用默认 `<Steam>\config\lua` |
| `[inject]` | 可选的游戏进程注入（默认关） |
| `[cloud]` | 可选云存档重定向（需自备 `cloud_redirect.dll`，默认关） |
| `[presence]` | 未拥有游戏对好友的显示方式：`display = "spacewar"`（默认，播报真实游戏名）或 `"none"`（跳过全部广播改写，仅用于排查） |
| `[onlinefix]` | 联机会话：`env_session = true`（默认）表示按宿主会话的身份工作，可与 Steam 官方大厅互通；`false` 只保留 `-onlinefix` 命令行路线 |
| `[remote]` | 自定义元数据镜像（默认走内置镜像链：`git.lua.tools` 优先，另有 GitHub / jsDelivr 兜底；表按 DLL 哈希缓存，命中时不联网，例外情况见下文） |

## 可选外部组件：CloudRedirect（云存档重定向）

`[cloud]` 是**可选**功能：需要用户**自备 `cloud_redirect.dll`**（放到 Steam 根目录，见 [`opensteamtool.example.toml`](opensteamtool.example.toml) 的 `[cloud]` 段），默认关闭；本仓库只含自己的宿主 shim（`src/Utils/CloudRedirect/CloudRedirectHost.*`），**不含它的源码**。

**上游已删库**：原作者仓库 `Selectively11/CloudRedirect` 于 **2026-10-16** 删除（API 404），作者不可达。出处与维护现状：

| 用途 | 位置 |
|---|---|
| **维护仓库（改动在此）** | <https://github.com/hazjy/CloudRedirect> |
| 保真参照（源码 = 上游最终版 v2.6.5，代码零改动） | <https://github.com/huanyuejue/CloudRedirect> —— 引用保真源码请用提交 **`bc5e38a`**；**别用它的 `v2.6.5` tag**（那指向该分支自己的 CI 提交） |
| 永久归档 | Software Heritage（最近一次完整抓取 2026-08-20）：<https://archive.softwareheritage.org/browse/origin/?origin_url=https%3A%2F%2Fgithub.com%2FSelectively11%2FCloudRedirect> |
| 本机克隆 | 无（2026-11-17 清理已删；要用时按上表重 clone） |

两点注意：

- 它的实现**按特征码 hook `steamclient64.dll`**，Steam 客户端大更新后可能失效；原作者不会再有修复 → 需**用上面的源码自行构建**（MIT 许可，`cmake -B build -G "Visual Studio 17 2022" -A x64` → `build/Release/cloud_redirect.dll`）。
- 本项目**不附带**任何 `cloud_redirect.dll` 副本。自备 DLL 时请留意来源：第三方改版可能改了行为（例如把重定向实现到别的通道），与上面保真源码构建出来的**不等价**；要原版行为就用保真源码自建。

许可证与版权归属见 [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)。

## 构建

**要求**：Windows 10/11、CMake 3.20+、Visual Studio（MSVC x64）。部分环境需要显式指定工具集，例如 VS 18 用 `v145`。

```powershell
build.bat                          # 自动探测生成器，构建 Release + Debug
set TOOLSET=v145 && build.bat      # 指定 MSVC 工具集（生成器为 Visual Studio 时生效）
```

产物：`build\Release\` 与 `build\Debug\` 下各三个 DLL（`OpenSteamTool.dll`、`dwmapi.dll`、`xinput1_4.dll`）。

**运行时**：签名表与 IPC 元数据按**客户端 DLL 的 SHA-256** 取，命中本地缓存（`<Steam>\opensteamtool\{pattern,ipc}\<组件>\<sha>.toml`）时**完全不联网**；只有首次安装、或 Steam 更新了客户端（哈希变化）才走内置镜像链取表。全部镜像不可达时仍可用旧缓存启动。需要强制刷新时配 `[remote] force_refresh = true`。

**唯一例外（仅签名表）**：本次启动确有钩子函数在缓存表中无法定位时（镜像方事后为同一哈希补发过表），内核会在**后台异步**重新获取一次并写回缓存。每个模块每会话最多一次，**不阻塞启动**，新表于**下次启动**生效。Release 版不写日志，该行为无提示；如需确认，请使用 Debug 版查看 `main.log` 中的 `stale cached table … refreshing once this session`。

## 已知限制

- **请求码**：服务器已对非拥有者收口，能否下载取决于清单是否投喂成功（`depotcache` 与 Lua 取码两条路），不是所有游戏都能下；
- **`compat` 模式**下游戏用户数据绑定出票账号是**协议层必然**（eticket 内的 SteamID 由 Valve 签名，无法伪造），已有存档需自行迁移；
- **eticket 在线铸造**后端默认关闭（不随本仓库分发）；
- **Steam 客户端大更新**期间 Hook 签名可能失效，需要重新适配（本发行版自担，历史适配记录见 git 提交信息）；
- Debug 版日志量大、性能略低，日常请用 Release。

## 免责声明

本项目仅供**学习与研究**使用。请自行确认你的使用方式符合所在地法律、平台服务条款与软件许可协议；因使用本工具产生的任何后果由使用者自行承担。

本项目按 GPL-3.0 分发，**不提供任何担保**。上游作者与本发行版维护者均不对使用后果负责。
