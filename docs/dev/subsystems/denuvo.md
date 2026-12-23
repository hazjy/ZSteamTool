# Denuvo 与授权

> 适用范围：修改或排查 D 加密游戏激活、授权窗口、身份模式、票源与票据缓存时。
> 最近核对：2026-12-23，`DenuvoAuth`、`ProtectionScan`、`AppTicket`、`EticketClient`、`Hooks_IPC_ISteamUser`、`Hooks_NetPacket.cpp` 与 `SteamCredentialStore`。

## 机制概览

Denuvo 校验围绕 Valve 签发的所有权票、按启动 nonce 签发的加密票与本机设备许可。内核只能改变客户端报告的身份和交给游戏的票，不能伪造 Valve 签名，也改不了加密票内的 SteamID；`.ost` 导入导出由 OSTGUI 负责。三条通道为本地许可判定 `CheckAppOwnership`、所有权票与加密票；许可判定见 [许可、库与家庭共享](ownership-and-library.md)。

持久票仓是注册表 `HKCU\Software\Valve\Steam\Apps\<AppID>` 下的 `AppTicket`、`ETicket` 与 `SteamID`，由 `SteamCredentialStore` 读写；客户端所有权票经 `ConfigStoreGetBinary` 从 `UserLocal` 键 `apptickets\<AppID>` 读取。

## 介入闸门

IPC 入口 `Hooks_IPC.cpp` 的 `ResolveDispatch` 先判 `LuaConfig::HasDepot(Hooks_Misc::ResolveAppId())`；默认参数在 App 被 `MarkOwned` 后返回假，因此已认定自购的 App 自动退出 IPC 改写。网络层相关分支各自再判 `HasDepot`。票采集、持久化与 `GetSpoofSteamID` 等“是否受 Lua 管辖”的判断用 `HasDepot(appId, false)`，否则正版账号在 `MarkOwned` 后落不了自己的票。`ResolveAppId` 依次取会话真实 AppId、未洗白 pipe AppId 与最近一次 `SpawnProcess` 记录。

## 授权窗口与保护扫描

`ProtectionScan` 首次握手时跳过系统与 Steam 运行时模块，对大体积 EXE 与 DLL 依次尝试入口节 OEP 特征、传统节名加 `DENUVO` 字符串、可写可执行大节熵值兜底，结果按进程缓存；`forcedenuvo(appId)` 可跳过。`DenuvoAuth` 只处理 `gameProcess` 且 `trackedApp`（受 Lua 管辖）的进程：首次握手选定授权 pipe 并进入 `Authorizing`，同进程第二次握手进入 `EndAuthorization`，无定时器；`IsAuthorizedPipe` 仅在识别为 Denuvo、仍处 `Authorizing` 且 pipe 为选定 pipe 时为真。

进入 `EndAuthorization` 且授权 App 受 Lua 管辖时，`PersistAuthorization` 写入整组身份：所有权票从 ConfigStore 的 `apptickets\<AppID>` 现取，加密票读凭据库，SteamID 取所有权票偏移 8；票过短或 SteamID 为 0 时跳过，加密票缺失不算失败。该持久化与模式无关，也不要求 `HasValidLicense`，目的是让真实许可会话的真票在切号后仍可用。

## 身份模式

`[denuvo] mode` 默认 `normal`，可设 `compat`，热重载生效。`GetSteamID` 在 `normal` 下只在授权窗口内伪装，`compat` 整场伪装。身份由 `GetSpoofSteamID` 给出：`normal` 只认凭据库 `AppTicket` 字节偏移 8 的 SteamID；`compat` 先读凭据库 `SteamID`，缺才回退票字节；不受 Lua 管辖或无身份时不改写。

| 模式 | 伪装范围 | 窗口外票源 | 后果 |
|---|---|---|---|
| `normal` | 仅授权窗口内 | `ForgeOnly`，用当前账号供体票换 AppId | 窗口外游戏看到当前账号，存档与云存档归本账号 |
| `compat` | 整场 | `CredentialStoreThenForge`，优先库内票 | 整场用出票账号身份，按 SteamID 派生的数据归出票账号 |

身份与票源必须同源，否则交叉校验失败。加密票内的 SteamID 由 Valve 签名，`compat` 下用户数据归出票账号是协议代价，已有存档需自行迁移；部分标题按游戏看到的 SteamID 建存档目录，可用游戏日志 `saveRootPath` 判断归属。

## 所有权票

`AppTicket::GetAppOwnershipTicket` 的凭据库票源要求 App 受 Lua 管辖，读注册表 `AppTicket` 并校验长度、签名偏移与长度、AppId 均在票内，否则丢弃告警。伪造票源 `ForgeLocalAppOwnershipTicket` 按 228980、480、7 顺序从 Steam ConfigStore 读取供体票，取其签名前内容，追加目标 AppId 再拼回末尾 128 字节签名；签名仍是供体的，只替换 AppId，身份属于当前登录账号。

