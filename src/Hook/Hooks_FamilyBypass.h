#pragma once

#include "Steam/Structs.h"

// Experimental family-sharing concurrency policy (opt-in via [family] experimental_concurrent).
// Kept separate from the normal family-sharing bookkeeping in Hooks_Package so the whole
// experiment can be disabled (or deleted) without touching stable behavior.
namespace Hooks_FamilyBypass {

    // Pure policy used by ApplyOwnership and the offline self-check.
    inline bool OwnershipQualifies(const AppOwnership& own) {
        return (own.bFamilyShared || own.bBorrowed) &&
               own.ExistInPackageNums >= 1 &&
               !own.bLicenseExpired;
    }

    // Pure policy: only a real, non-zero/non-1 lender reported for an upgraded app is rewritten.
    inline bool ShouldRewriteOwner(bool enabled, bool tracked, bool hasOwner, AccountID_t owner) {
        return enabled && tracked && hasOwner && owner != 0 && owner != 1;
    }

    // True only when enabled at startup AND still enabled in the hot-reloaded config.
    // A false->true hot reload therefore stays inactive until Steam restarts; true->false
    // disables the installed hooks immediately by making them pass through.
    bool IsActive();

    // Called after the original CheckAppOwnership and after ZST's Lua/fake-license branch.
    // Returns true only when this call actually applied the experimental ownership upgrade.
    bool ApplyOwnership(AppId_t appId, AppOwnership* pOwn);

    // True while the app is currently recorded as upgraded and the experiment is enabled.
    bool IsUpgraded(AppId_t appId);

    // Resolve a hook target: remote metadata first, then the small built-in signature table
    // for experimental targets not yet present in upstream metadata.
    void* ResolveTarget(const char* funcName);

    void Install();
    void Uninstall();
}
