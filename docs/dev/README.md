# ZSteamTool 开发文档

> 适用范围：接手、修改或排查 ZSteamTool 内核时。
> 最近核对：2026-12-23，ZSteamTool v1.2.4 工作区源码、构建脚本、配置示例与自检源码。

## 项目背景与性质

ZSteamTool 是一个在 Windows Steam 客户端内运行的第三方扩展内核，代码基于 OpenSteamTool 和 BetterSteamTools 等开源上游继续维护，并按 GPL-3.0 分发；继承的代码来源与许可证见 [THIRD-PARTY-NOTICES.md](../../THIRD-PARTY-NOTICES.md)。它不是 Valve、Steam 或上游作者的官方发布物。

内核以两个 DLL 运行在 `steam.exe` 进程内：`OpenSteamTool.dll` 负责全部 Hook、配置与业务逻辑，`xinput1_4.dll` 作为加载器在 Steam 启动时载入主 DLL。它通过按客户端 DLL 哈希加载的签名表和 IPC 元数据定位 Steam 内部函数，再读取 `opensteamtool.toml` 与 Lua 配置，拦截并改写本地权限、清单、密钥、票据、会话与界面可见性相关的调用和报文。

项目本身不提供游戏内容、许可账号或服务端。它改变的是本机 Steam 客户端的处理结果，不会修改 Valve 服务器上的账号账本，也不能伪造 Valve 签名、游戏文件或游戏自身的反篡改校验。Denuvo、联机会话和家庭共享等功能还受服务端策略、客户端内部状态和真实账号授权条件限制；`compat` 身份模式以及跨账号票据的保存方式会直接影响存档和云存档归属，启用前需要确认对应子系统说明。

ZSteamTool 与 OSTGUI 配套使用：界面负责清单源与密钥源配置、搜索入库、Lua、联机宿主和部署，内核是实际执行端。两者独立发版，通过 Steam 根目录的配置文件、Lua 目录、缓存和状态查询衔接；只升级一侧时可能出现功能不匹配。默认配置关闭游戏进程注入、云存档重定向和家庭共享并发实验，带外组件还需要用户自备并承担来源与兼容性风险。

项目只面向 Windows x64 和当前 Steam 客户端结构。Steam 大更新会改变客户端内部布局和函数位置，签名表或元数据不可用、Hook 失效、未识别函数等问题需要单独适配；签名表镜像和请求码等能力依赖外部来源，可用性会随时间变化。当前自动化自检只覆盖少量纯策略函数，绝大多数 Hook、客户端交互和服务端结果仍需构建与实机验证，具体范围见 [构建、部署与验证](testing.md)。

## 从这里开始

1. 先读 [架构总览](architecture.md)，理解两个 DLL 的启动顺序、Hook 框架、配置与元数据加载方式，以及线程和持久化边界。
2. 再读 [构建、部署与验证](testing.md)，按其中的步骤完成 Debug 或 Release 构建、部署与日志判读。
3. 按任务查对应的子系统文档，改动行为后同步修改所属文档。
4. 判断功能是否可用时以当前源码和实机证据为准；标注为未确认或未复测的内容不要当成已验证结论。

## 常用命令

以下命令在 ZSteamTool 仓库根目录执行。

```powershell
build.bat                                  # 自动选择生成器，构建 Release 与 Debug
set TOOLSET=v145 && build.bat              # Visual Studio 生成器下显式指定 MSVC 工具集
cmake --build build --config Release --target family_policy_selftest   # 家庭共享策略离线自检
python tools\diag\verify_patterns.py <目标 DLL> <签名表 TOML>           # 核对签名表的 RVA 与签名
powershell -ExecutionPolicy Bypass -File tools\doc-check.ps1   # 检查文档链接、元数据与旧路径残留
```

