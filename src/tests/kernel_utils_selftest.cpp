// Offline checks for the pure layout-probe and zero-depot retry rules. No Steam needed.
// Build: cmake --build build --config Release --target kernel_utils_selftest
#include "Steam/NetPacket.h"
#include "Hook/SteamUiPolicy.h"
#include "Utils/ManifestDepotRetry.h"

#include <array>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

// Always active, including Release builds where the standard assert macro is stripped.
#define CHECK(condition) do { if (!(condition)) { std::fprintf(stderr, "CHECK failed at line %d: %s\n", __LINE__, #condition); std::abort(); } } while (0)

namespace {
    template <typename T>
    void Put(std::array<uint8_t, 0x38>& packet, size_t offset, T value) {
        std::memcpy(packet.data() + offset, &value, sizeof(value));
    }

    struct Frame {
        mutable alignas(8) std::array<uint8_t, 15> bytes{};
        Frame(uint32_t msg, uint32_t headerLength) {
            const MsgHdr hdr{ static_cast<EMsg>(msg | kMsgHdrProtoFlag), headerLength };
            std::memcpy(bytes.data(), &hdr, sizeof(hdr));
        }
    };

    void TestLayouts() {
        const Frame frame(147, 4);
        const uint32_t size = static_cast<uint32_t>(frame.bytes.size());

        // Current layout: two stamps at +0x08/+0x0C, then data at +0x10 and size at +0x18.
        std::array<uint8_t, 0x38> current{};
        Put<uint8_t*>(current, 0x10, frame.bytes.data());
        Put<uint32_t>(current, 0x18, size);
        NetPkt::Fields out{};
        CHECK(NetPkt::DetectLayout(current.data(), out) == 0);
        CHECK(out.data == frame.bytes.data() && out.size == size);

        // Pre-2026-10-14 layout: data at +0x08 and size at +0x10.
        std::array<uint8_t, 0x38> legacy{};
        Put<uint8_t*>(legacy, 0x08, frame.bytes.data());
        Put<uint32_t>(legacy, 0x10, size);
        out = {};
        CHECK(NetPkt::DetectLayout(legacy.data(), out) == 1);
        CHECK(out.data == frame.bytes.data() && out.size == size);

        // A third layout shifted by another pointer-sized slot is rejected without touching its pointer.
        std::array<uint8_t, 0x38> unknown{};
        Put<uint8_t*>(unknown, 0x18, frame.bytes.data());
        Put<uint32_t>(unknown, 0x20, size);
        out = {};
        CHECK(NetPkt::DetectLayout(unknown.data(), out) == -1);
        CHECK(out.data == nullptr && out.size == 0);

        // Garbage pointer, truncated size, non-proto header and overflowing header length must all fail closed.
        std::array<uint8_t, 0x38> bad{};
        Put<uint8_t*>(bad, 0x10, reinterpret_cast<uint8_t*>(static_cast<uintptr_t>(0x20)));
        Put<uint32_t>(bad, 0x18, size);
        CHECK(NetPkt::DetectLayout(bad.data(), out) == -1);

        bad.fill(0);
        Put<uint8_t*>(bad, 0x10, frame.bytes.data());
        Put<uint32_t>(bad, 0x18, 4);
        CHECK(NetPkt::DetectLayout(bad.data(), out) == -1);

        alignas(8) std::array<uint8_t, sizeof(MsgHdr)> rawFrame{};
        const MsgHdr rawHeader{ static_cast<EMsg>(147), 0 };
        std::memcpy(rawFrame.data(), &rawHeader, sizeof(rawHeader));
        std::array<uint8_t, 0x38> nonProto{};
        Put<uint8_t*>(nonProto, 0x10, rawFrame.data());
        Put<uint32_t>(nonProto, 0x18, static_cast<uint32_t>(rawFrame.size()));
        CHECK(NetPkt::DetectLayout(nonProto.data(), out) == -1);

        // A frame whose header length overflows the packet must be rejected too.
        const Frame broken(147, 0xFFFFFFFFu);
        std::array<uint8_t, 0x38> huge{};
        Put<uint8_t*>(huge, 0x10, const_cast<uint8_t*>(broken.bytes.data()));
        Put<uint32_t>(huge, 0x18, static_cast<uint32_t>(broken.bytes.size()));
        CHECK(NetPkt::DetectLayout(huge.data(), out) == -1);

        CHECK(NetPkt::DetectLayout(nullptr, out) == -1);

        // Runtime cache: probe current, write through it, then probe legacy with a fresh state.
        alignas(8) std::array<uint8_t, 15> replacement{};
        replacement[0] = 0x5A;
        NetPkt::ResetForTesting();
        auto* packet = reinterpret_cast<CNetPacket*>(current.data());
        NetPkt::Fields got = NetPkt::Read(packet);
        CHECK(got.data == frame.bytes.data() && got.size == size);
        auto before = current;
        CHECK(NetPkt::Set(packet, replacement.data(), static_cast<uint32_t>(replacement.size())));
        NetPkt::Fields written = NetPkt::Read(packet);
        CHECK(written.data == replacement.data() && written.size == replacement.size());
        CHECK(current[0x08] == before[0x08] && current[0x0C] == before[0x0C]); // stamps untouched

        NetPkt::ResetForTesting();
        auto* legacyPacket = reinterpret_cast<CNetPacket*>(legacy.data());
        got = NetPkt::Read(legacyPacket);
        CHECK(got.data == frame.bytes.data() && got.size == size);
        CHECK(NetPkt::Set(legacyPacket, replacement.data(), static_cast<uint32_t>(replacement.size())));
        written = NetPkt::Read(legacyPacket);
        CHECK(written.data == replacement.data() && written.size == replacement.size());
        CHECK(legacy[0x14] == 0 && legacy[0x20] == 0); // nothing written past the legacy fields

        NetPkt::ResetForTesting();
        CHECK(!NetPkt::Read(reinterpret_cast<const CNetPacket*>(unknown.data())));
        CHECK(!NetPkt::Set(reinterpret_cast<CNetPacket*>(unknown.data()), replacement.data(), 1));
        current = before; // undo the write-through test above
        CHECK(NetPkt::DetectLayout(current.data(), out) == 0); // a later valid frame still recovers
    }

