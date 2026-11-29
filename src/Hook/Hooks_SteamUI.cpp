#include "Hooks_SteamUI.h"
#include "Hooks_Package.h"
#include "HookManager.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "steam_messages.pb.h"
#include "Utils/HookSupport/VehCommon.h"
#include <algorithm>
#include <chrono>
#include <mutex>
#include <unordered_map>
#include <unordered_set>
#include <vector>

namespace
{
    RESOLVE_FUNC(RepeatedFieldUint32_Add, void, void* field, const uint32* value);

    CAPTURE_THIS_FUNC(GetAppByID, CSteamApp*, g_pController,void* pThis, AppId_t appId, bool bCreate);
    CAPTURE_THIS_FUNC(MarkAppChange,void*,g_pAppChangeSource,void* pThis,AppId_t appId, EAppChangeFlags changeFlags);

    // 让一个 CSteamApp 看起来"已拥有"。库里的可见性由 OwnershipFlags 决定：
    // 移除路径就是靠清掉它把 app 从库中摘除的，所以新增路径必须反过来把它补上，
    // 否则未安装的 app（没有 acf 当锚点）永远不会出现在库里。
    constexpr uint32 kActiveLicenseMask =
        k_EAppOwnershipFlags_OwnsLicense |
        k_EAppOwnershipFlags_FreeLicense |
        k_EAppOwnershipFlags_SharedLicense;

    inline void ApplyFakeOwnership(CSteamApp* pApp, AppId_t appId)
    {
        if (pApp->OwnershipFlags & k_EAppOwnershipFlags_LicenseLocked)
        {
            pApp->OwnershipFlags = static_cast<EAppOwnershipFlags>(
                pApp->OwnershipFlags & ~k_EAppOwnershipFlags_LicenseLocked);
        }
        if ((pApp->OwnershipFlags & kActiveLicenseMask) == 0)
        {
            pApp->OwnershipFlags = static_cast<EAppOwnershipFlags>(
                pApp->OwnershipFlags |
                k_EAppOwnershipFlags_OwnsLicense |
                k_EAppOwnershipFlags_LicensePermanent);
        }
        const uint32_t t = LuaConfig::GetPurchaseTime(appId);
        if (t) pApp->PurchasedTime = t;
    }

    HOOK_FUNC(FillInAppOverview, void *, void *pThis, void *pAppOverview, CSteamApp *pApp)
    {
        if (pApp && LuaConfig::HasDepot(pApp->nAppID, false))
        {
            ApplyFakeOwnership(pApp, pApp->nAppID);
            LOG_STEAMUI_TRACE("FillInAppOverview: forced ownership for appId={} flags=0x{:X} purchased={}",
                              pApp->nAppID, static_cast<uint32>(pApp->OwnershipFlags), pApp->PurchasedTime);
        }
        return oFillInAppOverview(pThis, pAppOverview, pApp);
    }

    // Library membership is queued off-thread (injection runs on a Steam thread) and
    // applied on the UI thread: removals in CSteamUIAppControllerRunFrame, additions
    // in FillInAppOverview / the same RunFrame drain.
    std::mutex g_removalMutex;
    std::vector<AppId_t> g_pendingRemovals;
    std::unordered_set<AppId_t> g_removedAppIds;
    std::vector<AppId_t> g_pendingAdditions;
    // 每个待补 app 第一次查不到的时间。注入发生在启动第 5 秒左右，那会儿
    // appinfo 还没装完，CSteamApp 表是空的 —— 查不到属于正常现象，不能当成
    // "这个 id 不是 app" 直接丢。给它一段宽限期，过了才放弃并留 WARN。
    std::unordered_map<AppId_t, std::chrono::steady_clock::time_point> g_additionFirstSeen;
    constexpr auto kAdditionGracePeriod = std::chrono::seconds(30);
    // 每帧最多推这么多，避免一次注入几百个 app 把 UI 卡住。
    constexpr size_t kMaxAdditionsPerFrame = 64;

