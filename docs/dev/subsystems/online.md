# 联机会话

> 适用范围：修改或排查 `-onlinefix`、环境变量会话、大厅创建与邀请、env-less 启动器识别时。
> 最近核对：2026-12-23，`Hooks_Misc`、`Hooks_IPC`、`Hooks_NetPacket`、`Hooks_CallBack`、`PipeManager`、`ProcessInspector`、`DenuvoAuth` 与 `Injection`。

联机会话要求游戏、Steam 客户端与服务端对“以哪个 AppId 联机”保持一致。`-onlinefix` 路线由 `SpawnProcess` 改写启动 AppId，默认 Spacewar 480 并可显式指定；环境变量会话由外部启动器设环境变量，内核在握手登记并在客户端内部洗白 AppId，身份通常为 480。

| 项目 | `-onlinefix` 命令行路线 | 环境变量会话路线 |
|---|---|---|
| 入口 | `SpawnProcess` 拦截并改写 `CGameID` | `OnHandshake` 调用 `EngageEnvSession` |
| 启动 | 由 Steam 启动，命令行含 `-onlinefix` | 不经 Steam 启动，启动器设 `SteamAppId`、`SteamGameId`、`SteamOverlayGameId` |
| 客户端内部身份 | 不洗白，按真实 AppId 构建报文 | `GetAppIDForCurrentPipe` 把会话 pipe 的真 AppId 换成会话 AppId |
| 游戏看到的 `GetAppID` | P2P 未启动时为真实 AppId，P2P 启动后为会话 AppId，`-realappid` 可抑制翻转 | 不改写响应，正常为客户端经洗白后算出的会话 AppId |
| 开关与重置 | 命令行出现即启用；启动非 onlinefix 游戏或绑定进程退出时清除 | `[onlinefix] env_session` 默认 `true`；进程退出时清除，改为 `false` 不清除已登记会话 |

两条路线共用 `SessionAppId()` 与 `ResolveAppId()`，但状态字段不同：`-onlinefix` 写入 `g_OnlineFixRealAppId` 与 `g_SessionAppId`，环境变量会话写入 `g_EnvSessionAppId` 等独立变量。依赖 `SessionAppId()` 的改写只在值匹配时生效，非 480 的自定义环境变量会话覆盖是否完整未验证。

## `-onlinefix` 路线

`OnSpawnProcessHit` 读取命令行的会话身份并调用 `pGameID->SetAppID`；同时含 `-realappid` 时抑制本次启动的 P2P 翻转。命令行不含 `-onlinefix` 且不是伴生进程时清空会话；AppId 为 0、228980 或 480，或 exe 与命令行含 `GameOverlayUI.exe`、`steamerrorreporter` 的启动视为伴生，保留会话。`OptedInMask` 把会话 AppId 换回真实 AppId 以匹配手柄配置；`BuildSpawnEnvBlock` 只记日志，覆盖层身份保持会话 AppId，使邀请对话框绑定大厅会话。

游戏仍以真实身份运行，外部实体由几处翻译：`SendCallbackToPipe` 把等于会话 AppId 的 `LobbyInvite_t::m_ulGameID` 改回真实值，避免游戏自检丢邀请；入站 Persona 把好友条目的会话 AppId 改为真实值；出站 `GamesPlayed` 为会话条目填真实游戏名。

`IClientUtils::GetAppID` 的响应改写决定游戏看到哪个身份：`-onlinefix` 激活且 P2P 未启动时把客户端写好的会话 AppId 改回真实 AppId；首次观察到接口 46 `IClientNetworkingSocketsSerialized` 调用时置 P2P 标志，此后 `ShouldReportOnlineFixAppId` 为真，不再改写，游戏看到会话 AppId 以匹配 P2P 证书，`-realappid` 则始终抑制翻转。每个会话只绑定第一个游戏进程，握手时 `TrackOnlineFixGameProcess` 启动看门狗，等待进程句柄退出信号后清空状态。

## 环境变量会话路线

游戏由 `OnlineHost` 等外部启动器设置环境变量后拉起，握手时 `PipeManager` 在 `ctx.gameProcess` 为真时调用 `EngageEnvSession(pid, creationTime, envAppId, clientAppId)`，其中 `clientAppId` 是 `GetAppIDForCurrentPipe` 的未洗白原值；同一进程同一会话重复握手不重复登记。

`GetAppIDForCurrentPipe` Hook 先调用原函数取真 AppId；当存在会话、真 AppId 非零且不同于会话 AppId、且受 Lua 管辖时，只在会话那条 pipe 上返回会话 AppId。握手没量到真 AppId 时，首次判定会把看到的真 AppId 锁定为会话真实值，后续仅洗白相同的真 AppId，避免同 Steam 中另一个受管辖的游戏被连带改写。内核自身取原始值走 `GetAppIDForCurrentPipeWrap`。`IClientUtils::GetAppID` 在 `EnvSessionActive()` 时直接返回；环境变量会话让客户端、游戏与服务端记录都停留在会话 AppId 上，不需要翻译外部实体。

