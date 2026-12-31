// Offline check for the pure decision rules used by Hooks_FamilyBypass.
// Build target: family_policy_selftest (EXCLUDE_FROM_ALL); it does not touch Steam.
#include "Hook/Hooks_FamilyBypass.h"
#include "Hook/FamilyStopAckPolicy.h"

#include <cassert>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <vector>

int main() {
    using namespace Hooks_FamilyBypass;

    AppOwnership own{};
    assert(!OwnershipQualifies(own));

    own.bFamilyShared = true;
    own.ExistInPackageNums = 1;
    assert(OwnershipQualifies(own));

    own.bLicenseExpired = true;
    assert(!OwnershipQualifies(own));
    own.bLicenseExpired = false;
    own.ExistInPackageNums = 0;
    assert(!OwnershipQualifies(own));

    AppOwnership borrowed{};
    borrowed.bBorrowed = true;
    borrowed.ExistInPackageNums = 2;
    assert(OwnershipQualifies(borrowed));

    // owner_id rewrite: only enabled + tracked + present + non-zero/non-1.
    assert(ShouldRewriteOwner(true, true, true, 12345));
    assert(!ShouldRewriteOwner(false, true, true, 12345));
    assert(!ShouldRewriteOwner(true, false, true, 12345));
    assert(!ShouldRewriteOwner(true, true, false, 12345));
    assert(!ShouldRewriteOwner(true, true, true, 0));
    assert(!ShouldRewriteOwner(true, true, true, 1));

    using namespace FamilyStopAckPolicy;

    assert(!ShouldSchedule(false, true, true, true, 10));
    assert(!ShouldSchedule(true, false, true, true, 10));
    assert(!ShouldSchedule(true, true, false, true, 10));
    assert(!ShouldSchedule(true, true, true, true, 71));
    assert(ShouldSchedule(true, true, true, true, 70));
    assert(ShouldSchedule(true, true, true, false, 0));
    assert(ShouldSchedule(true, true, true, true, 1));

    PendingAck pending{};
    Schedule(pending, 1234, 5678, 1000, 7, 1);
    assert(pending.active && pending.dueMs == 11000 && pending.epoch == 7 && pending.token == 1);

    PendingAck attempt{};
    assert(!TakeDue(pending, 10999, 7, attempt));
    assert(!TakeDue(pending, 11000, 6, attempt));
    assert(TakeDue(pending, 11000, 7, attempt));
    assert(attempt.active && attempt.appId == 1234 && attempt.ownerId == 5678);

    // A stale completion cannot clear the current generation.
    PendingAck staleAttempt = attempt;
    staleAttempt.epoch = 6;
    assert(!Finish(pending, staleAttempt, true, 11000));
    assert(pending.active);
    assert(Finish(pending, attempt, false, 11000));
    assert(pending.active && pending.dueMs == 21000);
    assert(!TakeDue(pending, 20999, 7, attempt));
    assert(TakeDue(pending, 21000, 7, attempt));
    assert(Finish(pending, attempt, true, 21000));
    assert(!pending.active);

    // A new notice replaces the previous attempt and restarts its ten-second delay.
    // A late result from the old attempt cannot clear the replacement.
    Schedule(pending, 10, 20, 30000, 7, 10);
    assert(TakeDue(pending, 40000, 7, attempt));
    Schedule(pending, 30, 40, 35000, 7, 11);
    assert(pending.appId == 30 && pending.dueMs == 45000);
    assert(!Finish(pending, attempt, true, 45000));
    assert(pending.active && pending.token == 11);
    Invalidate(pending, 7);
    assert(pending.active);
    Invalidate(pending, 8);
    assert(!pending.active);

    // The replay is an empty 5410 frame: header + message header, no body.
    const uint8_t protoHeader[] = { 0x08, 0x01, 0x10, 0x02 };
    std::vector<uint8_t> frame;
    assert(BuildProtoFrame(5410, protoHeader, sizeof(protoHeader), nullptr, 0, frame));
    assert(frame.size() == sizeof(MsgHdr) + sizeof(protoHeader));
    MsgHdr frameHdr{};
    std::memcpy(&frameHdr, frame.data(), sizeof(frameHdr));
    assert(static_cast<uint32_t>(frameHdr.eMsg) == (5410u | kMsgHdrProtoFlag));
    assert(frameHdr.headerLength == sizeof(protoHeader));
    assert(std::memcmp(frame.data() + sizeof(MsgHdr), protoHeader, sizeof(protoHeader)) == 0);
    assert(!BuildProtoFrame(5410, nullptr, 1, nullptr, 0, frame));
    assert(!BuildProtoFrame(5410, protoHeader, kMaxAckHeaderBytes + 1, nullptr, 0, frame));

    std::puts("family_policy_selftest: PASS");
    return 0;
}
