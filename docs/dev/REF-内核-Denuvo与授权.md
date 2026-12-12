# REF-内核-Denuvo与授权（ZSteamTool 侧）

> 何时读：改 Denuvo 授权窗口、票据身份与票源、排查 D 加密游戏启动失败或存档跑错账号时。
> 管什么：Denuvo 侧校验面、内核三条供给通道与全部介入点、授权窗口与 eticket 时效、身份模式、决策矩阵、失败码、未证边界。
> 不写什么：模块划分见 `DEV-NOTES.md` §2；GUI 侧 `.ost` 导入导出与 `[denuvo] mode` 读写实现见 `OpenSteamToolGUI/docs/dev/REF-授权与Denuvo.md`。

证据等级：**[码]** 本仓库代码可核对　**[测]** 有实测或既有文档结论　**[推]** 机制推断，无报文级证据。
行号基准：v1.2.2（`c4b82f1`）源码，2026-11-28 核对；引用以函数名为准，行号会随改动漂移。

## 一句话模型

Denuvo 只认两样东西：Valve 用游戏专属密钥签的票，和它发给这台机器的设备许可。内核能改的只有「客户端告诉游戏你是谁」和「把哪张票递给游戏」，签名与账号归属改不了，所有 `88500005` 都产生在这条边界上。**[测]**

## 参与方与持久状态

| 参与方 | 角色 | 它信什么 |
|---|---|---|
| 游戏进程（Denuvo + Steamworks SDK） | 发起取票、本地校验、向 Denuvo 服务器激活 | 票的签名、票内 appid 与 SteamID、设备 token |
| `steamclient64.dll` | 代游戏向 CM 请求票，维护本地 ConfigStore | 当前登录账号、客户端缓存 |
| Valve CM | 签发 AppTicket / ETicket，判定账号是否拥有 | 账号所有权、票据签名 |
| Denuvo 授权服务器 | 激活、下发与校验设备 token | Valve 签名票 + 机器指纹 |
| OST 内核 | 改许可判定、改身份、替换票据 | 仅本机生效，服务端不可见 |
| 凭据库 `HKCU\Software\Valve\Steam\Apps\<AppID>` | 内核自用的票仓：`AppTicket` / `ETicket` / `SteamID` | 由 `OSTPlatform::SteamCredentialStore` 读写 **[码]** |
| Steam ConfigStore `userdata\<账号>\config\localconfig.vdf` | 客户端的票仓：`apptickets\<AppID>`，按账号一份 | 内核只从这里取伪造用供体票 **[码]** |
| Lua `<AppID>.lua` | `addappid` / `setAppTicket` / `setETicket` / `seteticketurl` / `forcedenuvo` | 由内核解析，写入凭据库或开关扫描 |
| `.ost` | 导入导出的票据文件（AppTicket + ETicket + Source 等） | 明文 JSON，导入即写凭据库 |

- 新版客户端（11.23.65.88 起）把所有权票缓存在 `localconfig.vdf` 的 `apptickets` 下，`HKCU\...\Apps\<AppID>` 由内核自行维护。**[测]**

## 三条通道

- **(A) 许可判定**：`CheckAppOwnership`，纯本地，决定能否启动与下载。
- **(B) 所有权票**：IPC `IClientUser::GetAppOwnershipTicketExtendedData`；旧版客户端另走 858 网络回包。票内含 SteamID、appid、Valve 签名。
- **(C) 加密票**：IPC `RequestEncryptedAppTicket` → `GetEncryptedAppTicket`。票内含 SteamID、appid、签发时间，Denuvo 用它激活与复验。
- 通行顺序：先 (B) 确认该 appid 的票属于谁，再用 (C) 激活；激活成功后落设备 token，此后启动只验 token 不重复验票。**[测]**

## Denuvo 侧验什么

