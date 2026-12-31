# 架构总览

> 适用范围：理解内核结构、启动顺序、Hook 框架、配置与元数据加载、线程和状态边界。
> 最近核对：2026-12-26，ZSteamTool v1.2.4 工作区源码与配置示例。

## 进程与模块边界

两个 DLL 都运行在 `steam.exe` 进程内。`src/xinput1_4/xinput1_4.cpp` 转发真实 XInput 并导出同名函数与若干序数导出；宿主为 `steam.exe` 时它把同目录的 `OpenSteamTool.dll` 载入同一进程。主 DLL 再加载 `steamclient64.dll` 与 `steamui.dll`，安装 Hook 并启动配置监听。默认不写游戏进程；`[[inject]]` 与 CloudRedirect 是显式开启的可选扩展。内核只改变本机 Steam 客户端的行为，签名与许可账本不受影响。

## 启动与加载

`src/dllmain.cpp` 的 `DllMain` 只在宿主为 `steam.exe` 时启动分离线程 `InitThread`，文件读写、模块加载、扫描与安装都在该线程完成：

1. `Log::Init` 创建 `<Steam>\opensteamtool\main.log`；`InitializeSteamComponents` 以宿主 exe 路径确定 Steam 根目录并加载 `steamclient64.dll` 与 `steamui.dll`，任一失败则中止。
2. `Config::Load` 读取配置，`Log::InitModules` 建立模块日志，`SteamDiagnostics::Initialize` 记录版本、Build ID 与两个 DLL 哈希。
3. `PatternLoader::Load` 与 `IPCLoader::Load` 按 DLL 哈希取表，随后解析 Lua 目录、启动配置与 Lua 监听线程，再由 `SteamUI::CoreHook` 与 `SteamClient::CoreHook` 安装 Hook。
4. 缓存表缺少函数时安排一次后台重取并弹窗汇总，最后初始化可选 CloudRedirect。

正常卸载时停止监听线程、卸载 Hook、释放 VEH 并关闭 CloudRedirect；进程退出路径只 detach 监听线程，避免静态线程析构终止。

降级规则：注入失败不影响 Steam 启动。签名表缺失时弹窗并停用该模块全部 Hook，另一模块照常工作；IPC 表缺失时只停用依赖它的处理器；单个 Hook 目标缺失或 Attach 失败只影响自身并清空原始指针。配置首次解析失败用默认值，已有有效配置时保留旧值；Lua 出错只记日志。

## 核心组件

| 组件 | 代码入口 | 职责 |
|---|---|---|
| 包与许可 | `src/Hook/Hooks_Package.cpp` | 注入包 0、改写 `CheckAppOwnership`、维护共享许可与出借方 |
| 网络包 | `src/Hook/Hooks_NetPacket.cpp` | 收发两个入口，按 eMsg 与 job 名分发票据、请求码、统计、好友播报、家庭共享与云 RPC |
| IPC 与身份 | `src/Hook/Hooks_IPC*.cpp`、`Hooks_Misc.cpp`、`Hooks_CallBack.cpp` | 握手分发、身份与票据改写、`-onlinefix` 解析、邀请回调 |
| SteamUI | `src/Hook/Hooks_SteamUI.cpp` | 库条目加入与移除的界面侧改写 |
| 解密与清单 | `src/Hook/Hooks_Decryption.cpp`、`Hooks_Manifest.cpp`、`Steam/NetPacket.h` | 供给密钥、覆盖清单 GID、拦截空 depot 结果并退避重试；运行时探测网络包布局 |
| 管道与实验 | `src/Pipe/`、`Hooks_FamilyBypass.cpp` | 握手识别、Denuvo 状态机、可选注入、默认关闭的家庭并发策略 |
| 基础设施 | `src/Utils/`、`src/OSTPlatform/`、`src/Steam/` | 配置与元数据、票据、平台封装、结构与消息定义；`Hooks_Misc` 经 `GetOrAddAppData` 捕获 appinfo 缓存，`PicsRequest` 与 `Hooks_NetPacket_AccessToken` 负责 8903 补全配置 ID/token（保留原生 meta_data_only）及 8904 分类 |

以下代码仍在编译产物中但不属于启动路径：`Hooks_KeyValues` 安装被注释；入站 5527 处理分支被注释，加密票由 IPC 负责；Tokeer、`AppUpdater`、`Mirror` 保留源码但启动不调用；`LuaConfig::pinApp` 未注册给 Lua。

## Hook 框架

`steamclient64.dll` 与 `steamui.dll` 内的目标不使用 `GetProcAddress`，统一由 `PatternLoader::FindPattern` 按函数名的 FNV-1a 哈希查表：优先用 `rva`，否则按带通配符的 `sig` 扫描模块镜像。签名表与 IPC 表按客户端 DLL 的 SHA-256 缓存；辅助解析只出现在加载器、`SteamDiagnostics` 读取 Build ID 以及停用代码中。

`src/Hook/HookMacros.h` 封装 Detours 事务：`HOOK_FUNC` 生成原始指针与跳板，`HOOK_BEGIN`/`HOOK_END` 内执行 `Detour::Attach`，失败时清空原始指针并标记事务失败；`RESOLVE_*` 只解析内部函数不安装跳板。`SteamClient::CoreHook` 依次安装上述各客户端 Hook。

