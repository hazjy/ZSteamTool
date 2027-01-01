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
- 基于 OpenSteamTool 与 BetterSteamTools 等上游开源项目，按 GPL-3.0 分发
- 配套图形界面 [OSTGUI](https://github.com/hazjy/OSTGUI) 负责清单源管理、入库、联机启动与 D 加密模式开关，内核是它的运行后端

### 核心解锁
- 解锁未拥有的游戏及其 DLC，并通过 Lua 配置自动加载仓库解密密钥
- 使用 `addtoken` 添加访问令牌，解锁需要令牌的保护游戏或 DLC
- 使用 `setManifestid(depotId, gid)` 按 depot 固定 manifest GID，阻止对应 depot 被更新
- 使用 `setLegacyCdKey` 提供旧式 CD Key
- 清单由用户或 OSTGUI 投喂到 `<Steam>\depotcache\`；内核不下载清单，只提供许可、解密密钥、GID 覆盖与清单请求码
- 清单请求码优先由 Lua 的 `fetch_manifest_code` / `fetch_manifest_code_ex` 获取，Lua 未给出结果时回落到 `[manifest] url` 指定的上游接口

### 热重载
- 在 Lua 监视目录中添加、修改、删除 Lua 文件会自动触发重载，无需重启 Steam
- 多数内核配置项在 `opensteamtool.toml` 改动后热重载，例外见配置一节

### 库与界面
- 假入库的 App 会自动加入 Steam 库，删除 Lua 配置后自动移出

### 注入
- 通过 `[[inject]]` 数组配置可选游戏进程库注入，每项必须提供 `path`；被注入的 DLL 必须与目标进程架构匹配
- `path` 可以是绝对路径，也可以是相对 Steam 根目录的路径
- `all_games` 默认为 `false`，只对 Lua 已解锁的游戏生效；设为 `true` 且未设置筛选条件时对所有识别出的游戏进程生效
- `when_appids = [AppID, ...]` 限定适用的 AppID，`when_cmdline = "..."` 要求游戏命令行包含指定子串；两项可同时使用

### 家庭共享
- 家庭共享与借用是 Steam 面向正版游戏的许可类型；Lua 假入库不是家庭共享，也不属于以下并发策略的作用对象
- 默认关闭的实验项 `[family] experimental_concurrent = true` 并重启 Steam 后，对真实共享或借用、未过期且未走 Lua 假入库分支的许可，在客户端升级共享状态，并改写已升级 App 的共享占用上报；停玩确认仅针对已升级且在玩的 App
- 实验开启期间，`BIsSubscribedFromFamilySharing` 对任意非零 AppID 返回 `false`，入站共享库锁状态、停玩通知与运行应用列表的清理对客户端全局生效，并非逐游戏生效
- 服务端是否接受升级后的许可、占用上报与空停玩确认均未验证；从 `false` 改为 `true` 需重启 Steam，运行中改回 `false` 会立即停用

### 兼容 Denuvo 和 SteamStub 保护的游戏
- 仅受 SteamStub 保护的游戏不需要显式 `AppTicket`：内核从本地 ConfigStore 读取 228980、480 或 7 的供体票，替换其中的 AppID 后交给游戏
- Denuvo 游戏需要真实拥有该游戏账号的票据数据；导入的 `AppTicket` 与 `ETicket` 必须同属该账号，纯假入库无法通过 Denuvo 激活
- 使用 Lua 的 `setAppTicket(appid, "hex")` 和 `setETicket(appid, "hex")` 将票写入平台凭据存储
- Lua 管辖 App 的入站所有权票在响应成功且票有效时会被捕获并写入凭据库，后续请求可使用该票源
- Denuvo 身份模式由 `[denuvo] mode` 控制：
  - `normal`（默认）：只在授权握手期间使用票据账号，其余时间游戏看到当前登录账号，按游戏内 SteamID 派生的用户数据归本账号
  - `compat`：整场让游戏看到票据账号，供严格校验 SteamID 的游戏使用；按游戏内 SteamID 派生的用户数据归出票账号，已有存档可能不可见
- `forcedenuvo(appid)` 只跳过保护扫描并强制按 Denuvo 游戏处理，不提供票据，也不保证激活成功

#### 使用 `extract_tickets` 提取票据

工具随 `build.bat` 构建，不包含在内核发布包中。在 Steam 运行并登录到**拥有**目标游戏的账户的机器上运行：

```powershell
build\tools\Release\extract_tickets.exe 1361510
```

工具会加载本机 `steamclient64.dll`，在当前目录的 `<AppId>\` 下生成 `tickets.txt`；只有成功获取对应票据时才写出二进制文件：

- `tickets.txt`：包含 AppID、票据长度与完整十六进制串；无法获取的票写为 `appticket:null` 或 `eticket:null`
- `appticket.bin`：获取成功时的原始所有权票
- `eticket.bin`：获取成功时的原始加密票

将 `tickets.txt` 中冒号后的完整十六进制串填入 Lua，不要复制 `appticket(…bytes):` 前缀：

```lua
setAppTicket(1361510, "14000000...")
setETicket(1361510, "...")
```

从非拥有账户提取的票无效。

### 统计和成就
- 为 Lua 管辖的未拥有游戏接管 UserStats 请求与响应，使用指定 SteamID 的统计数据
- 旧式 `Player.GetUserStats#1` 请求仅在未携带 `sha_schema` 时改写；携带 `sha_schema` 的请求直接跳过
- 使用 `setStat(appid, "steamid")` 指定使用哪个 SteamID 的数据
- 未配置 `setStat` 且 `[stats] enable_api = true`（默认）时，查询 `https://stats.luastools.xyz/{appid}`
- 优先级：`setStat` > stats API > 默认 SteamID `76561198028121353`
- 对命中的 Lua App，响应体会清空原 `stats` 与 `achievement_blocks`；成就块仅在 CloudRedirect 活动且返回数据时回填
- 请求体与响应体的归属过滤只针对 Lua 管辖且未被标记为真拥有的 App；147 响应头的结果字段会统一置为成功

### 联机会话
- 在 Steam 启动参数中添加 `-onlinefix` 启用基于 Spacewar(480) 的在线游戏
- `-onlinefix=<appid>` 可自定义会话身份，`-realappid` 可抑制 P2P 启动后的身份翻转，使 `GetAppID` 始终返回真实 AppID
- 支持环境变量会话，默认启用 `[onlinefix] env_session = true`：由 OnlineHost 等外部启动器设置 `SteamAppId`、`SteamGameId`、`SteamOverlayGameId` 后拉起游戏，不经过 Steam 启动
- 环境变量会话仅对该 App 已在 Lua 登记且会话身份与真实 AppID 不同的进程生效，使客户端内部对当前进程的 AppID 判断与会话身份一致
- 按既有实测，环境变量会话可正常创建大厅并弹出邀请；对端加入与其他游戏的适用性尚未验证
- `-onlinefix` 命令行路线包含三项一致性处理：LobbyInvite 回调改写、覆盖层保持会话身份（默认 480，自定义时为指定值）、Persona 好友条目改写
- `[presence] display` 控制未拥有游戏对好友的显示方式：
  - `spacewar`（默认）：播报真实游戏名
  - `none`：跳过好友播报中的游戏名与富状态改写；`-onlinefix` 好友条目改写、家庭共享上报改写与邀请回调仍生效，仅用于排查

### 元数据与客户端兼容
- 常规 Hook 不内置固定字节签名；签名表按 `steamclient64.dll` 与 `steamui.dll` 的 SHA-256 获取，IPC 元数据只按 `steamclient64.dll` 的 SHA-256 获取
- 家庭共享实验的两个 Hook 目标在元数据缺失时回退到内置字节签名，并要求命中位置是 `.pdata` 中的函数入口
- 表缓存到 `<Steam>\opensteamtool\{pattern,ipc}\<组件>\<sha256>.toml`，命中缓存时通常不联网；`force_refresh = true` 或签名表缺少 Hook 触发后台重取时除外
- 缓存缺失、缓存表无效或配置 `force_refresh = true` 时从镜像链获取；镜像全部不可达时回退到同哈希的旧缓存
- 默认镜像链依次为 huanyuejue/steam-monitor raw、gh-proxy 的 huanyuejue 入口、git.lua.tools、mmxlyo、OpenSteam001（raw、jsDelivr）、madoiscool（raw、jsDelivr）；顺序以源码为准
- 需要使用自有镜像时，通过 `[remote] url_template` 整体替换内置链；每项必须包含 `{channel}`、`{component}`、`{sha256}`
- 缓存签名表缺少 Hook 函数或扫描失败时，后台重取该模块签名表一次，不阻塞 Steam 启动，新表在下次启动生效；IPC 元数据只在整表无效或缺少必需接口时删除缓存并重取一次

### 可选外部组件
- **CloudRedirect**：云存档重定向的可选外部组件，候选仓库：
  - <https://github.com/hazjy/CloudRedirect>（fork）
  - <https://github.com/huanyuejue/CloudRedirect>
- 内核与 OSTGUI 均不附带 `cloud_redirect.dll`；启用 `[cloud]` 时需自备 DLL，默认加载 `<Steam>\cloud_redirect.dll`，可用 `[cloud] library` 指定绝对路径或相对 Steam 根目录的路径

### 分发与裁剪
- 启动路径不启用 Tokeer（`bst://` 兑换码桥）与内核自更新，内核以两个 DLL 手动部署
- eticket 在线铸造默认关闭；仅在配置了 `setEticketUrl` 或编译期 `OST_ETICKET_URL` 时请求外部铸造服务
- 两个 DLL：
  - `OpenSteamTool.dll`：主逻辑，Hook、配置、Lua、票据与身份处理
  - `xinput1_4.dll`：加载器，Steam 启动时自动加载主 DLL

## 使用方法

1. 备份 Steam 根目录现有的 `OpenSteamTool.dll`、`xinput1_4.dll`
2. 从发布包的 `Release\`（日常）或 `Debug\`（排障，日志更全）复制两个 DLL 到 Steam 根目录
3. 若残留旧版 `dwmapi.dll` 代理，删除该文件
4. 发布包根目录已提供 `opensteamtool.toml`，将其放到 Steam 根目录；源码构建用户可将 `opensteamtool.example.toml` 复制为 `<Steam>\opensteamtool.toml`。升级用户可保留现有配置
5. Lua 配置放到 `<Steam>\config\lua\`，或在 `[lua] paths` 指定其他目录
6. 重启 Steam

Lua 示例：

```lua
addappid(1361510) -- 解锁 AppID 为 1361510 的游戏
addappid(1361511, 1, "5954562e7f5260400040a818bc29b60b335bb690066ff767e20d145a3b6b4af0") -- 解锁仓库并设置 depotKey
addtoken(1361510, "2764735786934684318") -- 为受限 App 添加访问令牌

setManifestid(1361511, "5656605350306673283") -- 固定 depot 的 manifest GID
-- setManifestid 的第三个参数会被忽略，manifest 大小固定为 0

setAppTicket(1361510, "0100000000000000...")
setETicket(1361510, "0100000000000000...")
setStat(1361510, "76561197960287930")
setLegacyCdKey(1361510, "XXXXX-XXXXX-XXXXX") -- 提供旧式 CD Key

forcedenuvo(1361510) -- 强制按 Denuvo 游戏处理
addprocess(1361510, "game.exe") -- 为指定 AppID 添加进程识别
setEticketUrl("https://your-backend/eticket") -- 配置可选在线铸造地址
```

通过 `register_func` 注册的 Lua 函数名不区分大小写，例如 `setAppTicket`、`setappticket`、`SETAPPTICKET` 等价；`fetch_manifest_code` 与 `fetch_manifest_code_ex` 按精确的小写全局名查找。

## 配置（可选）

将 `opensteamtool.example.toml` 放在 Steam 根目录并命名为 `opensteamtool.toml`。不存在时使用默认值，不会自动创建。配置文件在 Steam 运行时被监听，多数选项支持热重载；`[cloud]` 只在启动时读取，`[family] experimental_concurrent` 从 `false` 改为 `true` 需要重启 Steam，运行中改回 `false` 会立即停用，`[onlinefix] env_session` 只影响之后的握手。

```toml
[log]
level = "debug"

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

# [[inject]]
# path = "OpenSteamTool.GameHook.x64.dll"
# all_games = false
# when_appids = [1361510]
# when_cmdline = "-your-flag"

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

配置示例与注释见 [`opensteamtool.example.toml`](opensteamtool.example.toml)。

### 通过 Lua 获取 Manifest

支持两个清单请求码函数：

- `fetch_manifest_code(gid)`：只接收 manifest GID
- `fetch_manifest_code_ex(app_id, depot_id, gid)`：接收 AppID、DepotID 与 GID，推荐使用

Lua 还可使用两个 HTTP 辅助函数：

| 函数 | 签名 | 返回值 |
|---|---|---|
| `http_get` | `http_get(url [, headers])` | `body, status_code`，失败返回 `nil, "HTTP request failed"` |
| `http_post` | `http_post(url, body [, headers])` | `body, status_code`，失败返回 `nil, "HTTP request failed"` |

`headers` 是可选表，例如 `{["Key"]="Value"}`。

## 构建

### 要求

- Windows 10/11 x64
- CMake 3.20+
- Visual Studio 的 MSVC x64 工具链，例如 VS 2022 或 VS 18

### 构建命令

```bat
build.bat
```

```bat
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
| `keyvalue.log` | 预留模块日志；当前启动路径未安装 KeyValues Hook，文件为空 |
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
