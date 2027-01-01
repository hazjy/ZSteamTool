# 构建、部署与验证

> 适用范围：搭建环境、生成 Debug/Release 部署件、判读日志、运行自检与手工验证。
> 最近核对：2027-01-02，`build.bat`、`src/CMakeLists.txt`、`src/Utils/Logging/`、`src/tests/`、`src/Utils/SteamMetadata/PicsRequest.h`、`tools/`、`.github/workflows/` 与打包发布规则。

## 构建

需要 Windows 10/11 x64、CMake 3.20 及以上与 Visual Studio 的 MSVC x64。在仓库根运行 `build.bat`：未设 `GENERATOR` 时优先用 `Ninja Multi-Config`，否则用 `Visual Studio 17 2022`；默认构建 Release 与 Debug，并额外构建 `extract_tickets`。Visual Studio 生成器可用 `set TOOLSET=v145 && build.bat` 指定工具集；不匹配时常见 `MSB8020` 或卡在 TryCompile。`cmake` 不在 PATH 时用 Visual Studio 自带的 CMake；更多环境问题见工作区 `Doc/开发经验.md` 第五节。复用 Ninja 构建目录时需在已载入 MSVC 环境的终端中构建（x64 Native Tools 或先调 `vcvars64.bat`），否则会报找不到 `cstdint` 等标准头；切换生成器需清空 `build` 或换目录。

依赖由 `FetchContent` 获取 Lua 5.5、Detours、spdlog、protobuf 3.15.3 与 tomlplusplus 3.4.0；`FetchCache.cmake` 优先使用 `.deps/<name>-src` 下的预填源码，完整时无需联网。目标显式 `/utf-8`、运行库静态链接；`build/tools/` 下构建 `protoc` 与 `ipc_codegen` 生成网络消息与 IPC 头，不进入发行目录。Debug 链接完整 protobuf 与 spdlog，有日志；Release 链接 `libprotobuf-lite`，日志宏为空操作。CMake 缓存变量 `OST_ETICKET_URL` 可写入在线铸造地址，空串关闭，Lua `seteticketurl()` 运行期优先。

版本号手工同步两处：根 `VERSION` 供发布校验，`src/CMakeLists.txt` 的 `project(OpenSteamTool VERSION x.y.z)` 是编译期来源，配置时生成 `OpenSteamToolBuildInfo.h` 与 `version.rc`。`.github/workflows/main.yml` 只能手动触发（`workflow_dispatch`），输入已发布的 Release 标签后校验两处版本号、对应 Release 已发布且正文非空，再构建，并把两个配置各两个 DLL 及示例生成的 `opensteamtool.toml` 打 zip 上传到该 Release。发布 Release 或推送分支本身不会触发构建。

## 打包与发布

