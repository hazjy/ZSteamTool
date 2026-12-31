# 许可、库与家庭共享

> 适用范围：修改或排查假入库、库条目增删、家庭共享上报与并发实验时。
> 最近核对：2026-12-31，`LuaConfig`、`Hooks_Package`、`Hooks_FamilyBypass`、`FamilyStopAckPolicy`、`Hooks_SteamUI`、`Hooks_Misc` 与 `Hooks_NetPacket.cpp` 的家庭共享处理。

## 许可模型

内核用几组进程内集合判断许可归属。`LuaConfig::HasDepot(appId, checkOwned)` 默认 `checkOwned=true`，表示 App 在 `DepotKeySet` 中且未被 `MarkOwned` 标为真拥有；传 `false` 只问是否在 Lua 管辖内。`OwnedAppIdSet` 记录 `MarkOwned` 过的 App。`g_sharedLicenseApps` 记录原始 `CheckAppOwnership` 结果带 `bFamilyShared` 或 `bBorrowed` 的 App；`g_familySharedOwners` 按 App 保存出借方 `SteamId32`。`Hooks_Package::HasValidLicense` 为 `IsOwned || IsSharedLicense`，用于判断用户确有许可，不能用 `IsOwned` 代替，否则家庭共享游戏会被当成未拥有。

包号 0 被当作注入包：所有通过 `addappid` 登记的 AppId 追加到包 0 的 `AppIdVec`，并触发 Steam 重新处理许可更新。

## 包注入与 CheckAppOwnership

`Hooks_Package::Install` 解析 `CUtlMemoryGrow`、`MarkLicenseAsChanged`、`ProcessPendingLicenseUpdates`，捕获 `GetPackageInfo` 的 `this` 并安装 `CheckAppOwnership` 与 `DepotLicenseGate`。`CheckAppOwnership` 每次调用先执行原函数，再按以下不变量处理：

1. 首次进入时捕获 `CUser`；若包注入尚未完成，通过 `GetPackageInfo` 取包 0，只有状态为 `Available` 才追加全部 Lua depot 并回写 `m_Size`，然后标记包 0 变更、调用 `ProcessPendingLicenseUpdates` 并 `QueueAdditions`。未就绪或状态不符时等下一次调用重试。
2. 改写 `pOwn` 之前先记录原始共享状态：带 `bFamilyShared` 或 `bBorrowed` 时写入共享集合并记下非零出借方，否则从共享集合移除。顺序必须在清标记之前，否则之后认不出共享来源。
3. 仅当 `HasDepot(appId, true)` 成立时进入 Lua 分支。真拥有例外要求原结果为真、`ExistInPackageNums > 1`、当前无借用标记且出借方表无记录同时成立；命中后 `MarkOwned` 并保持许可字段，避免把自购补 DLC 的游戏改走假许可。
4. 其余命中项走假入库：包号改为 0，`ReleaseState` 设为 `Released`，置 `bOwnsLicense`、`bLicensePermanent`，清 `bFreeLicense`、`bFamilyShared`、`bBorrowed`、`bLicenseLocked`、`bLicensePending`、`bLicenseExpired`、`bGuestPass`，返回真。借用标记必须清掉，否则 Steam 仍按共享许可追踪名额与停玩通知。
5. 未命中 Lua 的 App 交给 `Hooks_FamilyBypass::ApplyOwnership`，实验未激活或不符合条件时返回原始结果。

## 热重载时的增删

Lua 文件变化或目录切换后调用 `Hooks_Package::NotifyLicenseChanged`；包 0 尚未捕获时只告警返回，启动初期的配置会在首次成功注入时一并加入。正常流程：从 `TakePendingRemovals` 取回失去全部来源的 App，循环 `FindAndFastRemove` 摘净包内副本；从 `TakePendingAdditions` 取新增项，扩容后先 `CancelRemoval` 再追加不重复项；没有实际变化则返回。有变化时先对新增项调用 `QueueAdditions`，再标记包 0 变更并触发许可更新；原生许可刷新失败只告警，不撤销已排队的 UI 通知。移除项跳过本次又加回的 App 和仍满足 `HasValidLicense` 的 App 后调用 `QueueRemoval`。`addappid` 的来源按文件维护引用计数，同一 App 由多个文件提供时只在最后一个来源卸载后移除；清单 GID 覆盖按解析顺序取最新来源，卸载后回退。

## 库可见性

许可注入只改变客户端认为用户拥有什么，条目是否显示由 steamui 的 `OwnershipFlags` 决定。界面侧等待 appinfo、`QueueAdditions`、`RunFrame`、`GetAppByID(..., false)`、`AddedOrCreated` 与 `removed_appid` 等机制见 [客户端适配](client-compat.md)；热重载新增未安装游戏所需的 PICS 8903 补 ID/token（保留 `meta_data_only`）与 8904 分类也在该文。许可侧只负责在首次注入与 `NotifyLicenseChanged` 时排队新增或移除。

