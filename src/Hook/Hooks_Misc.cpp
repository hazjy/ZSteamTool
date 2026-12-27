#include "Hooks_Misc.h"
#include "Hooks_SteamUI.h"
#include "HookMacros.h"
#include "Utils/HookSupport/VehCommon.h"
#include "dllmain.h"
#include "OSTPlatform/include/Process.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <mutex>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <windows.h>

namespace {
    // ── Resolve-only functions ─────────────────────────────────────
    RESOLVE_FUNC(CUtlBufferEnsureCapacity, void*, CUtlBuffer* pCUtlBuffer, uint32 newCapacity);

    // ── VEH-captured functions (one-shot int3) ───────────────────────────────
    // On int3 hit, ctx->Rcx is stored to the named output variable.
    // 注：GetAppIDForCurrentPipe 已从"捕获"改为"真 hook"（见下方 hkGetAppIDForCurrentPipe），
    // 因为它需要在客户端内部被改值 —— engine 指针改由 hook 自己顺手捕获。
    void* g_steamEngine = nullptr;
    RESOLVE_FUNC(GetAppDataFromAppInfo, int64, void* pCache, AppId_t appId,
                 const char* key, uint8* out, int32 outSize);
    std::atomic<void*> g_pCAppInfoCache{nullptr};
    std::mutex g_appInfoKindMutex;
    // 只有 8904 unknown_appids 是 depot-only 的确定证据；CAppData 非空 hash 对两者都有。
    std::unordered_set<AppId_t> g_picsDepotOnlyIds;
    // 每个已配置 ID 首次读到非空 appinfo 数据时叫醒 SteamUI 重排一次。
    std::unordered_set<AppId_t> g_appInfoDataSeen;

    // 最近一次 SpawnProcess 记下的游戏 appid。启动游戏这件事只发生一次，那一刻拿到的
    // 值一定是对的；之后靠 GetAppIDForCurrentPipe 现查，带壳的 D 加密游戏在验票阶段
    // 管道还没建好会返回 0，调用方据此跳过处理就再也补不上了（无窗口卡住的成因）。
    std::atomic<AppId_t> g_launchedAppId{0};

    // ── Route A 实验（2026-10-16）：客户端侧 appid 洗白 ───────────────────────
    // 背景（实测）：`k_EMsgClientMMSCreateLobby` 的 `#1` **由 steamclient 按"这个进程
    // 属于哪个应用"填入**，既不看游戏在库内/库外，也不看游戏进程的 SteamAppId 环境变量
    // —— 于是入库游戏永远带着真 appid 去建厅，被 Valve 判 `AccessDenied`。
    // 这里把客户端内部取 appid 的那一处改成返回"会话 appid"，使报文与会话一致；
    // 仅当该 appid 是本机 lua 配过的游戏（`HasDepot`）且与游戏进程环境变量给的会话
    // 身份不同时才生效，把影响面压到最小。
    AppId_t g_EnvSessionAppId = 0;   // 游戏进程环境变量指定的会话身份（OnlineHost 会设成 480）
    AppId_t g_EnvSessionRealAppId = 0;   // 客户端视角里"会话那条 pipe"的真 appid（0 = 还没锁定）
    PID_t   g_EnvSessionPid   = 0;   // 该会话所属的游戏进程（退出即清，见看门狗）
    uint64  g_EnvSessionCreation = 0;
    // 会话期内 GetAppIDForCurrentPipe 的调用计数：只为观测留痕（每会话前 N 次打印 real 值）
    std::atomic<int> g_EnvSessionSeenCalls{0};
    std::atomic<bool> g_EnvSessionWatcherStop{false};

    // 清掉环境变量会话（进程退出时调用）。
    void ResetEnvSession(const char* reason) {
        if (g_EnvSessionAppId == 0) return;
        LOG_MISC_INFO("env session cleared ({}): pid={}, session appid {} -> 0",
                      reason, g_EnvSessionPid, g_EnvSessionAppId);
        g_EnvSessionAppId = 0;
        g_EnvSessionRealAppId = 0;
        g_EnvSessionPid = 0;
        g_EnvSessionCreation = 0;
    }

