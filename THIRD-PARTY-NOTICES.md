# 第三方组件声明（THIRD-PARTY NOTICES）

ZSteamTool 按 GNU General Public License v3.0 分发，全文见 [`LICENSE`](LICENSE)。以下是代码来源与第三方组件，版权归各自作者，按各自许可证分发。

| 项目 | 上游 | 许可 | 用途 |
|---|---|---|---|
| OpenSteamTool | https://github.com/OpenSteam001/OpenSteamTool @`2a08b0b` | GPL-3.0 | 本仓库的代码起点 |
| BetterSteamTools | https://github.com/madoiscool/BetterSteamTools @`c7b435f` | GPL-3.0 | 同源 fork，主体改动已对齐并入 |
| huanyuejue/OpenSteamTool | https://github.com/huanyuejue/OpenSteamTool @`f09a397` | GPL-3.0 | 切号授权的整票持久化与 eticket 采集 |
| Microsoft Detours | https://github.com/microsoft/Detours | MIT | API hook |
| spdlog | https://github.com/gabime/spdlog | MIT | 日志 |
| toml++ | https://github.com/marzer/tomlplusplus | MIT | 配置文件解析 |
| Lua | https://www.lua.org/ | MIT | Lua 配置执行 |
| Protocol Buffers | https://github.com/protocolbuffers/protobuf | BSD-3-Clause | Steam 报文编解码 |
| CloudRedirect（可选） | https://github.com/hazjy/cloud-redirect | MIT | 云存档重定向；不随仓库分发，仅用户自备 DLL 时加载 |

代码来源三项的 `LICENSE` 与本仓库为同一份 GPL-3.0 文本。第三方库在构建期由 CMake 拉取，不随源码分发。

## 声明

1. 上述组件的版权与商标归各自作者所有，本项目不对其功能与安全性作任何担保。
2. 分发或二次使用本项目时，请一并保留本声明及各组件的许可证条款。
3. 本项目仅供技术学习与研究，请购买并支持正版游戏。
4. 因使用本项目产生的一切后果由使用者自行承担。