| 检查 | 依据 | 内核能否绕过 |
|---|---|---|
| AppTicket 是 Valve 对该 appid 的真实签名 | Valve 私钥，游戏内公钥或服务端校验 | 否。伪造票只换 appid 字段，签名仍来自供体 **[码]** |
| 票内 SteamID 与当前会话身份一致 | 票字节与 `GetSteamID` 返回值 | 能，授权窗口内伪装 **[码]** |
| ETicket 属于该 appid 与该 SteamID | 加密票内容，内核不解密 | 只能整张替换成真票，改不了内容 **[码]** |
| ETicket 签发时间在时效内 | Steamworks 签发时间 | 只能换新票；超期表现为 `88500012` **[测]** |
| 设备 token 属于这台机器 | 本机 Denuvo 状态 | 否；token 在则不重复验票 **[测]** |
| 是否存在第二条所有权来源（共享、假许可） | 服务端会话状态 | 否，表现为 `88500005` **[推]** |

边界结论：内核能让假账号看起来拥有游戏，但拿不出 Valve 为该 appid 签的票。纯假入库的 D 加密游戏过不了激活，能过的只有「票是真的、换账号来用」。

## 内核介入点

三条通道的介入都以 `LuaConfig::HasDepot` 为总闸，未命中即放行原始请求。

- 总闸：`Hooks_IPC.cpp` 的 `ResolveDispatch` 在类型与接口查找之前先判 `HasDepot(Hooks_Misc::ResolveAppId())`，不成立就直接放行原始请求；网络层每个 handler 各自再判 `HasDepot(resp.app_id())`。**[码]**
- `HasDepot(appId, checkOwned=true)` 语义是「lua 里有该 appid 且尚未被判为真拥有」，`MarkOwned` 之后同一判据返回假，内核随即退出介入。**[码]**

### (A) 许可判定

- `Hooks_Package.cpp` 的 `CheckAppOwnership`：先记原始共享状态 `bFamilyShared` / `bBorrowed` 进 `g_sharedLicenseApps`，再记出借方 `SteamId32` 进 `g_familySharedOwners`，两步都必须排在清标记之前。**[码]**
- 真拥有的例外：`result && ExistInPackageNums > 1 && !borrowed && !knownShared` 三条同时成立才判真拥有，`MarkOwned` 并按正版处理，不改写许可字段。**[码]**
- 其余命中 lua 的 app 走假入库：包号改 `kInjectedPackageId`，清 `bFamilyShared` / `bBorrowed` / `bLicenseLocked` 等标记，置 `bOwnsLicense` 与 `bLicensePermanent`，返回真。借用标记必须一并抹掉，否则服务端仍按共享许可追踪并下发停玩通知。**[码]**
- `HasValidLicense = IsOwned || IsSharedLicense`，真拥有集合与共享集合互斥，合起来构成写票与落票的前置条件。**[码]**

### (B) 身份伪装

- 入口 `Hooks_IPC_ISteamUser.cpp` 的 `HandlerPost_IClientUser_GetSteamID`，身份取自 `AppTicket::GetSpoofSteamID`。**[码]**
- 窗口判定 `PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)`：该进程被 `ProtectionScan` 判为 Denuvo（或 lua `forcedenuvo` 强制），且处于 `Authorizing` 阶段、pipe 对得上。**[码]**
- `normal` 下窗口外直接 return，不伪装；`compat` 下整场伪装。**[码]**
- `GetSpoofSteamID` 的身份来源随模式切换：`compat` 先读凭据库 `SteamID`，缺才退回票字节；`normal` 只认票字节（偏移 8）里的 SteamID，忽略凭据库 `SteamID`，避免窗口内身份与票据不符导致交叉校验失败。**[码]**

### (B) 所有权票供给

`HandlerPost_IClientUser_GetAppOwnershipTicketExtendedData` 按窗口与模式选票源：

| 场景 | 票源 | 结果 |
|---|---|---|
| 授权窗口内 | `CredentialStoreOnly` | 只给凭据库真票；没有就不伪装也不给票 |
| `normal` 窗口外 | `ForgeOnly` | 供体票换 appid，签名仍是供体的 |
| `compat` 窗口外 | `CredentialStoreThenForge` | 优先凭据库票，缺才伪造 |