    // 与 StartOnlineFixGameWatcher 同一套路：拿"进程还活着时"的句柄等待退出信号 ——
    // 不能靠"pid 还在不在"判断（已终止未回收的进程照样应答），句柄还能免疫 pid 复用。
    void StartEnvSessionWatcher(PID_t pid) {
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!process) {
            LOG_MISC_WARN("env session: OpenProcess(SYNCHRONIZE) failed for pid={} (error={}); "
                          "state will only be dropped on the next env-session launch",
                          pid, GetLastError());
            return;
        }
        std::thread([pid, process] {
            for (;;) {
                const DWORD wait = WaitForSingleObject(process, 1000);
                if (wait == WAIT_OBJECT_0) {
                    if (g_EnvSessionPid == pid) ResetEnvSession("game process exited");
                    break;
                }
                if (wait != WAIT_TIMEOUT) break;
                if (g_EnvSessionWatcherStop || g_EnvSessionPid != pid) break;
            }
            CloseHandle(process);
        }).detach();
    }

    // Assumes one game at a time.  Set by SpawnProcess VEH when -onlinefix
    // is detected; cleared when a non-onlinefix game launches, or when the
    // session's game process exits (see TrackOnlineFixGameProcess /
    // StartOnlineFixGameWatcher).
    AppId_t   g_OnlineFixRealAppId;
    // Session identity for the -onlinefix launch (Spacewar by default).
    // Overridable with "-onlinefix=<appid>" / "-onlinefix <appid>" on the
    // command line; every 480-flavoured rewrite uses this value instead.
    AppId_t   g_SessionAppId = kOnlineFixAppId;
    // True once the game starts SteamNetworkingSockets P2P (see GetAppID handler).
    bool      g_NetworkingSocketsActive;
    // Set by -realappid on the same command line. Suppresses the P2P appid flip
    // for this launch only — see ShouldReportOnlineFixAppId.
    bool      g_SuppressAppIdFlip;
    // The -onlinefix session's game process (bound on its pipe handshake).
    // The state above only ever describes THAT process, so it must be dropped
    // once that process is gone — otherwise a later launch that bypasses
    // Steam's spawn path (e.g. the GUI's OnlineHost launcher) inherits a stale
    // "onlinefix active" state: friend persona entries, LobbyInvite gameIDs and
    // the P2P flip gate all keep getting rewritten for a game that is not in an
    // onlinefix session at all.
    PID_t     g_OnlineFixGamePid;
    std::atomic<bool> g_OnlineFixWatcherStop{false};
    std::unordered_map<AppId_t, std::string> g_GameNameCache;

    // Drop everything that describes the -onlinefix session.
    void ResetOnlineFixSession(const char* reason) {
        if (!g_OnlineFixRealAppId) return;
        LOG_MISC_INFO("OnlineFix session cleared ({}): game pid={}, real appid {} -> 0",
                      reason, g_OnlineFixGamePid, g_OnlineFixRealAppId);
        g_OnlineFixRealAppId = 0;
        g_NetworkingSocketsActive = false;
        g_SuppressAppIdFlip = false;
        g_SessionAppId = kOnlineFixAppId;
        g_OnlineFixGamePid = 0;
    }

    // Wait on a handle taken WHILE the game was alive. A "does this pid exist"
    // probe cannot be used here: a terminated-but-not-yet-reaped process still
    // answers OpenProcess/GetProcessTimes (Steam itself keeps a handle on its
    // tracked game processes), so such a probe never sees the death. A handle
    // signals on exit and is immune to pid reuse.
    void StartOnlineFixGameWatcher(PID_t pid) {
        HANDLE process = OpenProcess(SYNCHRONIZE, FALSE, pid);
        if (!process) {
            LOG_MISC_WARN("OnlineFix: OpenProcess(SYNCHRONIZE) failed for game pid={} (error={}); "
                          "session state will only be dropped on the next non-onlinefix launch",
                          pid, GetLastError());
            return;
        }

        std::thread([pid, process] {
            for (;;) {
                const DWORD wait = WaitForSingleObject(process, 1000);
                if (wait == WAIT_OBJECT_0) {
                    if (g_OnlineFixGamePid == pid) ResetOnlineFixSession("game process exited");
                    break;
                }
                // Anything but a timeout (WAIT_FAILED/WAIT_ABANDONED) means we can
                // no longer trust the handle; bail out and leave the state alone.
                if (wait != WAIT_TIMEOUT) break;
                // Superseded by a newer session, or the DLL is going away.
                if (g_OnlineFixWatcherStop || g_OnlineFixGamePid != pid) break;
            }
            CloseHandle(process);
        }).detach();
    }


    // ── SpawnProcess interception ────────────────────────────────────────────
    // CUser_SpawnProcess(pCUser, pExePath, pCommandLine, pWorkingDir,
    //                    pGameID, ...)
    // arg1=pCUser, arg2=pExePath, arg3=pCommandLine, arg4=pWorkingDir
    // arg5=pGameID (CGameID*; low 24 bits = AppId)
    //
    // Session AppId selection from the command line:
    //   "-onlinefix"             -> default kOnlineFixAppId (Spacewar 480)
    //   "-onlinefix=<appid>"     -> explicit (recommended, unambiguous)
    //   "-onlinefix <appid>"     -> following plain number also accepted
    // Anything else (e.g. "-onlinefixappid" style flags) falls back to default.
    static AppId_t ParseSessionAppId(const char* cmdLine) {
        const char* p = strstr(cmdLine, "-onlinefix");
        if (!p) return kOnlineFixAppId;
        p += 10; // strlen("-onlinefix")
        if (*p == '=') {
            ++p;
        } else if (*p == ' ' || *p == '\t') {
            while (*p == ' ' || *p == '\t') ++p;
        } else {
            return kOnlineFixAppId; // "-onlinefix..." (other flags, end, etc.)
        }
        if (!(*p >= '0' && *p <= '9')) return kOnlineFixAppId;
        unsigned long long v = 0;
        while (*p >= '0' && *p <= '9') {
            v = v * 10 + static_cast<unsigned long long>(*p - '0');
            if (v > UINT32_MAX) return kOnlineFixAppId;
            ++p;
        }
        return v == 0 ? kOnlineFixAppId : static_cast<AppId_t>(v);
    }

    // 判断这次 spawn 是否属于 Steam 的伴生进程（覆盖层、崩溃上报、运行库安装）。
    // 它们同样走 CUser::SpawnProcess、同样不带 -onlinefix，此前会把会话状态一并清掉，
    // 导致联机中途失效且不留任何日志。
    static bool ContainsIgnoreCase(const char* text, std::string_view needle) {
        if (!text || needle.empty()) return false;
        const std::string_view hay(text);
        const auto it = std::search(hay.begin(), hay.end(), needle.begin(), needle.end(),
            [](char a, char b) {
                return std::tolower(static_cast<unsigned char>(a)) ==
                       std::tolower(static_cast<unsigned char>(b));
            });
        return it != hay.end();
    }

    static bool IsCompanionSpawn(AppId_t appId, const char* exePath, const char* cmdLine) {
        constexpr AppId_t kSteamworksCommonRedistAppId = 228980;
        if (appId == 0 || appId == kSteamworksCommonRedistAppId || appId == kOnlineFixAppId)
            return true;
        return ContainsIgnoreCase(exePath, "GameOverlayUI.exe") ||
               ContainsIgnoreCase(cmdLine,  "GameOverlayUI.exe") ||
               ContainsIgnoreCase(exePath, "steamerrorreporter") ||
               ContainsIgnoreCase(cmdLine,  "steamerrorreporter");
    }

    static void OnSpawnProcessHit(OSTPlatform::Trap::Context& ctx, const VehCommon::Int3Site& /*site*/) {
        CGameID* pGameID = VehCommon::GetArg<CGameID*>(ctx, 5);
        if (!pGameID) return;   // 参数缺失时放手，不做任何状态改写
        AppId_t appId = static_cast<AppId_t>(pGameID->AppID(true));
        const char* cmdLine = VehCommon::GetArg<const char*>(ctx, 3);
        const char* exePath = VehCommon::GetArg<const char*>(ctx, 2);

        // 每次启动都记下 appid，供 ResolveAppId 在管道查不到时兜底。
        if (appId != 0 && appId != k_uAppIdInvalid)
            g_launchedAppId.store(appId, std::memory_order_relaxed);

        if (cmdLine && strstr(cmdLine, "-onlinefix"))
        {
            g_OnlineFixRealAppId = appId;
            g_NetworkingSocketsActive = false;
            // Opt out of the P2P appid flip for this game. Launch options are
            // already per-game in Steam, so this needs no appid list of its own.
            g_SuppressAppIdFlip = strstr(cmdLine, "-realappid") != nullptr;
            g_SessionAppId = ParseSessionAppId(cmdLine);
            // New session: the game process is bound on its first pipe handshake.
            g_OnlineFixGamePid = 0;
            pGameID->SetAppID(g_SessionAppId);
            LOG_MISC_INFO("SpawnProcess: appid {} -> {} (session), realappid={}, cmd=\"{}\"",
                          appId, g_SessionAppId, g_SuppressAppIdFlip, cmdLine);
        } else if (!IsCompanionSpawn(appId, exePath, cmdLine)) {
            g_OnlineFixRealAppId = 0;
            g_SuppressAppIdFlip = false;
            g_SessionAppId = kOnlineFixAppId;
            g_OnlineFixGamePid = 0;
        } else {
            LOG_MISC_DEBUG("SpawnProcess: companion spawn (appid {}, exe '{}') — session state kept",
                           appId, exePath ? exePath : "?");
        }
    }

    // ── SteamController_OptedInMask ──────────────────────────────────────────
    // Called by CUser_BuildSpawnEnvBlock with pGameID's appid to
    // compute EnableConfiguratorSupport and the SDL_* env vars.
    // With 480 the spawned game inherits Spacewar's Steam Input
    // opt-in and gameoverlayrenderer hijacks the XInput stream.
    HOOK_FUNC(OptedInMask, int64,void* pThis, AppId_t appId)
    {
        if (appId == Hooks_Misc::SessionAppId() && g_OnlineFixRealAppId) {
            LOG_MISC_INFO("OptedInMask: appid {} -> {}",appId, g_OnlineFixRealAppId);
            appId = g_OnlineFixRealAppId;
        }
        return oOptedInMask(pThis, appId);
    }

    // ── Route A 实验：客户端内部 appid 洗白 ──────────────────────────────────
    // 客户端各处靠它判断"当前 pipe 属于哪个 appid"（MMS 建厅这类由客户端填 appid 的
    // 报文都走这里）。在"环境变量会话"模式下把真 appid 换成会话 appid，让报文与会话
    // 一致 —— 若成立，Valve 会按 Spacewar 服务我们。
    //
    // 只洗"客户端内部调用"（即本 hook）；内核自己的逻辑走 GetAppIDForCurrentPipeWrap()
    // 取原始值，免得把内核自己的 app 追踪也一起改掉。
    HOOK_FUNC(GetAppIDForCurrentPipe, AppId_t, void* pEngine) {
        if (pEngine) g_steamEngine = pEngine;
        const AppId_t real = oGetAppIDForCurrentPipe ? oGetAppIDForCurrentPipe(pEngine) : 0;

        // 观测：会话期内把前若干次调用原样记下来（real 是多少一目了然）——
        // 用来分辨"客户端自己就给的会话身份"与"靠我们洗白"，这两者从下游报文上看不出来。
        if (g_EnvSessionAppId != 0 && g_EnvSessionSeenCalls.fetch_add(1) < 12)
            LOG_MISC_INFO("env session probe: real={} session={} locked={}",
                          real, g_EnvSessionAppId, g_EnvSessionRealAppId);

        // 洗白条件（四条同时成立）：
        //   ① 有环境变量会话；② 客户端算出的 appid 与会话身份不同；
        //   ③ 该 appid 在本机 lua 里配过（避免误伤本项目没管的游戏）；
        //   ④ **就是会话那条 pipe** —— 以 g_EnvSessionRealAppId 为准。
        if (g_EnvSessionAppId != 0 && real != 0 && real != g_EnvSessionAppId
            && LuaConfig::HasDepot(real, false)) {

            // 真值在握手那一刻量不到（引擎指针还没就绪、或"当前 pipe"语义不适用），
            // 于是改为**第一次判定时锁定**：此刻在飞的正是刚握手的那个游戏进程。
            // 锁定之后，别的游戏的 pipe（appid 不同）就不再被波及。
            if (g_EnvSessionRealAppId == 0) {
                g_EnvSessionRealAppId = real;
                LOG_MISC_INFO("env session: 锁定会话 pipe 的真 appid = {}（首次判定时学习）", real);
            }

            if (real == g_EnvSessionRealAppId) {
                static std::atomic<int> logged{0};
                if (logged.fetch_add(1) < 8)
                    LOG_MISC_INFO("GetAppIDForCurrentPipe: {} -> {} (env session)", real, g_EnvSessionAppId);
                return g_EnvSessionAppId;
            }
        }
        return real;
    }

    // ── CUser_BuildSpawnEnvBlock ─────────────────────────────────────────────
    // pOverlayCGameID drives SteamOverlayGameId, which the in-game overlay
    // reads. Upstream/BST restores it to the real appid for screenshot tags /
    // community URLs -- but that BREAKS ActivateGameOverlayInviteDialog: the
    // overlay binds its invite dialog to (overlay identity == lobby appid),
    // and with identities mismatched against the 480-space lobby it degrades
    // to a plain friends list, so lobby invites never happen (PEAK 实测).
    // Keep overlay identity at 480; controller identity (OptedInMask above)
    // is still restored to the real appid.  [本地合并：取本地实测方向]
    HOOK_FUNC(BuildSpawnEnvBlock, int64,
              void* pThis, CGameID* pCGameID, void* a3, void* env,
              CGameID* pOverlayCGameID, void* a6, int a7,
              void* a8, void* a9, unsigned int a10, char a11)
    {
        if (g_OnlineFixRealAppId) {
            LOG_MISC_INFO("BuildSpawnEnvBlock: keeping OverlayCGameID at {} for -onlinefix invite dialog",
                          Hooks_Misc::SessionAppId());
        }
        return oBuildSpawnEnvBlock(pThis, pCGameID, a3, env,
                                    pOverlayCGameID, a6, a7,
                                    a8, a9, a10, a11);
    }

    // CAppInfoCache::GetOrAddAppData
    // 不再改 bSkipFlag：对真实但尚未解析的 App 也打标会压掉 Steam 自己的
    // appinfo 工作。这里只捕获缓存指针，并把已解析的 Lua App 报给 SteamUI。
    HOOK_FUNC(GetOrAddAppData,CAppData*,void* pCache, AppId_t appId,bool bCreate)
    {
        void* expected = nullptr;
        if (pCache && g_pCAppInfoCache.compare_exchange_strong(
                expected, pCache, std::memory_order_release, std::memory_order_relaxed))
            LOG_MISC_INFO("GetOrAddAppData: captured CAppInfoCache {}", pCache);

        CAppData* pData = oGetOrAddAppData(pCache, appId, bCreate);
        if (pData && LuaConfig::HasDepot(appId, false) && !pData->HasEmptyAppInfoSha())
        {
            bool firstObservation = false;
            {
                std::lock_guard<std::mutex> lock(g_appInfoKindMutex);
                firstObservation = g_appInfoDataSeen.insert(appId).second;
            }
            if (firstObservation)
            {
                LOG_MISC_INFO("GetOrAddAppData: appinfo data observed for configured id={}", appId);
                Hooks_SteamUI::QueueAdditions({appId});
            }
        }
        return pData;
    }
}

