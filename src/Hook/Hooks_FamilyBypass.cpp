#include "Hooks_FamilyBypass.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "OSTPlatform/include/Detour.h"
#include "OSTPlatform/include/Memory.h"
#include "Utils/Config/Config.h"
#include "Utils/Logging/Log.h"
#include "Utils/SteamMetadata/PatternLoader.h"

#include <atomic>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string_view>
#include <unordered_set>
#include <vector>
#include <windows.h>

namespace Hooks_FamilyBypass {
namespace {

    std::mutex g_upgradedMutex;
    std::unordered_set<AppId_t> g_upgradedApps;
    std::atomic<bool> g_started{false};

    HOOK_FUNC(BIsSubscribedFromFamilySharing, bool, void* pObject, AppId_t appId) {
        if (IsActive() && appId != 0) {
            static std::atomic<uint32_t> logged{0};
            if (logged.fetch_add(1, std::memory_order_relaxed) < 8)
                LOG_INFO("FamilyConcurrent: BIsSubscribedFromFamilySharing({}) -> false", appId);
            return false;
        }
        return oBIsSubscribedFromFamilySharing(pObject, appId);
    }

    // Upstream steam-monitor metadata currently has no entries for these two targets.
    // Signatures are derived from the Steam client build this experiment was checked
    // against; every match must be a real function entry in .pdata before it is used.
    struct BuiltinPattern {
        const char* name;
        const char* sig;
    };
    constexpr BuiltinPattern kFallbackPatterns[] = {
        { "UdpQueueEncrypt",
          "40 53 55 56 57 41 56 41 57 48 83 EC 38 48 83 79 08 00 45 0F B6 F1 41 8B E8 4C 8B FA 48 8B F1 75 28" },
        { "BIsSubscribedFromFamilySharing",
          "48 83 EC 58 81 64 24 30 FF FF 0F FF 33 C0 44 0F B6 05 ED F6 2C 01 48 8B 49 18 41 80 E0 03 48 89 44 24 20" },
    };

    bool ParseSignature(std::string_view text, std::vector<uint8_t>& bytes, std::vector<uint8_t>& mask) {
        bytes.clear();
        mask.clear();
        for (size_t i = 0; i < text.size(); ) {
            if (text[i] == ' ' || text[i] == '\t') { ++i; continue; }
            if (i + 1 < text.size() && text[i] == '?' && text[i + 1] == '?') {
                bytes.push_back(0); mask.push_back(0); i += 2; continue;
            }
            if (i + 1 >= text.size()) return false;
            auto nibble = [](char c) -> int {
                if (c >= '0' && c <= '9') return c - '0';
                if (c >= 'a' && c <= 'f') return c - 'a' + 10;
                if (c >= 'A' && c <= 'F') return c - 'A' + 10;
                return -1;
            };
            int hi = nibble(text[i]), lo = nibble(text[i + 1]);
            if (hi < 0 || lo < 0) return false;
            bytes.push_back(static_cast<uint8_t>((hi << 4) | lo));
            mask.push_back(1);
            i += 2;
        }
        return !bytes.empty();
    }