- 中间迭代不打包；本地直接部署 `build\Debug\` 或 `build\Release\` 的两个 DLL，配置文件由 `opensteamtool.example.toml` 生成到 Steam 根目录。打包只在交付验证或发布时进行，发布包目录只保留最新一份。
- 正式版放 `发布包\正式版\ZSteamTool-v<版本>.zip`；测试版放 `发布包\测试版\`，包名带改动后缀与日期或 `-rN`，每次改动换名字。测试包交付后即删除，不长期保留。
- 临时测试包与临时文件统一放工作区根 `临时文件\`。部署快照只用于省去重编，放 `内核备份\<日期>-<主题>\`，用完即删。`manifest.lua` 不进仓库与 zip。
- 正式发布前先与用户确认版本号；Release 标题只写 `v<版本>`，说明放正文。正式包内只放 `Debug\`、`Release\` 与 `opensteamtool.toml`，更新说明不进包。
- 创建或上传 Release 后，接口短时间可能显示 0 个附件，不要据此删除重建；用 Release 附件的 `digest`（SHA-256）与本地包的 SHA-256 比对确认。

## 部署

1. 备份 Steam 根目录的 `OpenSteamTool.dll` 与 `xinput1_4.dll`，从 `build\Release\`（日常）或 `build\Debug\`（排障）复制两个 DLL 覆盖；回滚时拷回并重启 Steam。
2. 残留的旧版 `dwmapi.dll` 代理应删除；配置放根目录 `opensteamtool.toml`，升级用户无需覆盖。
3. Lua 放 `<Steam>\config\lua\`，或用 `[lua] paths`、OSTGUI 的 Lua 路径指定；内核只扫描这一处。完成后完全退出并重启 Steam。

## 日志位置与判据

只有 Debug 写日志，目录 `<Steam>\opensteamtool\`，含 `main.log` 与 `LogModules.def` 注册的模块日志，常用的有 `ipc`、`netpacket`、`manifest`、`package`、`steamui`、`pipe`、`misc`、`onlinefix` 等。

- 每个 logger 创建时截断文件，每条记录立即落盘，一次启动只保留本次会话。
- 记录含时间、级别、线程与源位置。`[log] level` 默认 `debug`，改 `trace` 并热重载后能看到更细分支与 `Log level updated`。
- 模块日志为空只说明本次未写出达到级别的记录，不等于没执行；先调高级别再搜关键字。
- Release 无日志，只能靠库与游戏表现、下载状态、弹窗判断；表或函数缺失的弹窗仍会附版本、Build ID 与 DLL 哈希。
- 日志与弹窗可能含 SteamID、票据与解密密钥内容，属于敏感信息，对外反馈前先处理。

定位入口：`main.log` 配置与缓存，`ipc.log` 身份与票，`netpacket.log` 报文与请求码，`package.log` 许可，`steamui.log` 库条目，`pipe.log` 握手与授权，`misc.log` 会话。

## 自检与排查工具

仓库有四个不依赖 Steam 与网络的离线自检，均构建到 `build\Release\`；输出 `...: PASS` 且退出码 0 表示通过：

```powershell
cmake --build build --config Release --target family_policy_selftest kernel_utils_selftest cloud_redirect_policy_selftest pics_policy_selftest
.\build\Release\family_policy_selftest.exe
.\build\Release\kernel_utils_selftest.exe
.\build\Release\cloud_redirect_policy_selftest.exe
.\build\Release\pics_policy_selftest.exe
Write-Output $LASTEXITCODE
```

- `family_policy_selftest`：验证 `OwnershipQualifies`、`ShouldRewriteOwner`，以及 `FamilyStopAckPolicy` 的 70/71 秒边界、10 秒调度与重试、同会话令牌、代次失效和空 5410 帧组装，不验证 Hook 安装、真实发送上下文、服务端是否接受报文或是否断线。它的断言在 Release 下也保持启用（CMake 加 `/UNDEBUG`）。
- `kernel_utils_selftest`：验证 `NetPkt` 对现行、旧版、第三种未知布局与坏首部的处理、缓存读写、`ManifestDepotRetry` 的原因分类优先级和 2/10/30 s 调度，以及假授权基础 App 保留 Lua 修改时间、DLC 使用固定旧购买时间且排除无效父 AppID 的判定。用始终启用的 `CHECK` 宏，曾把调度断言故意改错确认进程非零退出后恢复。
- `cloud_redirect_policy_selftest`：验证 `CloudRedirectPolicy::FilterRedirectedApps` 的去零、去重、保留输入顺序，以及 `PlanPlaytimeMerge` 对无许可 App 的筛选、已存在 App 的原地更新/不存在 App 的追加标记、全零数据跳过和“先过滤 license 再调用 `CR_GetPlaytime`”的调用顺序。它不验证 `cloud_redirect.dll` 的导出解析、147 报文改写、protobuf 字段兼容或真实游玩时长是否在库页显示。
- `pics_policy_selftest`：用独立线格式夹具验证 8904 响应字段号、未知 ID 与截断拒绝，以及 `PicsRequest::Amend` 的补缺失 ID、token 保留/补齐、幂等、空配置不改写、102 个 App 的大批次、始终保留原生 `meta_data_only` 与 job 字段。它不验证真实 Steam 的 PICS 响应、原生 HTTP 拉取、Hook 安装或 SteamUI 是否显示。

这四个自检只证明纯规则，不证明 Hook 安装、真实 `steamclient64.dll` 的包布局、Steam 注入窗口里的空 depot 恢复或热重载入库；这些必须实机验证。云存档重定向还必须在 Steam 760 + CloudRedirect 2.7.0 DLL 下核对 `cloud_redirect.log` 的 `All hooks ACTIVE`、`Sync gates` 与 `slot5/GetLastPlayedTimes` 记录，不能仅凭离线自检判定。

`tools/diag/` 是只读 Python 排查脚本，不参与构建与发布，需 Python 3，部分脚本需 `capstone` 或 Debug PDB，清单见 [tools/diag/README.md](../../tools/diag/README.md)；最常用的是 `python tools\diag\verify_patterns.py <客户端 DLL> <签名表.toml>`。`extract_tickets` 随 `build.bat` 构建到 `build/tools/<Config>/`，加载本机 `steamclient64.dll` 并连接已登录会话，在运行目录的 `<AppId>\` 下导出所有权票、加密票与摘要；运行前须登录 Steam，产物是账号凭据，只在隔离目录使用。`tools/p2ptest/` 是独立 P2P 探针，不参与 `build.bat`，见 [tools/p2ptest/README.md](../../tools/p2ptest/README.md)。

文档检查：`powershell -ExecutionPolicy Bypass -File tools\doc-check.ps1` 检查相对链接、`最近核对` 元数据与旧路径残留；它不能证明机制描述与代码一致。

## 只能靠实机确认的结论

源码、离线自检与构建只能确认内核判定逻辑与安装结构；下列内容必须实机验证：

| 范围 | 源码不能确认的部分 | 最小证据 |
|---|---|---|
| 家庭共享并发实验 | 服务端是否接受升级许可、`owner_id=1` 与空 5410，倒计时后是否断线 | 双账号完整共享会话的 `package.log`、`netpacket.log` 与掉线结果 |
| 联机会话与大厅 | 能否稳定建房、弹邀请、被对端加入，其它游戏是否适用 | 两端同配的大厅响应与对端加入过程 |
| Denuvo 与授权 | 激活成败、设备 token 失效时机、各类失败码 | 游戏报错与 `ipc.log`、`netpacket.log`、`pipe.log` |
| 云存档重定向与进程注入 | 自备 `cloud_redirect.dll` 或注入 DLL 是否生效 | `main.log`、`inject.log` 与游戏侧现象 |
| 签名表与客户端更新 | 是否有可用表、地址是否正确、Hook 是否全装上 | 弹窗与日志、`verify_patterns.py`、小样本回归 |
| 线程模型假设 | 是否并发进入收发 Hook、Lua 热重载是否与 Hook 读写冲突 | 压测或崩溃转储，目前无证据 |

联机大厅的旧实测、Denuvo 失败码、家庭共享旧观察、签名表曾出现重复地址等结论来自既有实测，本轮只核对源码落点，未启动 Steam 复测；相关文档按历史结论或推断标注。

## 已知缺陷与边界

| 事项 | 位置 | 现状 | 详见 |
|---|---|---|---|
| 收发缓冲无锁 | `Hooks_NetPacket.cpp` | 全局收发缓冲与状态未同步，并发进入会数据竞争；实际是否并发未验证 | [架构总览](architecture.md) |
| 请求码等待且 future 不淘汰 | `Hooks_NetPacket_Manifest` | 入站 147 在回调内最多等 30 秒；`g_CodeFutures` 只在收到匹配响应时移除 | [清单与请求码](subsystems/manifests-and-decryption.md) |
| 密钥只校验长度 | `lua_addappid`、`GetDecryptionKey` | 只检查 64 字符，不验证十六进制；非十六进制按 0 解析 | [清单与请求码](subsystems/manifests-and-decryption.md) |
| 858 注释与实现不符 | `Hooks_NetPacket_OwnershipTicket` | 旧注释称非 protobuf，实现已用 protobuf 解析 | [Denuvo 与授权](subsystems/denuvo.md) |
| env-less 识别边界 | `PipeManager`、`Hooks_Misc` | 无环境变量、重试窗口内无 pipe AppId 且未配 `addprocess` 时不进入授权 | [联机会话](subsystems/online.md) |
| 家庭并发实验未实测 | `Hooks_FamilyBypass`、`Hooks_NetPacket` | 默认关闭；开启需重启；内置签名仅一个客户端版本核对过 | [许可与家庭共享](subsystems/ownership-and-library.md) |

此外，`Hooks_KeyValues`、5527 处理、Tokeer、`AppUpdater` 与 `pinApp` 不在启动路径。

## 验证记录写法

记录结论时写明构建配置、内核版本、Steam 客户端版本或哈希、场景与证据。临时路径、一次性数字与调试流水放提交信息或测试记录；只做构建或离线自检时如实说明，不要写成实机验证。
