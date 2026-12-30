# 清单、密钥与请求码

> 适用范围：修改或排查解密密钥、访问令牌、清单 GID 覆盖、请求码拦截与投喂约束时。
> 最近核对：2026-12-26，`Hooks_Decryption`、`Hooks_Manifest`、`Hooks_Misc::IsAppInfoId`、`Hooks_NetPacket::GetLoginState`、`ManifestDepotRetry.h`、`PicsRequest.h`、`LuaConfig`、`ManifestClient` 与 `Hooks_NetPacket_AccessToken`/`UserStats`。

## 解密密钥

Lua 通过 `addappid(depotId [, flag] [, key64])` 登记 AppId 或 depot：第 1 参数写入 `DepotKeySet`，第 2 参数当前被忽略，第 3 参数必须是恰好 64 字符的字符串才作为密钥；同一 id 已有非空密钥时，新的空密钥不会覆盖它。登记同时使该 id 受 `HasDepot` 管辖并进入包 0 注入。

`Hooks_Decryption::ConfigStoreGetBinary` 拦截 Steam 的 `ConfigStore::GetBinary`：首次遇到 `k_EConfigStoreUserLocal` 时保存 ConfigStore 指针；当键名以 `DecryptionKey` 结尾且前面是路径分隔符时，把上一段路径解析为十进制 depot id，若 `LuaConfig::GetDecryptionKey` 返回非空密钥且调用方缓冲区足够，就把十六进制密钥解码后写入并返回字节数；缓冲区为空或过小只告警。未命中、解析失败或容量不足时一律调用原函数。

已知边界：`addappid` 只检查密钥长度是否为 64，不验证十六进制；`GetDecryptionKey` 解码时非十六进制字节按 0 处理，长度不是 64 的参数被静默忽略、最终为空密钥。错误密钥由 Steam 解密失败体现，内核不会拒绝写入。日志在供给密钥时会以十六进制打印密钥，属于敏感信息。

## 访问令牌与统计

`addtoken(appId, decimalUint64)` 写入 `AccessTokenSet`。出站 PICS 产品信息请求（eMsg 8903）经 `Hooks_NetPacket_AccessToken::HandleSend` 与 `PicsRequest::Amend` 处理：以 `LuaConfig::GetAllDepotIds()` 的全量配置为集合，把请求中缺失的 ID 补进同一原生帧，已有项缺 token 时填上 `GetAccessToken` 的非零值（已有 token 不覆盖）；保留原 job、sequence、packages、single_response 与 `meta_data_only`。不把元数据请求翻成完整数据请求：2026-12-26 实机把约 101 个原始 App 的请求改为完整请求后，原生 `UpdatesJob` 超时并约 20 秒后才重试；保留 `meta_data_only=true` 时原生自行 HTTP 拉取 appinfo。只有实际改动了请求才重新序列化，超限则放弃改写、原样发送。

入站 8904 `CMsgClientPICSProductInfoResponse` 由 `Hooks_NetPacket_AccessToken::HandleRecv` 解析：`apps`(1)、`unknown_appids`(2)、`packages`(3)、`unknown_packageids`(4)、`meta_data_only`(5)、`response_pending`(6)、`http_min_size`(7)、`http_host`(8) 是实际线格式，不能照搬请求的字段顺序。配置 ID 出现在 `apps` 且 `Hooks_Misc::IsAppInfoId` 与 `IsDepotOnlyId` 都未确认时重新排队等待；出现在 `unknown_appids` 时由 `Hooks_Misc::MarkPicsDepotOnly` 标为 depot-only 并取消该 ID 的等待与移除。响应到达时 Steam 尚未处理该包，不在回调里把 appinfo 当作已加载。实际判定由 `IsAppInfoId` 查询本地 `common/name`，`GetOrAddAppData` 首次读到非空 hash 时只负责再次 `QueueAdditions`；非空 hash 本身不能区分 App 与 depot。

统计相关出站请求由 `Hooks_NetPacket_UserStats` 改写：`Player.GetUserStats#1` 只处理不带 `sha_schema` 且 App 受 Lua 管辖的请求，记录 `jobid_source` 到 AppId 的映射并把 `steamid` 换成目标 SteamID；`CMsgClientGetUserStats` 强制 `schema_local_version=-1` 并替换 `steam_id_for_user`。入站对应响应按 App 归属改写结果：147 响应置成功并按匹配的 job 清空 `stats`；819 响应清空 `stats` 与 `achievement_blocks`、置成功，并在 CloudRedirect 活动时回填其成就数据。目标 SteamID 优先取 Lua `setStat`，其次在 `[stats] enable_api=true` 时向源码内置 HTTPS 接口查询并缓存，最后回退代码内默认值；统计接口为 `https://stats.luastools.xyz/{appid}`，以 `StatsClient.cpp` 为准。