namespace Hooks_Misc {
    void Install() {
        RESOLVE_C(CUtlBufferEnsureCapacity);
        RESOLVE_C(GetAppDataFromAppInfo);
        g_pCAppInfoCache.store(nullptr, std::memory_order_release);
        {
            std::lock_guard<std::mutex> lock(g_appInfoKindMutex);
            g_picsDepotOnlyIds.clear();
            g_appInfoDataSeen.clear();
        }

        g_launchedAppId.store(0, std::memory_order_relaxed);

        ARM_INT3_C(SpawnProcess, true, &OnSpawnProcessHit, nullptr);

        HOOK_BEGIN();
        INSTALL_HOOK_C(BuildSpawnEnvBlock);
        INSTALL_HOOK_C(OptedInMask);
        INSTALL_HOOK_C(GetAppIDForCurrentPipe);
        INSTALL_HOOK_C(GetOrAddAppData);
        HOOK_END();
    }

    void Uninstall() {
        g_OnlineFixWatcherStop = true;
        g_pCAppInfoCache.store(nullptr, std::memory_order_release);
        // 热重载后要重新记录，避免沿用上一轮启动的 appid。
        g_launchedAppId.store(0, std::memory_order_relaxed);
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(BuildSpawnEnvBlock);
        UNINSTALL_HOOK(OptedInMask);
        UNINSTALL_HOOK(GetAppIDForCurrentPipe);
        UNINSTALL_HOOK(GetOrAddAppData);
        UNHOOK_END();
    }

