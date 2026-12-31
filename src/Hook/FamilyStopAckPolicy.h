#pragma once

// Pure policy and framing helpers for the experimental family stop acknowledgement.
// The runtime sends an empty CMsgClientGamesPlayed (5410) about ten seconds after a
// late ClientSharedLibraryStopPlaying (9406) notice. This file has no Steam or OS
// dependencies so the selftest can exercise it directly.

#include "Steam/Structs.h"

#include <cstdint>
#include <cstring>
#include <vector>

namespace FamilyStopAckPolicy {

    constexpr uint64_t kAckDelayMs = 10'000;
    constexpr int32_t kFinalWarningSeconds = 70;
    constexpr uint32_t kMaxAckHeaderBytes = 1024;

    struct PendingAck {
        bool active = false;
        AppId_t appId = 0;
        AccountID_t ownerId = 0;
        uint64_t dueMs = 0;
        uint64_t epoch = 0;
        uint64_t token = 0;
    };

    // A notice only becomes an acknowledgement when it targets an upgraded shared app
    // that is currently reported as playing, and it is in the final warning window.
    inline bool ShouldSchedule(bool enabled, bool appUpgraded, bool appPlaying,
                               bool hasSecondsLeft, int32_t secondsLeft) {
        if (!enabled || !appUpgraded || !appPlaying) return false;
        return !hasSecondsLeft || secondsLeft <= kFinalWarningSeconds;
    }

    inline void Schedule(PendingAck& pending, AppId_t appId, AccountID_t ownerId,
                         uint64_t nowMs, uint64_t epoch, uint64_t token) {
        pending.active = true;
        pending.appId = appId;
        pending.ownerId = ownerId;
        pending.dueMs = nowMs + kAckDelayMs;
        pending.epoch = epoch;
        pending.token = token;
    }

    // Copies a due, current-generation attempt for sending without clearing it. The
    // sender reports the result through Finish; stale epochs never touch live state.
    inline bool TakeDue(const PendingAck& pending, uint64_t nowMs, uint64_t epoch,
                        PendingAck& attempt) {
        if (!pending.active || pending.epoch != epoch || nowMs < pending.dueMs) return false;
        attempt = pending;
        return true;
    }

    inline bool Finish(PendingAck& pending, const PendingAck& attempt, bool success, uint64_t nowMs) {
        if (!pending.active || pending.epoch != attempt.epoch || pending.token != attempt.token) return false;
        if (success) {
            pending = {};
        } else {
            pending.dueMs = nowMs + kAckDelayMs;
        }
        return true;
    }

    inline void Invalidate(PendingAck& pending, uint64_t newEpoch) {
        if (pending.active && pending.epoch != newEpoch) pending = {};
    }

    // Assembles MsgHdr + protobuf header + body. The acknowledgement passes no body.
    inline bool BuildProtoFrame(uint32_t eMsg, const uint8_t* header, uint32_t headerBytes,
                                const uint8_t* body, uint32_t bodyBytes,
                                std::vector<uint8_t>& out) {
        if (headerBytes > kMaxAckHeaderBytes) return false;
        if ((headerBytes != 0 && header == nullptr) || (bodyBytes != 0 && body == nullptr)) return false;
        const size_t total = sizeof(MsgHdr) + static_cast<size_t>(headerBytes) + bodyBytes;
        out.assign(total, 0);
        MsgHdr hdr{ static_cast<EMsg>(eMsg | kMsgHdrProtoFlag), headerBytes };
        std::memcpy(out.data(), &hdr, sizeof(hdr));
        if (headerBytes != 0) std::memcpy(out.data() + sizeof(MsgHdr), header, headerBytes);
        if (bodyBytes != 0) std::memcpy(out.data() + sizeof(MsgHdr) + headerBytes, body, bodyBytes);
        return true;
    }

} // namespace FamilyStopAckPolicy
