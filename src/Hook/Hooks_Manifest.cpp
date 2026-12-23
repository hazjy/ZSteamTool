#include "Hooks_Manifest.h"
#include "Hooks_Misc.h"
#include "Hooks_NetPacket.h"
#include "Hooks_Package.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "Utils/ManifestDepotRetry.h"
#include <chrono>
#include <condition_variable>
#include <format>
#include <mutex>
#include <thread>
#include <unordered_map>

// ═══════════════════════════════════════════════════════════════════
//  Manifest override hooks:
//    BuildDepotDependency — patches depot entries' gid/size directly
//      in the output vector (replaces the old KV-tree approach).
// ═══════════════════════════════════════════════════════════════════
namespace {

    std::string DepotEntryDebug(const DepotEntry& e) {
        return std::format("DepotId={} AppId={} Gid={} Size={} Dlc={} Lcs={} Carry={} Shared={}",
            e.DepotId, e.AppId, e.ManifestGid, e.ManifestSize, e.DlcAppId,
            (int)e.LcsRequired, (int)e.bNotNewTarget, (int)e.SharedInstall);
    }

    // ── Zero-depot retry ──────────────────────────────────────────────────
    // One entry per AppId until it builds a non-empty depot list, its Lua config goes away, or
    // Lua reloads. A failed final attempt stays as an inactive tombstone so later natural calls
    // do not restart the warning/retry cycle. The worker never holds this mutex while calling
    // Steam: our own retry may re-enter BuildDepotDependency on this thread.
    struct RetryEntry {
        ManifestDepotRetry::Schedule schedule;
        ManifestDepotRetry::Reason reason = ManifestDepotRetry::Reason::AppInfoMissing;
        bool active = false;
        bool gaveUpLogged = false;
    };

    std::mutex g_retryMutex;
    std::condition_variable g_retryCv;
    std::unordered_map<AppId_t, RetryEntry> g_retryEntries;
    bool g_retryStop = false;
    std::thread g_retryThread;