`Player.ClientGetLastPlayedTimes#1` 的入站 147 由 `Hooks_NetPacket_Playtime` 读取：CloudRedirect 活动时对 `CloudRedirectHost::GetRedirectedAppIds()` 返回的无有效许可 Lua App 调用 `CR_GetPlaytime`，有数据时按 appid 原地更新已有 `games` 项或追加缺失项并写回 `games` 的 `appid`、`last_playtime`、`playtime_2weeks`、`playtime_forever` 与平台时长字段，不修改 `first_playtime` 等其它字段；已存在项按 appid 去重，重复候选和零值数据跳过。该路径不依赖 CloudRedirect 的 slot5 回填。`[cloud]` 的 App 集合只收无有效许可的 Lua AppID：`LuaConfig::IsOwned` 或 `Hooks_Package::IsSharedLicense` 命中的游戏在注册集合、`IsApp`、`HandleCloudRpc`、`Notify*`、`GetAchievements` 与 `GetPlaytime` 均被排除，避免覆盖自购/家庭共享游戏的官方云存档与时长。初始化后 `CheckAppOwnership` 首次识别真拥有、或共享许可增删时，`CloudRedirectHost::RequestAppSetSync` 只登记请求，由宿主私有 worker 重新执行 `CR_SetApps`，不在许可钩子或 CR 回调内重入；`CR_GetPlaytime`/`CR_GetAchievements` 以 try/catch 隔离异常。实际 760 客户端是否同时触发 CR 的 slot5 回填、是否出现重复 appid 或库页时延，属于实机未验证边界。

## 清单 GID 覆盖

`setmanifestid(depotId, gidString [, size])` 以十进制字符串指定清单 GID，`size` 被忽略并恒为 0。覆盖按来源文件保存，同一 depot 由多个文件覆盖时取最近解析的文件，卸载后回退或移除。

`Hooks_Manifest::BuildDepotDependency` 先调用原函数；返回真且 `pDepotInfo` 非空有内容时，清掉该 AppId 的重试记录并继续按覆盖表改写 `ManifestGid` 与 `ManifestSize`，覆盖 size 为 0 时保留原大小。若原函数返回真但 `pDepotInfo` 为空或数量为 0，且 `AppId` 非零、`HasDepot(AppId, false)` 为真，则返回 `false`：Steam 在 appinfo 刷新窗口可能暂时返回 0 个 depot，调用方会把空列表存成结果，随后更新任务把游戏标成完全安装，表现为入库后瞬间完成或挂载数为 0；让调用失败可保留旧配置。该判断只看 `pDepotInfo`，不看属于其它 App 的 `pSharedDepotInfo`。

### 零 depot 的退避重试

- 失败时 `Hooks_Manifest` 把 AppId 登记进独立重试表，由工作线程在 2 s、10 s、30 s 后各调用一次 `Hooks_Package::RetryLicenseUpdate`（包装已有的 `MarkLicenseAsChangedAndProcessUpdates`）。一旦目标再次进入 `BuildDepotDependency` 并返回非空列表就删除记录并记 INFO，三次后仍为空则留一条 WARN 并保留不活跃墓碑，后续自然调用不重复告警或重启轮次。2026-12-24 Debug 实机复现零自有 depot 后，三次 `RetryLicenseUpdate` 都返回 ok，但目标 App 没有再次进入 `BuildDepotDependency`，因此当前实现只验证到告警、排期和放弃日志，自愈效果未达成。纯计时规则在 `src/Utils/ManifestDepotRetry.h`。
- 首次失败的原因按优先级分类：`Hooks_NetPacket::GetLoginState` 为 `LoggedOut` 时写「Steam 未登录，跳过重试」且不排期；否则 `Hooks_Misc::IsAppInfoId` 无 `common/name` 记「本地无该 app 的 appinfo」，有则记「appinfo 存在但 depots 段为空」。登录态由入站 `ClientLogOnResponse`（751，eresult=1 为已登录）与 `ClientLoggedOff`（757）更新，启动默认 `Unknown`，只用于日志与跳过判断，不改写报文。
- 同一 AppId 只登记一次，重试期间再次收到空结果只记 DEBUG，不重复 WARN、不重置计时。Lua 文件变化后 `LuaFileWatcher::ProcessChanges` 调用 `Hooks_Manifest::OnLuaReloaded` 清空全部记录；工作线程卸载时 join。重试期间 Lua 中已不存在的 AppId 在工作线程检查时丢弃。
- 离线自检覆盖原因优先级与 2/10/30 s 调度；实机只验证了零 depot 告警与退避触发，未验证到恢复，详见 `Doc/TODO/进行中/261022-空depot守卫的退避重试.md`。

