# 客户端适配

> 适用范围：Steam 客户端更新后排查 Hook 失效、包解析异常、入库不显示或界面行为不符时。
> 最近核对：2026-12-26，`PatternLoader`、`RemoteToml`、`IPCLoader`、`Hooks_Package`、`Hooks_SteamUI`、`Hooks_Misc`、`Hooks_NetPacket`、`PicsRequest.h`、`Structs.h`、`Steam/NetPacket.h` 与 `tools/diag/`。

## 签名表如何决定 Hook 面

内核不通过 `GetProcAddress` 查找 `steamclient64.dll` 与 `steamui.dll` 的 Hook 目标，而是用 `PatternLoader::FindPattern` 按函数名的 FNV-1a 哈希查签名表：`rva` 非零时取模块基址加 RVA，否则按带通配符的 `sig` 扫描模块镜像。签名表与 IPC 方法表按客户端 DLL 的 SHA-256 缓存在 `<Steam>\opensteamtool\{pattern,ipc}\<component>\<sha256>.toml`，同哈希只对应一个客户端版本。取表与缺失重取流程见 [架构总览](../architecture.md)。

模块表加载失败会弹窗并停用该模块全部 Hook，另一模块继续工作；单个函数查不到会记录并在安装结束后汇总弹窗。IPC 表缺失只影响依赖元数据的处理器，签名表驱动的 Hook 不受影响。

## 客户端更新后的适配

首要路径是等镜像方为新的 DLL 哈希发布签名表与 IPC 表，内核首次启动自动按新哈希取表并写缓存，通常无需重编译；镜像未发布前可把正确表手工放到缓存路径再重启。建议流程：

1. 更新前备份 Steam 根目录当前两个 DLL、源码树与可用旧版本。
2. 观察启动弹窗并查 Debug 日志中 `PatternLoader`、`IPCLoader`、`RemoteToml` 的记录，确认缺失的是整张表还是单个函数。
3. 对缓存表运行 [verify_patterns.py](../../../tools/diag/verify_patterns.py)，确认每个条目的签名仍落在标注 RVA 处；不要依赖手改缓存，镜像补表后重取会覆盖它。
4. 只有表里没有该函数、函数改名或结构体布局变化时，才需要改源码重新构建。`Structs.h` 用 `static_assert` 锁定 `CSteamApp` 大小等固定结构；`CNetPacket` 是不透明类型，由 `Steam/NetPacket.h` 的 `NetPkt` 按已知候选布局探测，不再写死字段偏移。
5. 用 Debug 版小样本回归：入库并确认库中出现，下载与解密，常规启动，联机路线，env-less 启动器类游戏，创意工坊订阅下载；确认没有新的缺失或解析失败日志。

既有纪律：客户端刚更新且 Hook 半失效时避免批量入库或更新库，以免失败状态写入配置；尽量用 Debug 并保留日志；适配完成前不要使用 Beta 通道客户端。

## Hook 脆弱面

| 面 | 目标 | 主要依赖 | 失效表现 |
|---|---|---|---|
| 网络包 | `BBuildAndAsyncSendFrame`、`RecvPkt`、`UdpQueueEncrypt` | 入口地址、`CNetPacket` 已知布局、eMsg 与 job 名 | 票、请求码、统计、好友播报与家庭共享改写失效；未知布局跳过入站帧并告警，不再按错位字段读写 |
| IPC | `IPCProcessMessage` 与 IPC 表 | 六个方法的 `funcHash`、`argc` 等元数据 | 处理器不注册或响应解析失败，身份与票据改写停用 |
| 包与许可 | `CheckAppOwnership`、`BuildDepotDependency`、`ConfigStoreGetBinary`、`DepotLicenseGate` | 入口地址与结构体字段 | 假许可、清单 GID 覆盖或密钥供给失效 |
| 启动与回调 | `SpawnProcess`、`OptedInMask`、`GetAppIDForCurrentPipe`、`SendCallbackToPipe` | 启动路径与参数位置 | `-onlinefix` 解析、邀请回调或环境变量会话失效 |
| SteamUI | `FillInAppOverview`、`BuildCompleteAppOverviewChange`、`CSteamUIAppControllerRunFrame` 及捕获的 `GetAppByID`、`MarkAppChange` | steamui 方法与结构偏移 | 新入库的未安装游戏不显示，或删除 Lua 后条目残留 |