    void TestRetry() {
        using namespace ManifestDepotRetry;
        static_assert(kMaxAttempts == 3);
        CHECK(Classify(true, true) == Reason::NotLoggedIn);
        CHECK(Classify(true, false) == Reason::NotLoggedIn);
        CHECK(Classify(false, false) == Reason::AppInfoMissing);
        CHECK(Classify(false, true) == Reason::EmptyDepotList);

        Schedule schedule = Start(1000);
        CHECK(schedule.fired == 0 && schedule.nextDueMs == 3000);
        CHECK(BeginAttempt(schedule, 2999) == 0 && schedule.fired == 0);
        CHECK(BeginAttempt(schedule, 3000) == 1);
        CHECK(schedule.nextDueMs == 3000 + 10000);
        CHECK(BeginAttempt(schedule, 12999) == 0 && schedule.fired == 1);
        CHECK(BeginAttempt(schedule, 13000) == 2);
        CHECK(schedule.nextDueMs == 13000 + 30000);
        CHECK(BeginAttempt(schedule, 43000) == 3);
        CHECK(schedule.fired == 3 && schedule.nextDueMs == (std::numeric_limits<uint64_t>::max)());
        CHECK(BeginAttempt(schedule, 1000000) == 0 && schedule.fired == 3);

        // A late wake measures the next delay from the actual attempt, not the stale deadline.
        Schedule late = Start(0);
        CHECK(BeginAttempt(late, 2500) == 1);
        CHECK(late.nextDueMs == 2500 + 10000);
    }

    void TestFakeDlcPurchaseTime() {
        using namespace SteamUiPolicy;
        constexpr uint32_t recent = 1798293387u; // 2026-12-26
        CHECK(FakePurchasedTime(recent, 0, 4150720, 0) == recent);
        CHECK(FakePurchasedTime(recent, 0, 4150721, 4150720) == kFakeDlcPurchaseTime);
        CHECK(FakePurchasedTime(recent, 32, 4150721, 0) == kFakeDlcPurchaseTime);
        CHECK(FakePurchasedTime(recent, 0, 4150721, 0xFFFFFFFFu) == recent);
        CHECK(FakePurchasedTime(recent, 0, 4150721, 4150721) == recent);
        CHECK(FakePurchasedTime(0, 0, 4150721, 4150720) == kFakeDlcPurchaseTime);
        CHECK(kFakeDlcPurchaseTime < recent - 14u * 24u * 60u * 60u);
    }
}

int main() {
    TestLayouts();
    TestRetry();
    TestFakeDlcPurchaseTime();
    std::puts("kernel_utils_selftest: PASS");
    return 0;
}