    uint64_t NowMs() {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    bool HasActiveRetry() {
        for (const auto& [appId, entry] : g_retryEntries) {
            (void)appId;
            if (entry.active) return true;
        }
        return false;
    }

    void RetryWorkerMain() {
        std::unique_lock lock(g_retryMutex);
        for (;;) {
            if (g_retryStop) return;
            const uint64_t now = NowMs();
            auto due = g_retryEntries.end();
            uint64_t nextDue = UINT64_MAX;
            for (auto it = g_retryEntries.begin(); it != g_retryEntries.end(); ++it) {
                if (!it->second.active) continue;
                if (it->second.schedule.nextDueMs <= now) { due = it; break; }
                if (it->second.schedule.nextDueMs < nextDue) nextDue = it->second.schedule.nextDueMs;
            }
            if (due == g_retryEntries.end()) {
                if (nextDue == UINT64_MAX) g_retryCv.wait(lock, [] { return g_retryStop || HasActiveRetry(); });
                else g_retryCv.wait_until(lock, std::chrono::steady_clock::now() + std::chrono::milliseconds(nextDue - now));
                continue;
            }

            const AppId_t appId = due->first;
            const unsigned attempt = ManifestDepotRetry::BeginAttempt(due->second.schedule, now);
            if (attempt == 0) { due->second.active = false; continue; }
            const bool finalAttempt = attempt >= ManifestDepotRetry::kMaxAttempts;
            if (finalAttempt) due->second.active = false;
            const auto reason = due->second.reason;
            lock.unlock();

            const bool stillConfigured = LuaConfig::HasDepot(appId, false);
            const bool loggedOut = Hooks_NetPacket::GetLoginState() == Hooks_NetPacket::LoginState::LoggedOut;
            bool triggered = false;
            if (!stillConfigured) {
                LOG_MANIFEST_INFO("Retry: app {} is no longer configured; dropped", appId);
            } else if (loggedOut) {
                LOG_MANIFEST_INFO("Retry: app {} Steam 未登录，跳过重试", appId);
            } else {
                triggered = Hooks_Package::RetryLicenseUpdate();
                LOG_MANIFEST_INFO("Retry: app {} attempt {}/{} triggered license update (ok={}, reason: {})",
                                  appId, attempt, ManifestDepotRetry::kMaxAttempts, triggered,
                                  ManifestDepotRetry::ReasonText(reason));
            }

            lock.lock();
            auto it = g_retryEntries.find(appId);
            if (!stillConfigured || loggedOut) {
                if (it != g_retryEntries.end()) g_retryEntries.erase(it);
            } else if (finalAttempt && it != g_retryEntries.end() && !it->second.gaveUpLogged) {
                it->second.gaveUpLogged = true;
                LOG_MANIFEST_WARN("Retry: giving up on app {} after {} attempt(s); last reason: {}",
                                  appId, attempt, ManifestDepotRetry::ReasonText(reason));
            }
        }
    }

    void StartRetryWorker() {
        {
            std::lock_guard lock(g_retryMutex);
            g_retryStop = false;
            g_retryEntries.clear();
        }
        g_retryThread = std::thread(RetryWorkerMain);
    }

    void StopRetryWorker() {
        {
            std::lock_guard lock(g_retryMutex);
            g_retryStop = true;
            g_retryEntries.clear();
        }
        g_retryCv.notify_all();
        if (g_retryThread.joinable()) g_retryThread.join();
    }

    // Returns true when this call created the tracking entry (the caller emits the one WARN).
    bool TrackDepotFailure(AppId_t appId, ManifestDepotRetry::Reason reason) {
        const bool active = reason != ManifestDepotRetry::Reason::NotLoggedIn;
        bool first = false;
        {
            std::lock_guard lock(g_retryMutex);
            auto [it, inserted] = g_retryEntries.try_emplace(appId);
            if (inserted) {
                first = true;
                it->second.reason = reason;
                it->second.active = active;
                it->second.gaveUpLogged = false;
                if (active) it->second.schedule = ManifestDepotRetry::Start(NowMs());
            }
        }
        if (first && active) {
            LOG_MANIFEST_INFO("Retry: app {} scheduled in {} ms (reason: {})",
                              appId, ManifestDepotRetry::kDelaysMs[0], ManifestDepotRetry::ReasonText(reason));
            g_retryCv.notify_one();
        }
        return first;
    }

    void NoteDepotBuildSucceeded(AppId_t appId) {
        bool recovered = false;
        unsigned fired = 0;
        {
            std::lock_guard lock(g_retryMutex);
            auto it = g_retryEntries.find(appId);
            if (it != g_retryEntries.end()) {
                recovered = true;
                fired = it->second.schedule.fired;
                g_retryEntries.erase(it);
            }
        }
        if (recovered) {
            LOG_MANIFEST_INFO("Retry: app {} built a non-empty depot list after {} retry attempt(s)", appId, fired);
            g_retryCv.notify_all();
        }
    }

    HOOK_FUNC(BuildDepotDependency, bool, void* pUserAppMgr, AppId_t AppId,
              void* pUserConfig, CUtlVector<DepotEntry>* pDepotInfo,
              CUtlVector<DepotEntry>* pSharedDepotInfo, void* pSteamApp,
              uint32* pBuildId, bool* pbBetaFallback)
    {
        bool result = oBuildDepotDependency(pUserAppMgr, AppId, pUserConfig,
            pDepotInfo, pSharedDepotInfo, pSteamApp, pBuildId, pbBetaFallback);

        LOG_MANIFEST_TRACE("BuildDepotDependency: AppId={} pUserConfig=0x{:X} result={} pSteamApp=0x{:X} pBuildId={} pbBetaFallback={}",
            AppId, (uintptr_t)pUserConfig, result, (uintptr_t)pSteamApp,
            pBuildId ? *pBuildId : 0, pbBetaFallback ? *pbBetaFallback : false);
        if (pDepotInfo) {
            LOG_MANIFEST_TRACE("pDepotInfo->nCount={}", pDepotInfo->m_Size);
            for (uint32 i = 0; i < pDepotInfo->m_Size; ++i) {
                LOG_MANIFEST_TRACE("  [{}] {}", i, DepotEntryDebug(pDepotInfo->m_Memory.m_pMemory[i]));
            }
        }
        if (pSharedDepotInfo) {
            LOG_MANIFEST_TRACE("pSharedDepotInfo->nCount={}", pSharedDepotInfo->m_Size);
            for (uint32 i = 0; i < pSharedDepotInfo->m_Size; ++i) {
                LOG_MANIFEST_TRACE("  shared[{}] {}", i, DepotEntryDebug(pSharedDepotInfo->m_Memory.m_pMemory[i]));
            }
        }

        if (!result) return result;

        // Steam 在 appinfo 被 PICS 刷新的窗口内会短时对某个 app 返回 0 个 depot
        // （旧集合先被丢掉、新集合还没落地）。调用方会把这份空列表当结果存成
        // depot 配置，更新任务随后读到 "0 active: 0 target"、什么都没下却把 app
        // 标成 Fully Installed —— 即"入库后秒完成 / 0 mounted depots"的根因。
        // 对 lua 里声明过 depot 的 app 直接让调用失败，Steam 会保留原有配置。
        // 单靠下一轮自然重建不够：新入库且无旧配置的 app 会一直空着，因此这里登记
        // 退避重试，由 RetryWorkerMain 主动再推许可更新。
        //
        // 只判 pDepotInfo：pSharedDepotInfo 装的是别的 app 的 depot
        // （sharedinstall / depotfromapp 重定向），拿它判会把空集合放过去。
        if (AppId != 0 &&
            (!pDepotInfo || pDepotInfo->m_Size == 0) &&
            LuaConfig::HasDepot(AppId, false))
        {
            const bool loggedOut = Hooks_NetPacket::GetLoginState() == Hooks_NetPacket::LoginState::LoggedOut;
            const bool appInfoPresent = Hooks_Misc::IsAppInfoId(AppId);
            const auto reason = ManifestDepotRetry::Classify(loggedOut, appInfoPresent);
            if (TrackDepotFailure(AppId, reason)) {
                LOG_MANIFEST_WARN("BuildDepotDependency: app {} returned 0 depots ({}); failing the call so Steam "
                                  "keeps its existing depot config instead of storing an empty one",
                                  AppId, ManifestDepotRetry::ReasonText(reason));
            } else {
                LOG_MANIFEST_DEBUG("BuildDepotDependency: app {} still has 0 depots; retry already tracked", AppId);
            }
            return false;
        }

        if (AppId != 0 && pDepotInfo && pDepotInfo->m_Size > 0)
            NoteDepotBuildSucceeded(AppId);

        const auto& overrides = LuaConfig::GetManifestOverrides();
        if (overrides.empty()) return result;

        if (pDepotInfo && pDepotInfo->m_Size) {
            for (uint32 i = 0; i < pDepotInfo->m_Size; ++i) {
                DepotEntry& e = pDepotInfo->m_Memory.m_pMemory[i];
                auto it = overrides.find(e.DepotId);
                if (it != overrides.end()) {
                    // if size=0 in the override, keep the original size(affects download display but not the actual download)
                    uint64_t newSize = it->second.size ? it->second.size : e.ManifestSize;
                    LOG_MANIFEST_INFO("BuildDepotDependency: patching depot {} gid={}->{} size={}->{}",
                        e.DepotId, e.ManifestGid, it->second.gid,
                        e.ManifestSize, newSize);
                    e.ManifestGid  = it->second.gid;
                    e.ManifestSize = newSize;
                }
            }
        }
        return result;
    }

} // anonymous namespace

namespace Hooks_Manifest {

    void Install() {
        HOOK_BEGIN();
        INSTALL_HOOK_C(BuildDepotDependency);
        HOOK_END();
        StartRetryWorker();
    }

    void Uninstall() {
        StopRetryWorker();
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(BuildDepotDependency);
        UNHOOK_END();
    }

    void Detach() {
        if (g_retryThread.joinable()) g_retryThread.detach();
    }

    void OnLuaReloaded() {
        size_t dropped = 0;
        {
            std::lock_guard lock(g_retryMutex);
            dropped = g_retryEntries.size();
            g_retryEntries.clear();
        }
        if (dropped > 0) {
            LOG_MANIFEST_INFO("Retry: Lua reload cleared {} pending retry entr{}", dropped, dropped == 1 ? "y" : "ies");
            g_retryCv.notify_all();
        }
    }
}
