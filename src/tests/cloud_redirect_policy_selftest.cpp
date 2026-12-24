// Offline checks for CloudRedirect host eligibility and playtime merge policy.
// Build: cmake --build build --config Release --target cloud_redirect_policy_selftest
#include "Utils/CloudRedirect/CloudRedirectPolicy.h"

#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <vector>

// Always active, including Release builds where the standard assert macro is stripped.
#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #condition); std::abort(); } } while (0)

namespace {

using namespace CloudRedirectPolicy;

void TestFilterRedirectedApps() {
    const std::vector<uint32_t> candidates{ 10, 20, 30, 0, 20, 40 };
    const std::vector<uint32_t> filtered = FilterRedirectedApps(candidates, [](uint32_t appId) {
        return appId == 20 || appId == 40;   // owned / family-shared
    });
    CHECK(filtered.size() == 2);
    CHECK(filtered[0] == 10 && filtered[1] == 30);   // order kept, 0/duplicates dropped

    CHECK(FilterRedirectedApps(candidates, [](uint32_t) { return true; }).empty());
    CHECK(FilterRedirectedApps(std::vector<uint32_t>{}, [](uint32_t) { return false; }).empty());
}

void TestPlaytimePlan() {
    const std::vector<uint32_t> candidates{ 100, 200, 300, 400, 500, 500, 0, 600 };
    const auto licensed = [](uint32_t appId) { return appId == 200 || appId == 400; };
    const auto existing = [](uint32_t appId) { return appId == 100 || appId == 300; };

    int getCalls = 0;
    const auto getPlaytime = [&getCalls](uint32_t appId, PlaytimeInfo* out) {
        ++getCalls;
        switch (appId) {
        case 100: *out = PlaytimeInfo{ 90, 10, 1000, 80, 3, 2 }; return true;
        case 200: *out = PlaytimeInfo{ 999, 0, 1, 0, 0, 0 }; return true;   // licensed: must not be queried
        case 300: return false;                                            // CR has no data
        case 400: *out = PlaytimeInfo{ 888, 0, 2, 0, 0, 0 }; return true;   // licensed: must not be queried
        case 500: *out = PlaytimeInfo{ 0, 0, 2000, 0, 0, 0 }; return true;  // lastPlayed alone is enough
        case 600: *out = PlaytimeInfo{}; return true;                      // all zero: no patch
        default: return false;
        }
    };

    int existingCalls = 0;
    const auto updates = PlanPlaytimeMerge(
        candidates,
        licensed,
        [&existingCalls, &existing](uint32_t appId) {
            ++existingCalls;
            return existing(appId);
        },
        getPlaytime);

    CHECK(updates.size() == 2);
    CHECK(getCalls == 4);        // 100, 300, 500 and 600 only
    CHECK(existingCalls == 2);   // 100 and 500; zero-data and failed apps never reach it

    CHECK(updates[0].appId == 100 && updates[0].existing);
    CHECK(updates[0].info.minutesForever == 90);
    CHECK(updates[0].info.minutesLastTwoWeeks == 10);
    CHECK(updates[0].info.lastPlayedTime == 1000);
    CHECK(updates[0].info.playtimeWindows == 80);
    CHECK(updates[0].info.playtimeMac == 3);
    CHECK(updates[0].info.playtimeLinux == 2);

    CHECK(updates[1].appId == 500 && !updates[1].existing);
    CHECK(updates[1].info.minutesForever == 0);
    CHECK(updates[1].info.lastPlayedTime == 2000);

    // No CR data: no update and no callback for licensed candidates.
    getCalls = 0;
    const std::vector<uint32_t> none{ 100, 200, 400, 300 };
    const auto empty = PlanPlaytimeMerge(
        none,
        [](uint32_t appId) { return appId == 200 || appId == 400; },
        [](uint32_t) { return false; },
        [&getCalls](uint32_t, PlaytimeInfo*) { ++getCalls; return false; });
    CHECK(empty.empty());
    CHECK(getCalls == 2);        // 200/400 filtered before the CR query

    CHECK(PlanPlaytimeMerge(std::vector<uint32_t>{}, licensed, existing, getPlaytime).empty());
}

} // namespace

int main() {
    TestFilterRedirectedApps();
    TestPlaytimePlan();
    std::puts("cloud_redirect_policy_selftest: PASS");
    return 0;
}