    void DrainAdditions()
    {
        std::vector<AppId_t> batch;
        size_t remaining = 0;
        {
            std::lock_guard<std::mutex> lock(g_removalMutex);
            if (g_pendingAdditions.empty()) return;
            const size_t n = (std::min)(g_pendingAdditions.size(), kMaxAdditionsPerFrame);
            batch.assign(g_pendingAdditions.begin(), g_pendingAdditions.begin() + n);
            g_pendingAdditions.erase(g_pendingAdditions.begin(), g_pendingAdditions.begin() + n);
            remaining = g_pendingAdditions.size();
        }

        const auto now = std::chrono::steady_clock::now();
        size_t pushed = 0;
        size_t retry = 0;
        size_t gaveUp = 0;
        for (AppId_t appId : batch)
        {
            // 只处理 steamui 已经认识的 app（CSteamApp 表由 appinfo 建立）。
            // 绝不 bCreate：那会造出没有 appinfo 的空壳条目，正是 1.2.0 修过的崩溃来源。
            CSteamApp* pApp = oGetAppByID(g_pController, appId, false);
            if (!pApp)
            {
                // 查不到有两种：appinfo 还没装完（注入发生在启动第 5 秒，那会儿表是空的），
                // 或者这个 id 根本不是 app（DepotKeySet 里大部分是纯 depot id）。
                // 不能一律丢弃 —— 整批丢掉的后果是补充通道静默失效。给一段宽限期，
                // 期间重新排队；超时才放弃并留一条 WARN，事后能查。
                std::lock_guard<std::mutex> lock(g_removalMutex);
                const auto it = g_additionFirstSeen.find(appId);
                if (it == g_additionFirstSeen.end())
                {
                    g_additionFirstSeen.emplace(appId, now);
                    g_pendingAdditions.push_back(appId);
                    ++retry;
                }
                else if (now - it->second < kAdditionGracePeriod)
                {
                    g_pendingAdditions.push_back(appId);
                    ++retry;
                }
                else
                {
                    LOG_STEAMUI_WARN("RunFrame: appId {} still not in appinfo after {}s, giving up "
                                     "(not an app id, or appinfo never loaded it)",
                                     appId,
                                     std::chrono::duration_cast<std::chrono::seconds>(
                                         now - it->second).count());
                    g_additionFirstSeen.erase(it);
                    ++gaveUp;
                }
                continue;
            }

            {
                std::lock_guard<std::mutex> lock(g_removalMutex);
                g_additionFirstSeen.erase(appId);
            }
            ApplyFakeOwnership(pApp, appId);
            // AddedOrCreated 而不是 AppInfoOrConfig：前者是"这个 app 刚出现"的语义，
            // Steam 收到后会把它当新条目建进库里；后者只更新已有条目，新入库的
            // 未安装 app 因此一直刷不出来（2026-11-27 huanyuejue 4712e06 实测）。
            oMarkAppChange(g_pAppChangeSource, appId, EAppChangeFlags::AddedOrCreated);
            ++pushed;
        }

        remaining = 0;
        {
            std::lock_guard<std::mutex> lock(g_removalMutex);
            remaining = g_pendingAdditions.size();
        }

        // 有动作才打（这里每帧都可能被调到，全空时不能刷屏）。
        if (pushed || gaveUp)
            LOG_STEAMUI_INFO("RunFrame: pushed {} app(s) into the library overview "
                             "({} queued for retry, {} gave up, {} pending)",
                             pushed, retry, gaveUp, remaining);
        else if (retry)
            LOG_STEAMUI_DEBUG("RunFrame: appinfo not ready, {} app(s) queued for retry ({} pending)",
                              retry, remaining);
    }

    // Apps to drop from the library: queued off-thread, marked on the UI thread.
    // (state declared above — shared by the addition path)

    // 全量重建时 Steam 只列当前还在库里的条目，不会带 removed_appid，所以要把
    // 我们自己记下的下架 id 补进去，否则它们会重新冒出来。
    // 补完必须清空：这些 id 的 OwnershipFlags 已经是 None，后续重建本来就不会把
    // 它们算进来；攒着只会让每一批变更都带上"有东西被移除"的标记，Steam 于是
    // 忽略同批里新增的条目 —— 表现为删过 lua 之后新入库的游戏不刷新（只有重启
    // 才看得到）。2026-11-27 huanyuejue 4712e06 实测。
    HOOK_FUNC(BuildCompleteAppOverviewChange, void, void *pController,
              CAppOverview_Change *pChange, void *optionalCallbackSlot)
    {
        oBuildCompleteAppOverviewChange(pController, pChange, optionalCallbackSlot);
        std::lock_guard<std::mutex> lock(g_removalMutex);
        if (g_removedAppIds.empty()) return;

        // 只有真补进去了才清空：这次没补成（pChange 为空、或加字段的函数没解析到）
        // 就留着等下一次重建。补成功之后 Steam 已按这批 id 处理过移除。
        if (pChange && oRepeatedFieldUint32_Add)
        {
            auto* field = pChange->mutable_removed_appid();
            for (AppId_t appId : g_removedAppIds){
                oRepeatedFieldUint32_Add(field, &appId);
            }
            LOG_STEAMUI_INFO("BuildCompleteAppOverviewChange: appended and cleared {} removed_appid entries",
                             g_removedAppIds.size());
            g_removedAppIds.clear();
        }
    }