- 伪造实现 `AppTicket::ForgeLocalAppOwnershipTicket`：供体按 `228980 → 480 → 7` 梯度取 `Hooks_Decryption::GetCacheAppOwnershipTicket`（读 ConfigStore `apptickets\<donor>`），截下签名前的内容，拼目标 appid，再拼回供体签名。**[码]**
- 供体票属于当前登录账号，因此 `normal` 窗口外伪造出的身份等于当前账号，与窗口外未伪装的 `GetSteamID` 自洽。**[码]**
- 交付前校验票长 ≥ `kAppTicketMinimumValidSize`（appid 偏移 16 加 4 字节）、签名偏移与长度落在票内，坏票直接丢弃；否则 SteamStub 读界外报 54。**[码]**
- 凭据库无票时先尝试捕获原响应（`CaptureOrigOwnershipTicket`），条件为 `HasDepot && HasValidLicense`，假入库账号不会落票。**[码]**

### (C) 加密票供给

- `HandlerPost_IClientUser_RequestEncryptedAppTicket`：取请求里的 nonce 与凭据库票内的 SteamID，凭据库已有票（`existingSteamId != 0`）时调 `EticketClient::FetchFreshEticket` 现铸一张绑定该 nonce 与该账号的票并缓存到 `g_freshEticket`；铸造失败则清掉本会话旧票，让后续回落到凭据库票。**[码]**
- `HandlerPost_IClientUser_GetEncryptedAppTicket`：优先给 fresh 票，否则给凭据库 `ETicket`；两者都没有则放行原响应。**[码]**
- `EticketClient` 默认关闭，只有 lua `seteticketurl()` 或编译期 `-DOST_ETICKET_URL` 才联网铸造；无后端时不碰网络。**[码]**
- 5527 回包替换（`Hooks_NetPacket_ETicket::HandleEncryptedAppTicketResponse`）仍在源码中，但分发处的 case 已注释，改由 IPC 层处理，当前不生效。**[码]**（2026-11-28 核对）

### (B) 858 回包兜底

`Hooks_NetPacket_OwnershipTicket::HandleRecv`，仅处理 858：

- `eresult == OK` 且 `HasDepot && HasValidLicense` 时，把 Valve 真票写进凭据库（`CaptureServerAppTicket`，字节与 SteamID 校验、同票去重），随后原样放过回包。**[码]**
- `eresult != OK` 且 `HasDepot` 时按「凭据库票 → 后端 `FetchOwnershipTicket` → `ForgeOnly` 伪造」取票，置 OK 并替换 `ticket`。三路都拿不到就原样放过，下载随即因 `failed to update ownership ticket` 取消（CM `eresult=15`）。**[码]**
- 优先凭据库票是为了让 858 与 `GetAppOwnershipTicketExtendedData` 交出同一份字节；两侧票不同会触发 012。**[码]**

### 窗口结束时写回

- `DenuvoAuth::ProcessAuth::OnHandshake` 计到第 2 次握手关闭窗口；`compat` 且 `HasValidLicense` 时把当前登录账号的 SteamID 写进凭据库，`normal` 不写。**[码]**
- 条件用 `HasValidLicense` 而非 `IsOwned`，否则家庭共享来的 D 加密游戏漏写，收尾阶段身份不一致报 54。**[码]**

## 授权窗口与 eticket 时效

- 窗口是**进程级一次性握手状态机**：首握手开 `Authorizing`，第 2 次握手进 `EndAuthorization`，无定时器。**[码]**
- 「30 分钟」是 eticket 自身在 Steam 侧的签发时效（`SteamEncryptedAppTicket_GetTicketIssueTime` 校验），只在需要重新验证 eticket 时生效，与窗口无关。**[测]**
- 设备 token 在时 Denuvo 不再验 eticket，可长期启动。**[测]**
- token 缺失或失效（游戏更新、系统更新、换凭据）需重新激活，此时要新鲜 eticket，超期 Steam 验证不通过，只能现取真票或靠后端铸造。**[测]**
- `88500005` 属 Denuvo 反篡改与滥用处罚族（官方 support.codefusion.technology：`88500005` 约 2 周，`88500006` 约 24 小时），与票据时效分属两类。**[测]**

## 身份模式（`[denuvo] mode`）

配置在 `<Steam>/opensteamtool.toml`，默认 `normal`，文件变更即热重载，无需重启 Steam。**[码]**

