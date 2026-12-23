#pragma once

// Pure scheduling/classification rules for retrying a configured app whose depot build came back empty.
// No Steam or clock dependencies: the hook feeds real timestamps and performs the side effects.
#include <cstdint>
#include <limits>

namespace ManifestDepotRetry {

    inline constexpr uint32_t kDelaysMs[] = { 2000, 10000, 30000 };
    inline constexpr unsigned kMaxAttempts = static_cast<unsigned>(sizeof(kDelaysMs) / sizeof(kDelaysMs[0]));

    enum class Reason { NotLoggedIn, AppInfoMissing, EmptyDepotList };

    inline const char* ReasonText(Reason reason) {
        switch (reason) {
        case Reason::NotLoggedIn:    return "Steam 未登录，跳过重试";
        case Reason::AppInfoMissing: return "本地无该 app 的 appinfo";
        case Reason::EmptyDepotList: return "appinfo 存在但 depots 段为空";
        }
        return "原因未知";
    }

    // A known logoff explains missing appinfo too, so it takes precedence.
    inline Reason Classify(bool knownLoggedOut, bool appInfoPresent) {
        if (knownLoggedOut) return Reason::NotLoggedIn;
        return appInfoPresent ? Reason::EmptyDepotList : Reason::AppInfoMissing;
    }

    struct Schedule {
        unsigned fired = 0;
        uint64_t nextDueMs = (std::numeric_limits<uint64_t>::max)();
    };

    inline Schedule Start(uint64_t nowMs) {
        return Schedule{ 0, nowMs + kDelaysMs[0] };
    }

    // Call only when the caller wakes for this schedule. Returns the attempt number (1-based),
    // or 0 when the schedule is not due or already exhausted. Delays are between attempts.
    inline unsigned BeginAttempt(Schedule& schedule, uint64_t nowMs) {
        if (schedule.fired >= kMaxAttempts || nowMs < schedule.nextDueMs) return 0;
        ++schedule.fired;
        schedule.nextDueMs = schedule.fired < kMaxAttempts
            ? nowMs + kDelaysMs[schedule.fired]
            : (std::numeric_limits<uint64_t>::max)();
        return schedule.fired;
    }
}