`src/Utils/HookSupport/VehCommon.*` 用 VEH 与 `int3` 处理只需读参数或取 `this` 的入口。一次性站点首次命中后恢复原字节并把 `RCX` 存到指定指针，用于捕获 `GetPackageInfo`、`GetAppByID`、`MarkAppChange` 等；持久站点在回调后单步重写 `0xCC`，目前只用于 `SpawnProcess`。

## 配置、Lua 与热重载

`<Steam>\opensteamtool.toml` 每次重载整体替换快照，`ConfigFileWatcher` 监听所在目录并在静默 500 毫秒后重新加载。`[log]`、`[denuvo]`、`[presence]`、`[stats]`、`[manifest]`、`[[inject]]` 对重载后的调用生效；`[lua] paths` 变化会重启 Lua 监听并刷新许可；`[cloud]` 只在启动时读取；`[family] experimental_concurrent` 只在启动时决定是否安装实验 Hook，启动为真后改回假立即旁路，反向修改需重启；`[onlinefix] env_session` 只影响后续握手。

Lua 目录默认 `<Steam>\config\lua\`，`[lua] paths` 非空时只扫描列出目录，相对路径按 Steam 根目录解析。`LuaConfig::ParseFile` 按行累积并执行任意 Lua 代码，出错按行记日志；文件变化由 `LuaFileWatcher` 调用 `ParseFile` 或 `UnloadFile` 处理并刷新许可。同一 AppId 可由多个文件提供，按文件维护引用计数；清单覆盖取最近解析的文件，卸载后回退。已注册指令的语义见对应子系统文档。

## 元数据与缓存

`pattern` 与 `ipc` 两个通道的表按客户端 DLL 的 SHA-256 存放在 `<Steam>\opensteamtool\<channel>\<component>\<sha256>.toml`。签名表条目包含 `name`、`rva`、`sig`；IPC 表按接口组织方法，至少需有 `IClientUser::GetSteamID` 与 `IClientUtils::GetAppID`。

`RemoteToml::Fetch` 优先读缓存，只有缓存缺失或为空、`force_refresh`、坏表重取时才联网。内置镜像链见 `RemoteToml.cpp` 的 `kDefaultTemplates`，按序尝试并在首个 200 停止，传输失败对同一地址重试一次。`[remote] url_template` 非空时整体替换内置链，每项必须包含 `{channel}`、`{component}`、`{sha256}`。

自愈规则：缓存表解析为空、缺少必需接口或没有方法时删缓存并强制重取一次；缓存命中但缺少某个 Hook 函数时，后台重取该模块签名表写回缓存，每模块每会话一次，不阻塞启动也不热载。模块表加载失败或函数缺失会弹窗，附带版本、Build ID 与 DLL 哈希。

## 线程与持久化

除初始化与两个监听线程外，Hook 回调运行在 Steam 的 IPC、网络收发、界面与包处理线程；清单取码用 `std::async`，缺失重取、弹窗与会话看门狗用分离线程。`Hooks_Manifest` 另有一个在 Install 启动、Uninstall join 的重试线程：空 depot 登记表由互斥量与条件变量保护，到点后释放锁再调用 `Hooks_Package::RetryLicenseUpdate`，防止该调用重入 `BuildDepotDependency` 时自锁；Lua 监听线程清表时加锁并唤醒它。`Hooks_NetPacket` 的实验家庭共享在 Install 启动停玩确认线程，在卸载 Hook 前 join；待办、当前游玩集合和发送上下文由同一互斥量保护，发送在锁外执行，登录态变化会让旧代次失效。`NetPkt` 的布局索引与 `Hooks_NetPacket` 的登录态是原子变量。许可集合、库队列、清单 future 表、票据缓存、待投递队列与统计缓存有互斥量保护。

以下状态没有同步，修改前需确认线程模型：`Hooks_NetPacket.cpp` 的收发缓冲与部分会话变量假设同一时刻只有一个发送或接收进入；好友播报缓存、`-onlinefix` 状态与环境变量会话状态分散在软断点、握手、网络与 IPC 回调；`DenuvoAuth` 映射表按注释假设只在单一 IPC 线程访问；`LuaConfig` 容器在热重载线程写入时可能与 Hook 线程读取并发。这些假设均未在源码中证明。

持久化只有四类：用户维护的配置与 Lua；内核写入的元数据缓存与 Debug 日志；`HKCU\Software\Valve\Steam\Apps\<AppID>` 下的 `AppTicket`、`ETicket`、`SteamID`；其余许可集合、授权状态、fresh 票与队列均为进程内存，Steam 退出即丢失。

## 未确认与边界

- 各 Hook 回调的并发模型只有代码注释与调用路径佐证，涉及共享状态的改动需实机确认。
- 布局漂移、签名表错误或重复地址的表现只有历史实测与部分运行时校验，见 [客户端适配](subsystems/client-compat.md)。
- 云存档重定向、进程注入与家庭并发实验的实际效果依赖外部组件或服务端。