## 家庭共享常规上报

出站 `CMsgClientGamesPlayed` 由 `Hooks_NetPacket_OnlineFix::HandleSend` 按 App 处理，`lender` 来自出借方记录，`inLua` 取 `HasDepot(appId, true)`：

| 条件 | 改写 | 目的 |
|---|---|---|
| 有出借方且 `inLua` | 把 `game_id` 改成占位 `kFamilySharedMaskAppId`，清空 `game_extra_info` 与 `owner_id` | 共享加 Lua 的上报不按真实 AppId 占名额、不向好友播报游戏名 |
| 仅 `inLua` | 清空非零 `owner_id` | 纯假入库条目不按共享许可记账 |
| 已被并发实验升级 | 跳过还原，保持 `owner_id=1` | 实验策略优先 |
| 其余纯共享且有出借方 | 把与出借方不同的 `owner_id` 还原为出借方 | 让服务端按正常共享占用名额 |

好友播报默认开启，出站前段的富状态改写可能已改掉栈顶 `game_id`，会影响共享加 Lua 分支是否能看见原始 AppId；排查时以 `netpacket.log` 中的实际 `game_id` 为准。纯共享还原出借方与共享加 Lua 占位两条规则来自既有实测，本轮只核对源码，未重新抓包。

## 家庭共享并发实验

`[family] experimental_concurrent` 默认关闭。启动时为真才安装额外 Hook 并启动停玩确认线程；启动后改回假会让实验逻辑旁路，启动为假后改为真必须重启 Steam。启用后内核执行五类改动：

1. `CheckAppOwnership` 对满足 `(bFamilyShared || bBorrowed) && ExistInPackageNums >= 1 && !bLicenseExpired` 的纯共享许可调用 `Hooks_FamilyBypass::ApplyOwnership`：清 `bLicenseLocked`、`bLicensePending`、`bBorrowed`，置 `bOwnsLicense`、`ReleaseState=Released`，保留 `bFamilyShared` 与包号，并记入升级集合；不再满足时移出集合。Lua 分支优先。
2. 激活时 `BIsSubscribedFromFamilySharing` 对非零 AppId 直接返回 `false`。
3. 出站 `GamesPlayed` 对升级集合中的 App，把非 0 且非 1 的 `owner_id` 改为 1；同时挂在 WebSocket 发送与 UDP `UdpQueueEncrypt` 路径，UDP Hook 只在启动时开启实验才安装。
4. 激活时清空入站 9405 `ClientSharedLibraryLockStatus` 的报文体；9406 `ClientSharedLibraryStopPlaying` 先解析记录再清空；`FamilyGroupsClient.NotifyRunningApps#1` 清空 `running_apps` 并保留其它字段。未激活时 9406 只记日志。
5. 停玩确认：正常出站 GamesPlayed（742/5410）处理后，用最终报文重建“当前在玩的已升级 App”集合；9406 命中其中任一 App，且 `seconds_left` 缺失或不超过 70 秒时，登记 10 秒后的确认，新通知重置计时。到期后用最近一次成功发出的 GamesPlayed 协议头克隆出新 job id，经原 WebSocket 或 UDP 发送函数发出空 5410；成功后清待办，失败或缺少当前会话上下文则 10 秒后重试。App 离开 GamesPlayed、登录态变化、关闭实验或卸载时取消待办。

两个实验目标先查签名表，未收录时回退内置字节签名，并要求命中位置在 `.pdata` 中对应函数入口。内置签名仅在示例配置注明的一个 `steamclient64.dll` 版本核对过；`BIsSubscribedFromFamilySharing` 找不到时实验仍部分生效，许可升级与报文改写照常执行，UDP 目标找不到时只缺 UDP 路径改写。

验证状态：`src/tests/family_bypass_policy_selftest.cpp` 覆盖 `OwnershipQualifies`、`ShouldRewriteOwner`，以及 `FamilyStopAckPolicy` 的 70/71 秒边界、10 秒调度/重试、同会话替换令牌、失效代次和空 5410 帧组装。服务端是否接受升级后的许可、`owner_id=1` 与空 5410，倒计时后是否仍以返回码 6 断线，均未做实机或服务端测试。出现异常时把开关改回 `false` 并重启 Steam。

## 未确认与边界

- 家庭共享叠加 Lua 的旧观察存在矛盾：既出现过激活失败，也出现过自动落票后启动成功；背景见 [Denuvo 与授权](denuvo.md)，目前不能据此得出唯一结论。
- 并发实验的实机效果、对端行为与封控风险均无证据。
- 空 5410 会让服务端认为本机已停止游玩，可能影响好友状态、游玩时长统计或服务端审计；ZST 只在实验开关开启时发送，不跟随样本的默认常开行为。
- `GetPackageInfo`、`CUtlMemoryGrow`、`MarkLicenseAsChanged`、`ProcessPendingLicenseUpdates` 任一解析不到时，注入或刷新会提前返回并留日志，假入库不生效。
