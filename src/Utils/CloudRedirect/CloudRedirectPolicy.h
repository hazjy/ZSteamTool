#pragma once

// Pure CloudRedirect host policy shared by the in-process host and its offline
// selftest. No Windows, Steam or logging dependencies live here.

#include <cstdint>
#include <span>
#include <unordered_set>
#include <vector>

namespace CloudRedirectPolicy {

// Mirrors CR_PlaytimeInfo in CloudRedirect/src/common/cr_api.h (six uint32_t).
struct PlaytimeInfo {
    uint32_t minutesForever = 0;
    uint32_t minutesLastTwoWeeks = 0;
    uint32_t lastPlayedTime = 0;
    uint32_t playtimeWindows = 0;
    uint32_t playtimeMac = 0;
    uint32_t playtimeLinux = 0;
};

struct PlaytimeUpdate {
    uint32_t appId = 0;
    PlaytimeInfo info{};
    bool existing = false;   // the 147 response already has a games[] entry
};

// [cloud] must never redirect a game Steam already licenses. Keeps input order,
// drops zero/duplicate ids, and asks the caller for authoritative license state.
template <typename HasValidLicense>
std::vector<uint32_t> FilterRedirectedApps(std::span<const uint32_t> candidates,
                                           HasValidLicense&& hasValidLicense) {
    std::vector<uint32_t> filtered;
    filtered.reserve(candidates.size());
    std::unordered_set<uint32_t> seen;
    seen.reserve(candidates.size());
    for (const uint32_t appId : candidates) {
        if (appId == 0 || hasValidLicense(appId) || !seen.insert(appId).second)
            continue;
        filtered.push_back(appId);
    }
    return filtered;
}

// Build the list of playtime patches for an incoming ClientGetLastPlayedTimes
// response. Only unlicensed, namespace apps with real playtime data are kept.
// Licensed apps are rejected before CR_GetPlaytime is called, so this path can
// never trigger a stats-store read for a game that should remain official.
template <typename HasValidLicense, typename IsExisting, typename GetPlaytime>
std::vector<PlaytimeUpdate> PlanPlaytimeMerge(std::span<const uint32_t> candidates,
                                              HasValidLicense&& hasValidLicense,
                                              IsExisting&& isExisting,
                                              GetPlaytime&& getPlaytime) {
    std::vector<PlaytimeUpdate> updates;
    std::unordered_set<uint32_t> seen;
    seen.reserve(candidates.size());
    for (const uint32_t appId : candidates) {
        if (appId == 0 || !seen.insert(appId).second || hasValidLicense(appId)) continue;
        PlaytimeInfo info{};
        if (!getPlaytime(appId, &info)) continue;
        if (info.minutesForever == 0 && info.lastPlayedTime == 0) continue;
        updates.push_back(PlaytimeUpdate{appId, info, isExisting(appId)});
    }
    return updates;
}

} // namespace CloudRedirectPolicy