经验上网络包按 eMsg 与 job 名分发较稳定，启动流程、回调与 SteamUI 等高层函数更易随客户端重构变化；该判断不是源码保证。

## 包层指针与结构布局

`Hooks_NetPacket.cpp` 的 `UnpackRaw` 对收发报文做两道保护：数据指针必须落在 `PlausiblePtr` 认可的用户态范围，而不只是非空，客户端布局错位时曾出现 `0xFFFFFFFF` 一类“非空但不可读”的哨兵值；报文长度需容纳固定头，且 `headerLength` 不超过剩余长度，比较用减法避免回绕。指针不合理只告警一次并跳过该帧解析、原样透传；超出内部上限的改写直接放弃，原帧照常处理。

`CNetPacket` 在 `Structs.h` 里只做前向声明，字段统一经 `Steam/NetPacket.h` 的 `NetPkt` 访问。已知候选表为现行布局 `{data=+0x10,size=+0x18}`（多两个每包版本戳）与 2026-10-14 前的旧布局 `{data=+0x08,size=+0x10}`，`static_assert` 约束表内偏移关系。`NetPkt::Read` 首次遇到入站包时按序探测：指针须为用户态对齐地址，长度在 `sizeof(MsgHdr)` 到 64 MiB 之间，`VirtualQuery` 确认整段已提交可读，且首部带 protobuf 标志、`headerLength` 不越界；通过后缓存布局索引，之后 `Read`/`Set` 直接读写对应字段。`RecvPkt`、`ReplaceRecvPacket`、Persona 注入及 Cloud/LegacyKey 队列投递都经这一层，不再直接访问字段。

两种已知布局都未通过时，`RecvPkt` 在 `main.log` 告警一次并原样调用 Steam，跳过本帧的所有修改；不写数据也不解引用未验证的候选指针。改写报文的 `ReplaceRecvPacket` 与 `ReplaceSendPacket` 把新帧复制进固定大小环形缓冲区，缓冲区没有跨线程同步，约束见 [架构总览](../architecture.md)。离线自检只用合成包覆盖探测、缓存读写与未知布局拒绝，未用旧版客户端 DLL 或实机 Steam 验证。

## 签名表异常与 DepotLicenseGate

签名表按函数名哈希索引，表内容错误时不同函数可能落到同一地址。历史上 steamui 表曾让 `FillInAppOverview` 与 `BuildCompleteAppOverviewChange` 共用同一 RVA，原因是前者签名是后者的截断前缀，结果两个 Hook 实际只生效一条；当时还观察到库中家庭共享横幅不随 `CSteamApp` 标志变化。后续表把两者分开。检查新客户端时除确认签名命中，还要留意多个函数名指向同一地址或签名互为前缀的情况。横幅现象来自既有实测，本轮未复测。

`DepotLicenseGate` 处理装包时 Steam 在拿到 depot 列表前就判定 depot 许可的问题：Hook 命中且 `depotId` 非零、`HasDepot(depotId, false)` 为真时直接返回真，否则调用原函数。目标只来自签名表，`ResolveDepotLicenseGate` 在 Attach 前校验镜像头与架构、地址在镜像内、能在 `.pdata` 查到函数项、地址等于函数入口、所在内存已提交可执行。任一项不过或表里没有该条目时只跳过这一个 Hook 并写日志；镜像补表后重取会覆盖本地缓存。

## 库可见性与 SteamUI 不变量

注入许可不等于进入库。条目是否显示由 steamui 的 `CSteamApp.OwnershipFlags` 决定，只改客户端许可不会让未安装的 App 自动生成 overview。热重载新增的 App 还要有 appinfo 才建得出 `CSteamApp`：`Hooks_NetPacket_AccessToken::HandleSend` 在出站 PICS 8903 中把 Lua 配置的 ID 与 token 补进同一原生请求，保留原 job、sequence、packages、single_response 与 `meta_data_only`。**不能把 `meta_data_only=true` 改成完整数据请求**：2026-12-26 实机中把约 101 个原始 App 的元数据请求改成完整请求（补后 166–180 项），Steam 原生 `appinfo_log` 记录 `UpdatesJob: finished Timeout` 并约 20 秒后才重试，入库反而稳定慢约 22 秒；保留 `meta_data_only=true` 时原生自行完成 HTTP 拉取。入站 8904 按实际线格式解析（apps=1、unknown_appids=2、packages=3、unknown_packageids=4），供 `Hooks_Misc` 与 SteamUI 使用。`Hooks_SteamUI` 的约束：