`GetAppOwnershipTicketExtendedData` 在窗口内一律 `CredentialStoreOnly`；窗口外 `normal` 用 `ForgeOnly`，`compat` 用 `CredentialStoreThenForge`。请求的 `unAppID` 等于 `SessionAppId()` 时先换算成 `ResolveAppId()`。取票失败时调用 `CaptureOrigOwnershipTicket`，仅当 App 受 Lua 管辖且 `HasValidLicense` 为真才捕获 Steam 刚写入的原响应票。交付前检查长度并确保缓冲容量，否则下游可能读越界并报 `54`。

`Hooks_NetPacket_OwnershipTicket::HandleRecv` 处理入站 858（旧注释称非 protobuf，实现已按 protobuf 解析）。响应成功且带非空票、App 受 Lua 管辖时，`CaptureServerAppTicket` 校验长度与偏移 8 处的非零 SteamID，与库中相同则跳过，否则写入 `AppTicket` 与 `SteamID` 后原样放行；这里不要求 `HasValidLicense`，服务端成功即有效判定。响应失败且受 Lua 管辖时，依次尝试凭据库票、`EticketClient` 后端铸造与 `ForgeOnly` 伪造，成功则写入响应并改为成功，三路都失败保持原响应；优先凭据库票使 858 与 IPC 交出相同字节。真票自动入库入口为 858 成功、IPC 原响应捕获与窗口结束持久化三处。

## 加密票与在线铸造

`EticketClient` 仅在配置了 `seteticketurl()` 或编译期 `OST_ETICKET_URL` 时联网，否则全部回落凭据库静态票。它向配置地址 POST 含 AppId、nonce 与可选既有票 SteamID 的 JSON，读取并缓存加密票、所有权票与 `steam_id`，保证 IPC 与 858 使用同一账号的票；失败回落；409 区分会话级跳过与外部账号的非粘性跳过，缓存账号不同则淘汰重取。

`RequestEncryptedAppTicket` 取请求 nonce 与凭据库所有权票的账号，账号非零才尝试铸造绑定 nonce 的新票，失败清除旧 fresh 票；库内加密票与 fresh 票都没有时不改写响应，否则记录异步调用句柄供 `GetAPICallResult` 写回成功回调。`GetEncryptedAppTicket` 先读原生响应票，非空时存入凭据库；有 fresh 票才覆盖，否则保留原生响应；覆盖优先 fresh 票，其次库内 `ETicket`。入站 5527 分发分支已注释，不生效。

## 失败码与既有结论

错误码与触发场景来自既有实测，本轮只核对源码、未复测：

| 现象 | 常见触发点 |
|---|---|
| `88500005` | 反篡改处罚族；旧观察见于伪造票激活、共享叠加假许可，无报文级定论 |
| `88500012` | 票过期、不新鲜或 nonce 不匹配 |
| `012` | AppTicket、ETicket 与 858 的账号或 SteamID 不同源 |
| `54` | SteamStub 读票失败：票过短或偏移越界 |
| CM `eresult=15` 或下载取消 | 858 需要新票但凭据库、后端与伪造均失败 |

既有观察称设备 token 有效时通常不重复验票；token 失效后需重新激活，过期票只能用新采集或现铸票；授权窗口与加密票时效无关。

## 操作规则

- 导出或提取授权前先把目标 `<AppID>.lua` 改名使其脱离 Lua 管辖，让 IPC 闸门、伪造分支与 858 伪造一起退出；判据是 `netpacket.log` 不再出现 `forged ownership ticket`。
- 家庭共享运行时启动已由自动落票覆盖，不必为进游戏禁用 Lua；导出前仍须禁用。纯假入库过不了 D 加密激活，前提是凭据库里有真实票据，导入的 AppTicket 与 ETicket 必须同属一个账号。
- `compat` 仅用于窗口外仍复验 SteamID 的严格标题；清空该 App 的注册表键后，需要再用有真实许可的账号运行一次或重新导入 `.ost`。
- 凭据库票据属于账号凭据，导出、备份与共享日志时按敏感数据对待。

## 未确认与边界

- 服务端比对设备 token、账号与票的步骤无报文级证据；`88500005` 由“两条所有权来源”触发是解释而非抓包结论；家庭共享的新旧观察前置状态不同，不能互相否定。
- 导出侧服务端拒绝的证据未定位；旧版把票存在 `HKCU` 缺样本佐证；在线铸造后端不随仓库分发，协议只能自建后端验证。