    // 登记"环境变量会话"：游戏进程的 SteamAppId 环境变量给出了会话身份（OnlineHost 式
    // 启动会带上），而客户端内部仍会把这个进程算成真 appid —— 洗白需要知道会话身份，
    // 由 PipeManager 在握手时喂进来。
    void EngageEnvSession(PID_t pid, uint64 creationTime, AppId_t envAppId, AppId_t clientAppId) {
        if (!Config::GetOnlinefixEnvSession()) return;      // [onlinefix] env_session=false → 不启用
        if (envAppId == 0 || envAppId == k_uAppIdInvalid) return;
        if (pid == 0) return;
        // 幂等：同一个进程的同一次会话不重复登记。
        if (g_EnvSessionPid == pid && g_EnvSessionCreation == creationTime
            && g_EnvSessionAppId == envAppId && g_EnvSessionRealAppId == clientAppId) return;

        // 换了进程 = 新会话：把旧的换掉（旧看门狗会自行退出）。
        if (g_EnvSessionAppId != 0 && g_EnvSessionPid != pid)
            LOG_MISC_INFO("env session: re-armed for pid={} (was pid={})", pid, g_EnvSessionPid);

        g_EnvSessionPid = pid;
        g_EnvSessionCreation = creationTime;
        g_EnvSessionAppId = envAppId;
        g_EnvSessionRealAppId = clientAppId;
        g_EnvSessionSeenCalls = 0;      // 观测计数按会话复位
        StartEnvSessionWatcher(pid);

        if (clientAppId == 0)
            LOG_MISC_INFO("env session armed: session appid = {} (pid={})；握手期间未能测得会话 pipe 的真 appid，"
                          "将在首次判定时锁定（日志中会出现一行『锁定会话 pipe 的真 appid』）",
                          envAppId, pid);
        else
            LOG_MISC_INFO("env session armed: session appid = {} (pid={})，会话 pipe 的真 appid = {}",
                          envAppId, pid, clientAppId);
    }

