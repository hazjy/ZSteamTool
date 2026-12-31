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

## 功能特性

### 项目基础
- 基于 OpenSteamTool（代码起点）继续维护，并合并 BetterSteamTools 等同源上游的改动，按 GPL-3.0 分发
- 配套图形界面 [OSTGUI](https://github.com/hazjy/OSTGUI) 负责清单源管理、入库、联机启动与 D 加密模式开关，内核是它的运行后端

### 核心解锁
- 解锁未拥有的游戏及其 DLC，并通过 Lua 配置自动加载仓库解密密钥
- 使用 `addtoken` 添加访问令牌，解锁需要令牌的保护游戏或 DLC
- 使用 `setManifestid` 固定 manifest GID，阻止特定游戏或 depot 被更新
- 使用 `setLegacyCdKey` 提供旧式 CD Key
- 清单由用户或 OSTGUI 投喂到 `<Steam>\depotcache\`；内核不下载清单，只提供许可、解密密钥、GID 覆盖与清单请求码
- 清单请求码由 Lua 的 `fetch_manifest_code` / `fetch_manifest_code_ex` 获取，未定义时使用 `[manifest] url` 指定的上游接口

### 热重载
- 在 Lua 监视目录中添加、修改、删除 Lua 文件会自动触发重载，无需重启 Steam
- 内核配置 `opensteamtool.toml` 同样会在改动后热重载

### 库与界面
- 假入库的 App 会自动加入 Steam 库，删除 Lua 配置后自动移出
- 修复热重载新增未安装游戏时整批缺席的问题，并保留原生 appinfo 刷新流程
- 修复假授权 DLC 因购买时间被误判而反复显示“新 DLC 已添加至您的账户”

### 注入
- 通过 `[inject]` 配置可选游戏进程库注入
- 配置 `enabled`、`library_x64` 和 `library_x86`；注入库必须与目标进程架构匹配，路径可以是绝对路径或相对于 Steam 根目录

### 家庭共享
- Lua 假入库游戏可绕过家庭共享限制运行，且不按真实 AppID 占用出借方名额
- 可选实验项 `[family] experimental_concurrent` 支持纯家庭共享游戏并发游玩
- 并发实验默认关闭，包含许可叠加、共享锁与停玩通知处理；需设为 `true` 并重启 Steam 才启用，服务端是否接受未验证

### 兼容 Denuvo 和 SteamStub 保护的游戏
- SteamStub 保护的游戏不需要显式 `AppTicket`，内核可复用本地 ConfigStore 令牌伪造请求的 AppID
- 使用 Lua 的 `setAppTicket(appid, "hex")` 和 `setETicket(appid, "hex")` 将票写入平台凭据存储
- 响应的所有权票会被捕获并缓存，后续请求可使用该票源
- 新增 `[denuvo] mode`：
  - `normal`（默认）：只在授权握手期间使用票据账号，其余时间按当前登录账号运行，存档与云存档归自己账号
  - `compat`：整场使用票据账号，供严格校验 SteamID 的游戏使用；该游戏的用户数据与云存档会归到出票账号
- `forcedenuvo(appid)` 可跳过保护扫描并强制按 Denuvo 游戏处理

#### 使用 `extract_tickets` 提取令牌

在 Steam 运行并登录到**拥有**目标游戏的账户的机器上运行：

```powershell
build\tools\Release\extract_tickets.exe 1361510
```

工具会加载本机 `steamclient64.dll`，在当前目录的 `<AppId>\` 下生成：

- `appticket.bin`：原始所有权票
- `eticket.bin`：原始加密票
- `tickets.txt`：十六进制摘要

将摘要粘贴到 Lua：

```lua
setAppTicket(1361510, "14000000...")
setETicket(1361510, "...")
```

无法获取的票写为 `appticket:null` / `eticket:null`。从非拥有账户提取的票无效。

### 统计和成就
- 为未拥有的游戏提供统计与成就数据
- 使用 `setStat(appid, "steamid")` 指定使用哪个 SteamID 的数据
- 未配置 `setStat` 且 `[stats] enable_api = true`（默认）时，查询 `https://stats.luastools.xyz/{appid}`
- 优先级：`setStat` > stats API > 默认 SteamID `76561198028121353`
- 未受 Lua 管辖的 App 与 Steam 真拥有的游戏不被改写

### 联机会话
- 在 Steam 启动参数中添加 `-onlinefix` 启用基于 Spacewar(480) 的在线游戏
- `-onlinefix=<appid>` 可自定义会话身份，`-realappid` 可抑制 P2P 启动后的 `GetAppID` 切回真实 AppID
- 支持环境变量会话，默认启用 `[onlinefix] env_session = true`：由 OnlineHost 等外部启动器设置 `SteamAppId`、`SteamGameId`、`SteamOverlayGameId` 后拉起游戏，不经过 Steam 启动
- 环境变量会话会让客户端内部对当前进程的 AppID 判断与会话身份一致，可使用 Steam 官方大厅匹配
- 保留 `-onlinefix` 的三项一致性处理：LobbyInvite 回调改写、覆盖层保持 480、Persona 好友条目改写
- `[presence] display` 控制未拥有游戏对好友的显示方式：
  - `spacewar`（默认）：播报真实游戏名
  - `none`：跳过全部广播改写，仅用于排查

### 元数据与客户端兼容
- 不再内置固定字节签名，签名表与 IPC 元数据按 `steamclient64.dll`、`steamui.dll` 的 SHA-256 获取
- 表缓存到 `<Steam>\opensteamtool\{pattern,ipc}\<组件>\<sha256>.toml`，命中缓存时不联网
- 缓存缺失、坏表或配置 `force_refresh = true` 时从镜像链获取
- 默认镜像链：huanyuejue/steam-monitor 及其 gh-proxy 入口、git.lua.tools、mmxlyo、OpenSteam001、madoiscool 与 jsDelivr；顺序以源码为准
- 需要使用自有镜像时，通过 `[remote] url_template` 替换内置链
- 某个 Hook 函数在缓存表中缺失时，仅对对应模块后台重取一次，不阻塞 Steam 启动；新表在下次启动生效

### 可选外部组件
- **CloudRedirect**：云存档重定向的可选外部组件，候选仓库：
  - <https://github.com/hazjy/CloudRedirect>（fork）
  - <https://github.com/huanyuejue/CloudRedirect>
- 内核与 OSTGUI 均不附带 `cloud_redirect.dll`，启用 `[cloud]` 时需自备 DLL 并在配置中指定路径

### 分发与裁剪
- 剔除 Tokeer（`bst://` 兑换码桥）与内核自更新，改为手动部署两个 DLL
- 不启用 eticket 在线铸造；仅配置了 `setEticketUrl` 或编译期 `OST_ETICKET_URL` 时才请求外部铸造服务
- 两个 DLL：
  - `OpenSteamTool.dll`：主逻辑，Hook、配置、Lua、票据与身份处理
  - `xinput1_4.dll`：加载器，Steam 启动时自动加载主 DLL

## 使用方法

1. 备份 Steam 根目录现有的 `OpenSteamTool.dll`、`xinput1_4.dll`
2. 从发布包的 `Release\`（日常）或 `Debug\`（排障，日志更全）复制两个 DLL 到 Steam 根目录
3. 若残留旧版 `dwmapi.dll` 代理，删除该文件
4. 将 `opensteamtool.example.toml` 复制为 `<Steam>\opensteamtool.toml`；升级用户可保留现有配置
5. Lua 配置放到 `<Steam>\config\lua\`，或在 `[lua] paths` 指定其他目录
6. 重启 Steam

Lua 示例：

```lua
addappid(1361510) -- 解锁 AppID 为 1361510 的游戏
addappid(1361511, 1, "5954562e...") -- 解锁仓库并设置 depotKey
addtoken(1361510, "2764735786934684318") -- 为受限 App 添加访问令牌

setManifestid(1361511, "5656605350306673283") -- 固定 depot 的 manifest GID，大小默认为 0
setManifestid(1361511, "5656605350306673283", 12345678) -- 指定 manifest 大小

setAppTicket(1361510, "0100000000000000...")
setETicket(1361510, "0100000000000000...")
setStat(1361510, "76561197960287930")

forcedenuvo(1361510) -- 强制按 Denuvo 游戏处理
addprocess(1361510, "game.exe") -- 为指定 AppID 添加进程识别
setEticketUrl("https://your-backend/eticket") -- 配置可选在线铸造地址
```

所有注册的 Lua 函数名不区分大小写，例如 `setAppTicket`、`setappticket`、`SETAPPTICKET` 等价。

## 配置（可选）

将 `opensteamtool.example.toml` 放在 Steam 根目录并命名为 `opensteamtool.toml`。不存在时使用默认值，不会自动创建。配置文件在 Steam 运行时被监听，有效改动会热重载。

```toml
[log]
level = "info"

[manifest]
url = "opensteamtool"
timeout_resolve_ms = 5000
timeout_connect_ms = 5000
timeout_send_ms = 10000
timeout_recv_ms = 10000

[stats]
enable_api = true

[presence]
display = "spacewar"

[lua]
paths = []

[inject]
enabled = false
# library_x64 = "OpenSteamTool.GameHook.x64.dll"
# library_x86 = "OpenSteamTool.GameHook.x86.dll"

[cloud]
enabled = false
# library = "cloud_redirect.dll"

[denuvo]
mode = "normal"

[remote]
# url_template = "https://your.server/{channel}/{component}/{sha256}.toml"
# force_refresh = false

[onlinefix]
env_session = true

[family]
experimental_concurrent = false
```

完整配置项与注释见 [`opensteamtool.example.toml`](opensteamtool.example.toml)。

### 通过 Lua 获取 Manifest

支持两个清单请求码函数：

- `fetch_manifest_code(gid)`：只接收 manifest GID
- `fetch_manifest_code_ex(app_id, depot_id, gid)`：接收 AppID、DepotID 与 GID，推荐使用

Lua 还可使用两个 HTTP 辅助函数：

| 函数 | 签名 | 返回值 |
|---|---|---|
| `http_get` | `http_get(url [, headers])` | `body, status_code`，失败返回 `nil, error` |
| `http_post` | `http_post(url, body [, headers])` | `body, status_code`，失败返回 `nil, error` |

`headers` 是可选表，例如 `{["Key"]="Value"}`。

## 构建

### 要求

- Windows 10/11 x64
- CMake 3.20+
- Visual Studio 的 MSVC x64 工具链，例如 VS 2022 或 VS 18

### 构建命令

```powershell
build.bat
```

```powershell
set TOOLSET=v145 && build.bat
```

默认构建 Release 与 Debug，并额外构建 `extract_tickets`。依赖项为 Lua 5.5、Detours、spdlog、protobuf 与 tomlplusplus，优先使用 `.deps` 下的预填源码。

### 输出

- Debug：`build\Debug\OpenSteamTool.dll`、`build\Debug\xinput1_4.dll`
- Release：`build\Release\OpenSteamTool.dll`、`build\Release\xinput1_4.dll`
- 票据工具：`build\tools\<Config>\extract_tickets.exe`

## 调试日志

Debug 版在 `<Steam>\opensteamtool\` 下写入模块日志；Release 版不编译日志。

| 文件 | 内容 |
|---|---|
| `main.log` | 初始化、配置加载、元数据加载 |
| `ipc.log` | IPC 接口分发与身份改写 |
| `netpacket.log` | 网络包收发与处理 |
| `manifest.log` | 请求码获取与清单相关处理 |
| `decryptionkey.log` | 仓库解密密钥注入 |
| `keyvalue.log` | KeyValues 处理 |
| `misc.log` | 引擎指针捕获与 AppID 解析 |
| `achievement.log` | UserStats 请求与成就数据改写 |
| `pics.log` | PICS 请求与分类 |
| `package.log` | 包注入、许可判定与热重载增删 |
| `onlinefix.log` | 联机会话与大厅处理 |
| `richpresence.log` | 好友状态改写 |
| `steamui.log` | SteamUI 钩子与库条目刷新 |
| `pipe.log` | 管道握手、进程识别、Denuvo 授权 |
| `platform.log` | 平台层日志 |
| `inject.log` | 可选的游戏进程注入 |

日志级别由 `[log] level` 控制。

## 第三方组件与许可

第三方组件来源与许可证见 [`THIRD-PARTY-NOTICES.md`](THIRD-PARTY-NOTICES.md)。开发、构建与子系统说明见 [`docs/dev/README.md`](docs/dev/README.md)。

## 免责声明

本项目仅供学习与研究，不包含游戏文件、清单文件或受版权保护的内容。请自行确认使用方式符合所在地法律、平台服务条款与软件许可协议，并支持正版。因使用本工具产生的后果由使用者自行承担。本项目按 GPL-3.0 分发，不提供任何担保。