    void* ScanBuiltinPattern(const char* funcName) {
        const auto image = OSTPlatform::Memory::GetModuleImage(client_hModule);
        if (!image || !image->base || !image->size) return nullptr;
        for (const auto& entry : kFallbackPatterns) {
            if (std::strcmp(entry.name, funcName) != 0) continue;
            std::vector<uint8_t> bytes, mask;
            if (!ParseSignature(entry.sig, bytes, mask) || image->size < bytes.size()) return nullptr;
            auto* base = reinterpret_cast<uint8_t*>(image->base);
            for (size_t off = 0; off <= image->size - bytes.size(); ++off) {
                bool match = true;
                for (size_t j = 0; j < bytes.size(); ++j) {
                    if (mask[j] && base[off + j] != bytes[j]) { match = false; break; }
                }
                if (!match) continue;
                DWORD64 unwindBase = 0;
                auto* rf = RtlLookupFunctionEntry(static_cast<DWORD64>(reinterpret_cast<uintptr_t>(base + off)), &unwindBase, nullptr);
                if (!rf || unwindBase != reinterpret_cast<DWORD64>(base) || rf->BeginAddress != off) continue;
                LOG_INFO("FamilyConcurrent: {} resolved by built-in signature at RVA 0x{:X}", funcName, off);
                return base + off;
            }
        }
        return nullptr;
    }

} // namespace

bool IsActive() {
    return g_started.load(std::memory_order_acquire) && Config::GetFamilyExperimentalConcurrent();
}

bool ApplyOwnership(AppId_t appId, AppOwnership* pOwn) {
    if (!pOwn) return false;
    const bool enabled = IsActive();
    const bool qualifies = enabled && OwnershipQualifies(*pOwn);
    bool newlyTracked = false;
    bool removed = false;
    {
        std::lock_guard lock(g_upgradedMutex);
        if (qualifies) {
            newlyTracked = g_upgradedApps.insert(appId).second;
        } else {
            removed = g_upgradedApps.erase(appId) != 0;
        }
    }
    if (!qualifies) {
        if (removed) LOG_INFO("FamilyConcurrent: AppId {} no longer qualifies; tracking removed", appId);
        return false;
    }

    pOwn->bLicenseLocked = false;
    pOwn->bLicensePending = false;
    pOwn->bBorrowed = false;
    pOwn->bOwnsLicense = true;
    pOwn->ReleaseState = EAppReleaseState::Released;
    // Intentionally keep bFamilyShared as Steam reported it. FamilyNext does the same:
    // the license is upgraded in place, not converted into a different package.
    if (newlyTracked) {
        LOG_INFO("FamilyConcurrent: upgraded shared AppId {} (familyShared={} package={} owns={})",
                 appId, pOwn->bFamilyShared, pOwn->PackageId, pOwn->bOwnsLicense);
    }
    return true;
}

bool IsUpgraded(AppId_t appId) {
    if (!IsActive()) return false;
    std::lock_guard lock(g_upgradedMutex);
    return g_upgradedApps.count(appId) != 0;
}

void* ResolveTarget(const char* funcName) {
    if (!funcName) return nullptr;
    if (PatternLoader::HasPattern(client_hModule, funcName))
        return PatternLoader::FindPattern(client_hModule, funcName);
    void* target = ScanBuiltinPattern(funcName);
    if (!target) LOG_WARN("FamilyConcurrent: no metadata or built-in signature for {}", funcName);
    return target;
}

void Install() {
    if (!Config::GetFamilyExperimentalConcurrent()) return;
    g_started.store(true, std::memory_order_release);
    LOG_WARN("FamilyConcurrent: experimental concurrent family-sharing policy is ENABLED");
    void* target = ResolveTarget("BIsSubscribedFromFamilySharing");
    if (!target) {
        LOG_WARN("FamilyConcurrent: BIsSubscribedFromFamilySharing hook unavailable; feature will be partial");
        return;
    }
    oBIsSubscribedFromFamilySharing = reinterpret_cast<BIsSubscribedFromFamilySharing_t>(target);
    HOOK_BEGIN();
    if (!OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oBIsSubscribedFromFamilySharing),
                                     reinterpret_cast<void*>(hkBIsSubscribedFromFamilySharing))) {
        LOG_WARN("FamilyConcurrent: BIsSubscribedFromFamilySharing detour attach failed");
        oBIsSubscribedFromFamilySharing = nullptr;
        _ost_detour_transaction_ok_ = false;
    }
    HOOK_END();
}

void Uninstall() {
    g_started.store(false, std::memory_order_release);
    if (!oBIsSubscribedFromFamilySharing) return;
    UNHOOK_BEGIN();
    if (!OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&oBIsSubscribedFromFamilySharing),
                                     reinterpret_cast<void*>(hkBIsSubscribedFromFamilySharing)))
        _ost_detour_transaction_ok_ = false;
    UNHOOK_END();
    oBIsSubscribedFromFamilySharing = nullptr;
}

} // namespace Hooks_FamilyBypass