    AppId_t GetAppIDForCurrentPipeWrap() {
        // 启动瞬间（hook 还没拿到 engine 指针）会走到这里；这是正常时序，不必告警。
        if (!oGetAppIDForCurrentPipe || !g_steamEngine) {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: engine not captured yet — returning 0");
            return 0;
        }
        const AppId_t appid = oGetAppIDForCurrentPipe(g_steamEngine);   // 原始值（不洗白）
        if (!appid) {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: AppId=0(Not GamePipe)");
        } else {
            LOG_MISC_TRACE("GetAppIDForCurrentPipeWrap: AppId={}", appid);
        }
        return appid;
    }

    
    AppId_t ResolveAppId() {
        if (g_OnlineFixRealAppId) return g_OnlineFixRealAppId;

        const AppId_t piped = GetAppIDForCurrentPipeWrap();
        if (piped != 0) return piped;

        // 管道查不到时退回启动时记下的 appid。带壳的 D 加密游戏在验票阶段可能还没
        // 建立起可用的管道映射，现查拿到 0，调用方（IPC/网络层那些 HasDepot 判断）
        // 就会跳过全部处理，票据请求也接不住 → 有进程没窗口。
        return g_launchedAppId.load(std::memory_order_relaxed);
    }

    bool IsOnlineFixActive() {
        return g_OnlineFixRealAppId != 0;
    }

