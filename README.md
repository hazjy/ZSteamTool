<div align="center">
  <img src="docs/logo/logo-animated.svg" width="180" alt="ZSteamTool logo">

  <h1>ZSteamTool</h1>

  <p>
    <strong>Steam 游戏解锁器，基于 OpenSteamTool</strong>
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

## 说明

ZSteamTool 是注入 Steam 客户端的内核，共两个 DLL。用来解锁并下载你并不实际拥有的游戏与 DLC、处理联机会话身份，并让 D 加密游戏按你自己的账号保存进度。

| 组件 | 作用 |
|---|---|
| `OpenSteamTool.dll` | 主逻辑：Hook、配置、Lua 解析、票据与身份处理 |
| `xinput1_4.dll` | 加载器，Steam 启动时自动加载主 DLL，无需手动注入 |

配套图形界面 [OSTGUI](https://github.com/hazjy/OSTGUI) 负责清单源管理、入库、联机启动与 D 加密模式开关。内核是它的运行后端。

开发、构建、部署与子系统说明见 [`docs/dev/README.md`](docs/dev/README.md)。

## 第三方组件

代码来源与第三方组件的归属、各组件许可见 [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)。

## 相对上游的差异

| 领域 | 差异 |
|---|---|
| 下载 / 请求码 | 以清单投喂 `depotcache` 为正路（`<depot>_<gid>.manifest` 放入 `steam\depotcache\`，客户端只读根目录）；858 `OwnershipTicket` 有 Forge 兜底；manifest 请求码等待窗口 12s → 30s |
| D 加密身份 | 新增 `[denuvo] mode`（默认 `normal`，另有 `compat`），决定游戏在授权窗口之外看到哪个 SteamID，关系到存档与云存档绑到哪个账号 |
| 联机会话身份 | `-onlinefix` 默认 Spacewar(480)；`-onlinefix=<appid>` 可自定义会话身份 |
| 联机一致性 | 保留三件套：LobbyInvite 回调改写、覆盖层保持 480、Persona 好友数据改写 |
| 分发层 | 剔除 Tokeer（`bst://` 兑换码桥）与内核自更新，改为手动部署两个 DLL；不启用 eticket 在线铸造 |

## 安装

1. 备份 Steam 根目录下现有的 `OpenSteamTool.dll`、`xinput1_4.dll`。
2. 从发布包的 `Release\`（日常）或 `Debug\`（排障，日志更全）取两个 DLL，复制到 Steam 根目录覆盖。
3. 若 Steam 根目录残留旧版的 `dwmapi.dll` 代理，删除该文件。
4. 把 `opensteamtool.toml` 放到 Steam 根目录。升级用户不必替换：缺少 `[denuvo]` 段时默认就是 `normal`，覆盖反而会丢掉已改过的配置。
5. Lua 配置放到 `<Steam>\config\lua\`。要换目录就改 OSTGUI 的「Lua 路径」，或直接写 `opensteamtool.toml` 的 `[lua] paths`。内核只扫描一处，`config\st-plug-in` 永不读取。
6. 重启 Steam。

## 配置

`<Steam>\opensteamtool.toml`，改动后热重载，无需重启 Steam（`ConfigFileWatcher` 监听整文件变更）。完整模板与注释见 [`opensteamtool.example.toml`](opensteamtool.example.toml)。

| 小节 | 作用 |
|---|---|
| `[denuvo] mode` | `normal`（默认）只在 D 加密授权握手期间使用票据身份，其余时间按当前登录的账号运行，存档与云存档因此绑在自己账号上；`compat` 整场使用票据账号，供严格标题使用，代价是该游戏的用户数据绑到出票账号 |
| `[manifest]` | 请求码源与超时。`config/lua/manifest.lua` 里定义了 `fetch_manifest_code(_ex)` 时 Lua 优先 |
| `[log] level` | 日志级别。Debug 版写 `<Steam>\opensteamtool\*.log` |
| `[lua] paths` | Lua 配置目录。非空时只扫描这里（GUI 改「Lua 路径」会自动写入本行并热重载），留空则用默认 `<Steam>\config\lua` |
| `[inject]` | 可选的游戏进程注入，默认关 |
| `[cloud]` | 可选云存档重定向，默认关；OSTGUI 云存档页可部署随包 DLL 并写 Steam 760 配置，独立部署时自备 |
| `[presence]` | 未拥有游戏对好友的显示方式。`display = "spacewar"`（默认）播报真实游戏名，`"none"` 跳过全部广播改写，仅用于排查 |
| `[onlinefix]` | `env_session = true`（默认）按宿主会话的身份工作，可与 Steam 官方大厅互通；`false` 只保留 `-onlinefix` 命令行路线 |
| `[family] experimental_concurrent` | 家庭共享并发实验，默认 `false`。手动设为 `true` 并重启 Steam 才启用；只影响纯家庭共享（不走 Lua 假入库），服务端是否放行未验证 |
| `[remote]` | 自定义元数据镜像。默认镜像链首选 huanyuejue/steam-monitor，其次其 gh-proxy 入口、git.lua.tools、mmxlyo、OpenSteam001、madoiscool 及 jsDelivr；顺序以源码为准。表按 DLL 哈希缓存，命中时不联网 |

## 可选外部组件：CloudRedirect（云存档重定向）

`[cloud]` 是可选功能，默认关闭。OSTGUI 的「云存档」页提供 Steam 760 入口，校验并部署内嵌的 v2.7.0 `cloud_redirect.dll`，写入用户配置与 DLL 总闸；仅部署内核时需自备 DLL（见 [`opensteamtool.example.toml`](opensteamtool.example.toml) 的 `[cloud]` 段）。本仓库只含宿主 shim（`src/Utils/CloudRedirect/CloudRedirectHost.*`），不含引擎源码或二进制。启用后只把无有效许可的 Lua AppID 交给 CloudRedirect，真拥有与家庭共享游戏维持 Steam 官方云；许可状态变化会异步刷新注册集合。

原作者仓库 `Selectively11/CloudRedirect` 已于 2026-10-16 删除，作者不可达。出处：

| 用途 | 位置 |
|---|---|
| 维护仓库（改动在此） | <https://github.com/hazjy/CloudRedirect> |
| 参照（上游最终版 v2.6.5） | <https://github.com/huanyuejue/CloudRedirect> |
| 永久归档 | Software Heritage（最近一次完整抓取 2026-08-20）：<https://archive.softwareheritage.org/browse/origin/?origin_url=https%3A%2F%2Fgithub.com%2FSelectively11%2FCloudRedirect> |

它的实现按特征码 hook `steamclient64.dll`，Steam 客户端大更新后可能失效，原作者不会再有修复，需要用上面的源码自行构建（MIT，`cmake -B build -G "Visual Studio 17 2022" -A x64` → `build/Release/cloud_redirect.dll`）。

本内核仓库不附带任何 `cloud_redirect.dll` 副本。OSTGUI 主程序内嵌 huanyuejue/CloudRedirect v2.7.0 发布成品，由云存档页按 SHA-256 校验后部署；独立部署内核时自备 DLL 需留意来源：第三方改版可能改过行为，例如把重定向做到别的通道，与参照源码构建出来的不等价。

## 构建

要求 Windows 10/11、CMake 3.20+、Visual Studio（MSVC x64）。部分环境需要显式指定工具集，例如 VS 18 用 `v145`。

```powershell
build.bat                          # 自动探测生成器，构建 Release + Debug
set TOOLSET=v145 && build.bat      # 指定 MSVC 工具集（生成器为 Visual Studio 时生效）
```

产物是 `build\Release\` 与 `build\Debug\` 下各两个 DLL。

## 运行时

签名表与 IPC 元数据按客户端 DLL 的 SHA-256 取，命中本地缓存（`<Steam>\opensteamtool\{pattern,ipc}\<组件>\<sha>.toml`）时完全不联网。只有首次安装或 Steam 更新了客户端（哈希变化）才走内置镜像链取表。镜像全部不可达时仍可用旧缓存启动。需要强制刷新时配 `[remote] force_refresh = true`。

唯一例外只在签名表：本次启动确有钩子函数在缓存表里定位不到时（镜像方事后为同一哈希补发过表），内核会在后台异步重新获取一次并写回缓存。每个模块每会话最多一次，不阻塞启动，新表下次启动生效。Release 版不写日志，该行为没有提示；要确认请用 Debug 版看 `main.log` 里的 `stale cached table … refreshing once this session`。

## 已知限制

- 请求码：服务器已对非拥有者收口，能否下载取决于清单是否投喂成功（`depotcache` 与 Lua 取码两条路），不是所有游戏都能下。
- `compat` 模式下游戏用户数据绑定出票账号是协议层必然（eticket 内的 SteamID 由 Valve 签名，无法伪造），已有存档需自行迁移。
- eticket 在线铸造后端默认关闭，不随本仓库分发。
- Steam 客户端大更新期间 Hook 签名可能失效，需要重新适配，历史记录见 git 提交信息。
- Debug 版日志量大、性能略低，日常请用 Release。

## 免责声明

本项目仅供学习与研究。请自行确认使用方式符合所在地法律、平台服务条款与软件许可协议，因使用本工具产生的后果由使用者自行承担。本项目按 GPL-3.0 分发，不提供任何担保。