## 请求码拦截与投喂约束

Steam 通过服务方法 `ContentServerDirectory.GetManifestRequestCode#1` 请求清单下载码。出站 151 侧，`Hooks_NetPacket_Manifest::HandleSend` 要求请求带 `depot_id`、`manifest_id`、请求头带 `jobid_source`，且 `HasDepot(depot_id)` 为真（默认参数，`MarkOwned` 后不再拦截）。满足条件时启动 `std::async` 任务调用 `ManifestClient::FetchManifestRequestCode`，以 `jobid_source` 为键把 `shared_future` 存入 `g_CodeFutures`，不改写出站请求体。

入站 147 响应按 `jobid_target` 查表；查到后先摘除并立即 erase，再在 `RecvPkt` 回调内最多等待 30 秒。超时、取结果抛异常或取到 0 码时记录告警并放行原响应；拿到非零码时把响应头 `eresult` 改为成功，响应体重写为只含 `manifest_request_code` 的响应，超限则放弃修改。`g_CodeFutures` 唯一的移除点是收到匹配响应，响应不来时条目会长期保留，没有容量上限、超时淘汰或后台清理。这段同步等待发生在网络接收回调内，慢请求码来源或慢 Lua 脚本会推迟同线程其它入站报文的处理。

`ManifestClient::FetchManifestRequestCode` 的取码顺序为：

1. `fetch_manifest_code_ex(app_id, depot_id, gid)`，仅当调用方传入非零 appId 与 depotId 且 Lua 定义了该函数时调用。
2. `fetch_manifest_code(gid)`，Lua 定义了该函数时调用。
3. 配置的 HTTP 提供商。

Lua 函数可返回整数或纯数字字符串；返回 `nil`、非数字字符串或抛错会回落到下一来源；返回 0 视为“已解析但无码”，不再尝试后续来源，入站侧因 code 为 0 放行原响应。超过 `2^53` 的整数应返回字符串。Lua 可用内核注册的 `http_get` 与 `http_post` 发起请求。HTTP 提供商由 `[manifest] url` 选择：`opensteamtool`（默认）、`wudrm` 与 `steamrun`，前两者返回纯数字文本，后者为 JSON 的 `content` 字段；未知名称告警并回退 `opensteamtool`。各类超时由 `[manifest] timeout_*_ms` 控制。

投喂约束：内核不下载清单文件，也不写 `depotcache`，只提供许可、密钥、GID 覆盖与请求码。因此下载可行需要 Lua 配置了 depot 与密钥，清单文件按客户端读取的目录约定放置且 GID 与请求一致，请求码请求能由 Lua 或 HTTP 来源给出非零值。清单放置由 OSTGUI 或用户操作完成，内核不检查文件是否存在；根 README 称 Valve 已对非拥有者收口请求码、并非所有游戏都能下载，这是产品说明中的既有结论，本轮未联网复测。

## 已知限制与边界

- 密钥只做长度检查，不验证十六进制，错误不会在内核侧报错。
- 请求码等待最多占用接收回调 30 秒；`g_CodeFutures` 无淘汰与上限；Lua 取码函数在异步任务线程中同步执行，不当脚本会拉长等待。
- 请求码改写仍使用默认的 `HasDepot(appId)` 判定，App 被 `MarkOwned` 后退出；PICS 8903 的补全/token 注入覆盖 `GetAllDepotIds()` 的全量配置，不再因 `MarkOwned` 排除。
- PICS 8903/8904 的纯逻辑由 `pics_policy_selftest` 以独立线格式夹具验证；2026-12-27 Debug 实机中补全后的请求被 Steam 接受，原生经 HTTP 拉取 appinfo 后入库，未再超时。其他客户端版本的 PICS 行为仍需按版本确认。
- 第三方请求码服务的可用性与返回格式无法由源码保证；Lua 文件在内核进程执行任意代码，只能加载可信脚本。
- 零 depot 重试只在客户端已上报成功登录或登录态未知时触发；`LoggedOut` 只记日志不排期。三次放弃后用墓碑压住重复告警，要重新尝试需 Lua 重载或该 App 先成功构建一次；实际恢复效果依赖 appinfo/PICS 及时落地，未实机验证。