    bool EnvSessionActive() {
        return g_EnvSessionAppId != 0;
    }

    void TrackOnlineFixGameProcess(PID_t pid) {
        // Only the first game process after a -onlinefix launch owns the
        // session; later handshakes belong to children/helpers of that game.
        if (!g_OnlineFixRealAppId || pid == 0 || g_OnlineFixGamePid != 0) return;

        g_OnlineFixGamePid = pid;
        LOG_MISC_INFO("OnlineFix session bound to game pid={} (real appid {})",
                      pid, g_OnlineFixRealAppId);
        StartOnlineFixGameWatcher(pid);
    }

    AppId_t SessionAppId() {
        return g_SessionAppId;
    }

    void NotifyNetworkingSocketsUsed() {
        if (g_OnlineFixRealAppId && !g_NetworkingSocketsActive) {
            g_NetworkingSocketsActive = true;
            LOG_MISC_INFO("NetworkingSockets active: GetAppID now reports {} for cert match",
                          g_SessionAppId);
        }
    }

    bool ShouldReportOnlineFixAppId() {
        // The flip exists so a P2P socket's appid matches the 480 session cert,
        // which some titles need (#146). It is blunt though: from the moment it
        // trips, every GetAppID answer is the fake appid for the rest of the
        // process's life. Games that ask Steam for their own appid during later
        // startup then get 480 and misbehave — Bodycam (2406770) black-screens
        // straight after login this way.
        //
        // Both behaviours are needed by different games, and the call itself
        // gives no way to tell them apart, so -realappid opts out per launch.
        if (g_SuppressAppIdFlip) return false;
        return g_OnlineFixRealAppId != 0 && g_NetworkingSocketsActive;
    }