| 模式 | `GetSteamID` 伪装范围 | 窗口外票源 | 窗口结束写 SteamID | 后果 |
|---|---|---|---|---|
| `normal`（默认，上游 OST 语义） | 仅授权窗口内 | `ForgeOnly`，身份等于当前登录账号 | 不写 | 游戏用户数据绑定玩家自己账号 |
| `compat`（BST 现行行为） | 整场 | `CredentialStoreThenForge`，身份等于出票账号 | 写当时登录账号 | 用户数据绑定出票账号；供窗口外仍复验 SteamID 的严格标题使用 |

- 起因：部分 D 加密游戏按 SteamID 建存档目录（实证红色沙漠 3321460，游戏日志 `saveRootPath` 每次启动可见），游戏侧看到的 SteamID 直接决定存档、云存档与设置归属。BST `e55c90b` 删掉 `GetSteamID` 的窗口门改成整场伪装，一切按 SteamID 派生的用户数据随即改绑出票账号。**[测]**
- 模式内部自洽靠三处触点同绑一个开关：`GetSteamID` 窗口门、窗口外票源选择、`GetSpoofSteamID` 的身份来源、以及窗口结束是否写 SteamID。**[码]**
- 协议层边界：eticket 内的 SteamID 由 Valve 加密签名，改不了。确需整场以出票账号运行的标题，其用户数据绑定出票账号即为必然；工具能做的是默认安全加显式破例，该约束消除不了。**[码]**
- 诊断顺序：游戏侧 `saveRootPath` 行（逐次启动可见身份切换）优先于内核 `ipc.log` 的 `GetSteamID ... -> Spoofed` 行。**[测]**

## 拿到授权身份的三条路（2026-11-20 实测排名）

| 方式 | 结果 | 原因 |
|---|---|---|
| 导入或导出授权（`.ost` → `setAppTicket` / `setETicket` 写凭据库；导出前先禁用该 app 的 lua） | 能用，可继续用自己主账号玩 | 票来自能授权的那次会话，窗口内身份伪装成票内 SteamID，Denuvo 交叉校验对得上；窗口结束后身份回当前账号，存档按当前账号算 |
| 切号授权（正版号启动一次，再换回自己账号） | 能用（2026-11-20 自动落盘后实测） | 内核在 858 与 IPC 成功分支把真票落进凭据库；换号后授权窗口直接出这张票。前提是该 app 的真许可会话启动过至少一次，且凭据库未被清空 |
| 假入库（lua 加伪造所有权票） | `88500000`，泛化验票失败 | 伪造票只骗客户端。是否必然升级为 `88500005` 未证，见「未定与未取证」 |

- 票据自动落盘（2026-11-20 起）：`Hooks_NetPacket` 的 858 成功分支与 `CaptureOrigOwnershipTicket` 有效许可分支，把服务端真票写进凭据库的 `AppTicket` 与 `SteamID`，条件为 `HasDepot && HasValidLicense`。`AppTicket::CaptureServerAppTicket` 负责字节与 SteamID 校验、同票去重。**[码]**
- 存档与票是两件事：存档按 SteamID 分目录（红色沙漠 `%LOCALAPPDATA%\Pearl Abyss\CD\save\<accountid>`），用谁的票与用谁的存档可以拆开。**[测]**
- lua 的 `setAppTicket` / `setETicket` 与后端铸造仍保留，作为离线、换机时的兜底。**[码]**

## 什么时候不要让内核伪造所有权

- 内核的伪造是「把当前账号当成真拥有」：改写 `CheckAppOwnership` 加换掉 858 回包。需要向服务端出示原生票的场合，伪造一定帮倒忙，会造出第二条所有权来源。**[测]**
- 做法：涉及导出或提取该 app 时，先把 `<AppID>.lua` 改名为 `.lua.disabled`（入库页「更多 → 禁用解锁」），做完再恢复。`LuaFileWatcher` 只解析 `.lua` 结尾，改名即热重载，不用重启 Steam；禁用只去掉伪造、不产生许可，对纯假入库无效。**[码]**
- 判据：内核 `netpacket.log` 出现 `OwnershipTicketResponse[858]: appid=<id> forged ownership ticket`；禁用后该行不再出现。**[测]**
- 三条介入同源，改 `.lua.disabled` 后一起失效：`Hooks_IPC` 总闸、`HandlerPost_IClientUser_GetAppOwnershipTicketExtendedData` 的 `ForgeOnly`、858 的伪造分支。导出的因此是 Valve 给当前账号的原生票。**[码]**
- 家庭共享的运行时启动自 2026-11-20 起由自动落盘覆盖，不再需要为进游戏而禁用 lua；导出前仍必须禁用。**[测]**