- `Hooks_Misc::IsAppInfoId` 以本地 appinfo 中的 `common/name` 为 App 判据，`IsDepotOnlyId` 只认 8904 `unknown_appids` 明确分类的 ID；`CAppData` 的非空 hash 对 depot 也有，不能当 App 判据。`Hooks_Misc::GetOrAddAppData` 只负责捕获 `CAppInfoCache`，并对配置 ID 首次读到非空 appinfo 数据时再 `QueueAdditions` 一次，让新增在 appinfo 真正刷新后重新标变更。
- 新增由 `QueueAdditions` 排队，`CSteamUIAppControllerRunFrame` 每帧最多处理 64 个。`DrainAdditions` 遇到未确认的 ID：明确 depot-only 的直接丢弃，其余留在 `g_waitingForAppInfo`，不按时间重试；8904 的 `apps` 记录会对仍未确认的配置 ID 重新入队，`GetOrAddAppData` 的首次数据观测再触发一次。名称查询命中只说明本地已有 App 记录，不写入 depot 分类，也不阻止后续 `GetOrAddAppData` 再排队。
- 确认 appinfo 后，界面线程对已存在的 `CSteamApp` 先清 `LicenseLocked`，在没有 `OwnsLicense`、`FreeLicense`、`SharedLicense` 时补 `OwnsLicense|LicensePermanent`，再以 `AddedOrCreated` 调用 `MarkAppChange`；条目尚未建立时不要求 `GetAppByID` 返回非空，绝不调用 `GetAppByID(id, true)`。`FillInAppOverview` 在原生生成 overview 时对 Lua App 补同样的许可位。购买时间只对非真拥有的假条目写入：基础 App 沿用 Lua 文件修改时间；假授权 DLC 由 `SteamUiPolicy::FakePurchasedTime` 按 `eProtoAppType & 32` 或有效 `ParentAppID` 识别后写固定旧时间 2000-01-01 UTC。Steam 用 `PurchasedTime` 生成 AppDetails 的 `rtPurchaseDate`，14 天内的日期会让页面把假 DLC 当新购并展示“新 DLC 已添加”横幅；2026-12-31 实机确认加载修改后的 Debug 内核并重启 Steam 后，原复现页面的横幅不再出现。
- 移除会跳过重新加入的 App 和仍有有效许可（真拥有或家庭共享）的 App。`RunFrame` 再次检查 `HasValidLicense`，清空 `OwnershipFlags`，对已卸载 App 记入待补集合并以 `AppInfoOrConfig` 通知。`BuildCompleteAppOverviewChange` 把待补 id 追加进 `removed_appid`，成功追加后才清空；留着旧标记会让后续全量重建忽略同批新增，表现为删过 Lua 后新入库游戏要重启才显示。

`AddedOrCreated` 与 `AppInfoOrConfig` 的区别、以及清理 `removed_appid` 的原因来自既有实测。判断新增是否生效可查 `pics.log` 的请求改写与 8904 分类、`misc.log` 的 `GetOrAddAppData` 观测、`steamui.log` 的入队/等待/推送记录、`package.log` 的许可标记，以及 Steam 的 `logs/appinfo_log.txt` 中 UpdatesJob 是否 Timeout；是否显示在界面仍需肉眼确认。2026-12-26 实机确认强制完整数据会触发超时；2026-12-27 Debug 实机复测保留 `meta_data_only=true` 的修正：两个新 App 热重载后原生 appinfo 正常完成下载，随后进入库，未再出现 `UpdatesJob Timeout`。

## 未确认与边界

- 镜像更新滞后时，新客户端哈希只能等待或手工放置正确表；表中的地址只对相应 DLL 哈希负责。
- “家庭库横幅由哪个函数供数”“`FillInAppOverview` 是否参与新 UI 渲染”只有历史现象，源码无法判定。
- 运行时布局探测只覆盖候选表里的两种偏移，离线自检通过不代表真实 Steam 收发包已验证；如果后续客户端再改布局，需要核对新偏移后加入候选表。
- `NetPkt` 的探测与缓存只针对入站 `CNetPacket`；发送侧的 `BBuildAndAsyncSendFrame` 参数和 UDP 路径仍按调用约定直接读数据指针。SteamUI 行为变更必须实机验证。