    bool IsAppIdFlipSuppressed() {
        return g_SuppressAppIdFlip;
    }

    bool EnsureBufferCapacity(CUtlBuffer* pWrite, uint32 newCapacity,bool updatePut)
    {
        if (oCUtlBufferEnsureCapacity) {
            LOG_MISC_DEBUG("Before ensuring CUtlBuffer capacity: {}", pWrite->DebugString());
            oCUtlBufferEnsureCapacity(pWrite, newCapacity);
            LOG_MISC_DEBUG("After ensuring CUtlBuffer capacity: {}", pWrite->DebugString());
            if(updatePut) pWrite->m_Put = newCapacity;
            return true;
        }
        LOG_MISC_WARN("EnsureBufferCapacity: oCUtlBufferEnsureCapacity not resolved");
        return false;
    }

    // ── Game name ────────────────────────────────────────────────
    std::string GetGameNameByAppID(AppId_t appId)
    {
        auto it = g_GameNameCache.find(appId);
        if (it != g_GameNameCache.end()) return it->second;

        std::string name;

        void* pAppInfoCache = g_pCAppInfoCache.load(std::memory_order_acquire);
        if (pAppInfoCache && oGetAppDataFromAppInfo) {
            char buf[256] = {};
            // "common/name" triggers auto-localization: the function detects
            // prefix "common" (keyType=2) + key "name", then tries
            // "name_localized/<current_lang>" before falling back to "name".
            // Returns strlen+1 on success, -1 on failure.
            int64 len = oGetAppDataFromAppInfo(pAppInfoCache, appId, "common/name",
                reinterpret_cast<uint8*>(buf), sizeof(buf));
            if (len > 1) {
                // 返回的是 strlen+1；名字可能比 buf 长，夹紧后再 assign，
                // 否则会按长度读到栈缓冲之外（得到越界读与垃圾名字）。
                const size_t maxLen = sizeof(buf) - 1;
                const size_t nameLen = std::min<size_t>(static_cast<size_t>(len - 1), maxLen);
                name.assign(buf, nameLen);
            }
        }

        LOG_MISC_DEBUG("GetGameNameByAppID({}): {}", appId, name);
        g_GameNameCache[appId] = name;
        return name;
    }

    bool IsAppInfoId(AppId_t appId)
    {
        if (appId == 0) return false;
        {
            std::lock_guard<std::mutex> lock(g_appInfoKindMutex);
            if (g_picsDepotOnlyIds.count(appId)) return false;
        }
        void* pAppInfoCache = g_pCAppInfoCache.load(std::memory_order_acquire);
        if (!pAppInfoCache || !oGetAppDataFromAppInfo) return false;

        // 非空 CAppData hash 不能区分 App 与 depot；common/name 才是 App 判据。
        // 名称存在不代表 appinfo 已刷新到最新：热重载时仅用它决定能否先标一次变更，
        // GetOrAddAppData 读到新数据后还会再排一次队。
        char name[256] = {};
        const int64 len = oGetAppDataFromAppInfo(pAppInfoCache, appId, "common/name",
            reinterpret_cast<uint8*>(name), static_cast<int32>(sizeof(name)));
        return len > 1;
    }

    bool IsDepotOnlyId(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_appInfoKindMutex);
        return g_picsDepotOnlyIds.count(appId) != 0;
    }

    bool MarkPicsDepotOnly(AppId_t appId)
    {
        if (!appId) return false;
        std::lock_guard<std::mutex> lock(g_appInfoKindMutex);
        if (!g_picsDepotOnlyIds.insert(appId).second) return false;
        LOG_MISC_DEBUG("Appinfo classification: id={} kind=depot-only (PICS unknown_appids)", appId);
        return true;
    }

}