## 决策矩阵

| # | 场景 | lua | 凭据库票 | 账号真拥有 | 窗口内结果 |
|---|---|---|---|---|---|
| S1 | 正版、无 lua | 无 | 无 | 是 | 内核不介入，原生票，正常 |
| S2 | 纯假入库 | 有 | 无 | 否 | 无票可给也不伪装，激活失败，`88500005` |
| S3 | 假入库加导入 `.ost` | 有 | AppTicket 与 ETicket | 否 | 身份等于票主、票是真票，可过；窗口外按模式回对应账号 |
| S4 | 家庭共享加 lua | 有 | 无 | 共享 | 许可被改成假自有，与共享来源并存，结果未定 |
| S5 | 导出授权时 lua 还在 | 有 | 可能有 | 是 | AppTicket 被换成伪造票，导出的不是原生票 |
| S6 | 切号残留（正版号跑过一次） | 有 | 取决于票落在哪 | 当前号为否 | 凭据库有票则可过，无票则退化成 S2 |
| S7 | 导入后隔很久再启动 | 有 | ETicket 已过期 | 否 | 需要复验时报 `88500012`；设备 token 在则不验 |
| S8 | `compat` 窗口外复验 | 有 | 有 | 否 | 整场伪装成票主，存档同归票主 |

## 失败码映射

| 码 | 含义 | 本模型中的触发点 |
|---|---|---|
| `88500005` | Denuvo 反篡改与滥用处罚族（约 2 周） | 伪造 AppTicket 激活、家庭共享叠加假许可、两条所有权来源 |
| `88500012` | 票据过期或不新鲜 | ETicket 超 30 分钟、nonce 不匹配、旧 fresh 票未清 |
| `012` | 交叉校验不一致 | AppTicket 与 ETicket 或 858 回的 SteamID 不同源 |
| `54` | SteamStub 读票失败 | 伪造票 appid 或签名偏移越界、票太短 |
| CM `eresult=15` | 服务端拒绝所有权更新 | 858 无凭据库票、无后端、伪造也失败 |

## 未定与未取证

- Denuvo 服务端在哪一步比对设备 token、账号与票，没有报文级证据，只有错误码与现象。**[推]**
- `88500005` 的「两条所有权来源」是解释，不是抓包结论。**[推]**
- 家庭共享的真许可与内核伪造的「真拥有」是否在服务端不自洽：未定。旧观察（共享加 lua 启动报 `88500005`，卸内核后纯原生共享可进）支持不自洽；新观察（自动落盘后 gao819 共享加 lua 启动成功，凭据库落 184 字节真票）支持可共存。两次观察的前置状态不同（旧票或凭据库残留对干净库），缺报文级证据，不能互相否定。**[测]**
- 导出侧「服务端拒绝」未定位到报文级证据：两次提取在 GUI 侧均为 `success=True`，失败表现为其后的 `88500005`，即拒绝点在导入后的 Denuvo 激活。定论需要 858、5527、859 的字段级差异，目前没有。**[测]**
- 旧版客户端把票写在 `HKCU` 因而支撑切号，只有现象与上游 README 的措辞佐证，缺旧版文件样本。**[测]+[推]**
- 无铸造后端时票只能来自 `.ost`、lua `setETicket` 或自动落盘；S3 与 S6 走的都是「凭据库已有真票」路径。**[码]**

## 操作规则

- 导出授权前必须让该 app 不在 lua 里，否则导出的是伪造 AppTicket。
- 家庭共享的游戏不要挂 lua 做导出或提取；运行时启动已由自动落盘覆盖。
- 纯假入库不必指望 D 加密能过，能过的前提是手里有一张真票。
- 导入的 AppTicket 与 ETicket 必须同属一个账号；`compat` 只在窗口外仍复验身份的严格标题上用，代价是存档归属票主。
- 想恢复「切号即用」，依赖 858 与 IPC 成功分支的自动落盘；凭据库被清空后要再做一次真许可启动。