## 会话身份解析

`ParseSessionAppId` 在命令行查找 `-onlinefix`：后接 `=<数字>` 或空格加数字，且数值在 1 到 `UINT32_MAX` 之间时取该值；只有标记、后续不是数字、数值为 0 或越界时回退 480；`-realappid` 以任意子串出现即抑制翻转。`ResolveAppId` 优先取 `-onlinefix` 真实 AppId，否则取 `GetAppIDForCurrentPipe` 原始值，管道取不到时退回最近一次 `SpawnProcess` 记录的 AppId。

## 大厅一致性

既有实测发现 `-onlinefix` 路线建厅失败的根因：`k_EMsgClientMMSCreateLobby` 的首个字段由 steamclient 根据启动身份填写，不由游戏决定。`-onlinefix=480` 启动入库游戏时该字段仍是真实 AppId，服务端响应 `eresult=15` 表示未拥有；把它改写为 480 或另一个真实拥有的 AppId，响应仍为 `eresult=2` 失败。结论是报文中 AppId 必须同时满足账号拥有且与服务端记录的本次会话身份一致，单改报文解决不了。连锁表现是大厅 ID 为 0、复制房间 ID 显示 0、`SetLobbyData` 失败、邀请 IPC 成功但方法返回失败且无弹窗。

当前做法是让客户端内部对会话 pipe 的 AppId 判断直接返回会话身份，不再改写大厅报文。历史实测中，环境变量会话配合 `GetAppIDForCurrentPipe` 洗白后，建厅能拿到大厅 SteamID，后续大厅操作返回成功、邀请弹窗出现。原有 MMS 改写已删除，`Hooks_NetPacket.cpp` 只保留 `DumpMms` 与 `GameServers.*` 观测。`[onlinefix] env_session=false` 时只剩 `-onlinefix` 路线，按既有实测与配置注释拿不到 Valve 大厅；对端加入与其它游戏适用性均未验证。

## env-less 启动器与握手识别

握手消息的 `pid` 写入 `CPipeClient::m_clientPID` 后进入 `PipeManager::OnHandshake`。`ProcessInspector::InspectProcess` 读取创建时间、镜像路径与进程名，并按 `SteamOverlayGameId`、`SteamGameId`、`SteamAppId` 顺序解析环境变量；`likelyGameProcess` 表示非 Steam 进程且至少有一个环境变量。`ResolveAppIdWithRetry` 先用环境变量 AppId；否则最多重试 10 次、每次间隔 20 毫秒询问 `Hooks_Misc::ResolveAppId`；仍为空时查 Lua `addprocess(appId, exeName)` 映射。`trackedApp` 指 AppId 有效且 `HasDepot(appId, false)`；`gameProcess` 为 `likelyGameProcess || trackedApp`。

`DenuvoAuth::Apply` 要求 `gameProcess && trackedApp`，`Injection::Apply` 要求配置了注入项且 `gameProcess`。因此 env-less 游戏的识别边界是：启动器未设 Steam 环境变量，握手后约 200 毫秒重试窗口内 pipe 未绑定 AppId，且未配置 `addprocess` 时，AppId 无效，Denuvo 授权、身份伪装、落票与注入都不会介入；若游戏把身份不一致当激活失败，可能无窗口静默退出或报激活错误。该解释来自历史排查，本轮未重新构造 env-less 场景复测。注入项另受 `all_games`、`when_appids`、`when_cmdline` 约束，同一进程与同一 DLL 路径只注入一次。

## 日志与边界

Debug 判据：`misc.log` 的 `SpawnProcess ... (session)`、`env session armed/cleared`、`GetAppIDForCurrentPipe ... (env session)`、`NetworkingSockets active`；`pipe.log` 的 `PipeManager: handshake` 与 `DenuvoAuth` 窗口记录；`ipc.log` 的 `GetAppID: spoof response`；`onlinefix.log` 的 `LobbyInvite` 与 `Persona friend`；`netpacket.log` 的 `MMS dump` 与 `ClientLoggedOff`。

- 对端加入、跨账号互通、其它入库游戏的普适性及非 480 自定义环境变量会话的完整性均无验证证据。
- 同时只支持一个会话游戏，宿主与游戏在 Steam 侧是两条独立记录；`xinput1_4.dll` 只对名为 `steam.exe` 的宿主加载主 DLL。
- Valve 服务端判定规则可能变化；`-onlinefix` 路线的报文改写尝试已因实测失败删除，不应重新引入单字段改写式修复。