    // Clearing ownership makes ShouldShowAppInLibrary() false (delta drops it,
    // the full snapshot skips it); MarkAppChange triggers the flush.
    HOOK_FUNC(CSteamUIAppControllerRunFrame, void *, void *pController)
    {
        if (CAPTURE_READY(GetAppByID) && CAPTURE_READY(MarkAppChange))
        {
            DrainAdditions();

            std::vector<AppId_t> draining;
            {
                std::lock_guard<std::mutex> lock(g_removalMutex);
                draining.swap(g_pendingRemovals);
            }
            for (AppId_t appId : draining)
            {
                // 有有效许可（真拥有或家庭共享）的 App 不从库里移除：
                // 它的许可来自账号，lua 只是补充 depot，删 lua 不该让它消失。
                if (Hooks_Package::HasValidLicense(appId))
                {
                    LOG_STEAMUI_DEBUG("RunFrame: appId {} still has a valid license, skipping removal", appId);
                    continue;
                }
                if (CSteamApp *pApp = oGetAppByID(g_pController, appId, false))
                {
                    // Only remove from the library if it's not already uninstalled
                    pApp->OwnershipFlags = k_EAppOwnershipFlags_None;
                    if(pApp->AppStateFlags == k_EAppStateUninstalled){
                        std::lock_guard<std::mutex> lock(g_removalMutex);
                        g_removedAppIds.insert(appId);
                    }

                    LOG_STEAMUI_INFO("RunFrame: removing appId {}", appId);

                    // MarkAppChange 必须在 pApp 非空之后调：app 还没进 steamui 的
                    // CSteamApp 表时（GetAppByID(bCreate=false) 返回 null）通知变更
                    // 会撞上 steamui 的未初始化断言，留下 assert_steam.*.dmp。
                    oMarkAppChange(g_pAppChangeSource, appId, EAppChangeFlags::AppInfoOrConfig);
                }
            }
        }
        return oCSteamUIAppControllerRunFrame(pController);
    }
}

namespace Hooks_SteamUI
{
    void Install()
    {
        ARM_CAPTURE_U(GetAppByID);
        ARM_CAPTURE_U(MarkAppChange);

        RESOLVE_U(RepeatedFieldUint32_Add);

        HOOK_BEGIN();
        INSTALL_HOOK_U(FillInAppOverview);
        INSTALL_HOOK_U(BuildCompleteAppOverviewChange);
        INSTALL_HOOK_U(CSteamUIAppControllerRunFrame);
        HOOK_END();
    }

    void Uninstall()
    {
        // 队列里的内容只对下一轮界面线程有效，换一份 hook 之后不该再留着。
        {
            std::lock_guard<std::mutex> lock(g_removalMutex);
            g_pendingAdditions.clear();
            g_pendingRemovals.clear();
            g_removedAppIds.clear();
            g_additionFirstSeen.clear();
        }
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(FillInAppOverview);
        UNINSTALL_HOOK(BuildCompleteAppOverviewChange);
        UNINSTALL_HOOK(CSteamUIAppControllerRunFrame);
        UNHOOK_END();
    }

    void QueueRemoval(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        g_pendingRemovals.push_back(appId);
    }

    void CancelRemoval(AppId_t appId)
    {
        std::lock_guard<std::mutex> lock(g_removalMutex);
        std::erase(g_pendingRemovals, appId);
        g_removedAppIds.erase(appId);
    }

    void QueueAdditions(const std::vector<AppId_t>& appIds)
    {
        if (appIds.empty()) return;
        std::lock_guard<std::mutex> lock(g_removalMutex);
        for (AppId_t id : appIds)
        {
            if (std::ranges::find(g_pendingAdditions, id) == g_pendingAdditions.end())
                g_pendingAdditions.push_back(id);
            // 重新排队 = 重新开始计时（例如用户紧接着又改了一次 lua）。
            g_additionFirstSeen.erase(id);
            // 同一个 app 刚被排队移除又被加回来：移除作废。
            std::erase(g_pendingRemovals, id);
            g_removedAppIds.erase(id);
        }
        LOG_STEAMUI_INFO("QueueAdditions: {} id(s) queued, {} pending",
                         appIds.size(), g_pendingAdditions.size());
    }
}