`build.bat` 的产物在 `build\Release\` 与 `build\Debug\`，每个配置各含 `OpenSteamTool.dll` 与 `xinput1_4.dll`。Debug 版把运行日志写到 `<Steam>\opensteamtool\`；Release 版不编译日志，只能通过行为表现和弹窗判断。构建、工具集与离线依赖见 [testing.md](testing.md)。

## 代码地图

| 路径 | 职责 |
|---|---|
| `src/dllmain.cpp`、`src/dllmain.h` | 进程入口、运行时路径、初始化线程与退出清理 |
| `src/xinput1_4/` | XInput 代理加载器，宿主为 `steam.exe` 时载入主 DLL |
| `src/Hook/` | Hook 模块：包与许可、网络包、IPC、SteamUI、启动与身份、解密密钥、清单、回调、家庭共享实验 |
| `src/Hook/HookMacros.h`、`src/Hook/HookManager.cpp`、`src/Utils/HookSupport/` | Detours 跳板宏、安装顺序、VEH 软断点 |
| `src/Pipe/` | 握手后的进程识别、Denuvo 授权状态机与保护扫描、可选游戏进程注入 |
| `src/Utils/Config/` | TOML 配置加载与热重载、Lua 解析与目录监听 |
| `src/Utils/SteamMetadata/` | 签名表与 IPC 元数据的获取和缓存、清单请求码、统计接口 |
| `src/Utils/Tickets/` | 所有权票与加密票读写、伪造与采集、在线铸造客户端、旧式 CD key |
| `src/Utils/CloudRedirect/` | 可选云存档重定向宿主 shim |
| `src/OSTPlatform/` | Windows 平台封装：进程、内存、PE、HTTP、注册表凭据、日志、目录监听 |
| `src/Steam/`、`src/proto/` | 结构体与枚举、回调定义、IPC 线格式描述、网络消息 proto |
| `src/cmake/`、`src/CMakeLists.txt` | 依赖获取、代码生成、两个 DLL 目标与自检目标 |
| `tools/` | 崩溃与签名排查脚本、IPC 代码生成器、票据导出工具、P2P 连通性探针 |

## 子系统文档

| 文档 | 负责范围 |
|---|---|
| [架构总览](architecture.md) | 两个 DLL 的启动与加载、组件职责、Hook 框架、配置与 Lua、元数据、线程与持久化 |
| [构建、部署与验证](testing.md) | Debug/Release 构建与部署、日志位置与判据、自检与排查工具、只能实机确认的结论、已知缺陷 |
| [客户端适配](subsystems/client-compat.md) | 按 DLL 哈希加载签名表、Hook 脆弱面、包层校验、DepotLicenseGate、库可见性机制 |
| [许可、库与家庭共享](subsystems/ownership-and-library.md) | 假许可包注入、CheckAppOwnership 判定、增删流程、家庭共享上报与并发实验 |
| [Denuvo 与授权](subsystems/denuvo.md) | 授权窗口、身份模式、所有权票与加密票来源、自动落票、票据缓存与失败码 |
| [清单、密钥与请求码](subsystems/manifests-and-decryption.md) | 解密密钥、访问令牌、清单 GID 覆盖、请求码拦截与投喂约束 |
| [联机会话](subsystems/online.md) | `-onlinefix` 与环境变量会话、大厅一致性、env-less 启动器边界 |

## 改动约定

- 构建、部署、日志、自检与实机验证范围见 [构建、部署与验证](testing.md)。
- `family_policy_selftest` 只覆盖纯判定逻辑，不能证明 Hook 安装、客户端兼容或服务端效果；这些结果必须实机确认。
- 涉及排障的改动要保证 Debug 版能在 `testing.md` 列出的日志路径留下可判断的记录；Release 版不编译日志。
- 通用编程、验证和文档记录纪律见工作区根目录 `PREFERENCES.md`。

## 文档约定

- 一个事实只在所属文档完整说明，其他文档用链接指向，避免多处各自维护。
- 代码入口写文件路径、类型名和函数名，不写行号；版本号、一次性实测数字和排查过程留在提交信息或测试记录里。
- 能从当前源码核对的行为直接陈述；只有历史实测支撑、本轮未复测的结论会明确标注；无法从仓库确认的内容写进各文档的未确认与边界。
