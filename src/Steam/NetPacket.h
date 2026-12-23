#pragma once

// Access to the Steam client's internal CNetPacket without baking in one struct layout.
// The two candidate layouts only differ by two per-packet version stamps inserted after
// m_hConnection. A layout is accepted only after its pointer/size fields describe a
// readable, well-formed protobuf frame; the accepted layout is cached for this process.
#include "Structs.h"
#include <Windows.h>
#include <atomic>
#include <cstdint>
#include <cstring>

namespace NetPkt {
    struct Layout {
        uint32_t dataOffset;
        uint32_t sizeOffset;
    };

    // Current stable/beta first (the normal path), then the pre-2026-10-14 stable layout.
    inline constexpr Layout kKnownLayouts[] = {
        { 0x10, 0x18 },
        { 0x08, 0x10 },
    };
    inline constexpr int kKnownLayoutCount = static_cast<int>(sizeof(kKnownLayouts) / sizeof(kKnownLayouts[0]));
    static_assert(kKnownLayouts[0].sizeOffset == kKnownLayouts[0].dataOffset + sizeof(void*));
    static_assert(kKnownLayouts[1].sizeOffset == kKnownLayouts[1].dataOffset + sizeof(void*));
    static_assert(kKnownLayouts[1].dataOffset + 8 == kKnownLayouts[0].dataOffset);
    static_assert(kKnownLayouts[0].sizeOffset + sizeof(uint32_t) <= 0x20);

    inline constexpr uint32_t kMaxPacketBytes = 64u * 1024u * 1024u;

    struct Fields {
        uint8_t* data = nullptr;
        uint32_t size = 0;
        explicit operator bool() const { return data != nullptr; }
    };

    inline bool PlausiblePtr(const void* p) {
        const uintptr_t a = reinterpret_cast<uintptr_t>(p);
        return a >= 0x10000 && a < 0x0000800000000000ULL && (a & (alignof(void*) - 1)) == 0;
    }

    // VirtualQuery never faults on a bad candidate address. This is only needed while
    // probing, before a layout has been accepted.
    inline bool ReadableRange(const void* p, uint32_t size) {
        if (!p || size == 0) return false;
        const uintptr_t begin = reinterpret_cast<uintptr_t>(p);
        if (begin + size < begin) return false;
        const uintptr_t end = begin + size;
        uintptr_t cursor = begin;
        MEMORY_BASIC_INFORMATION mbi{};
        while (cursor < end) {
            if (VirtualQuery(reinterpret_cast<LPCVOID>(cursor), &mbi, sizeof(mbi)) == 0) return false;
            if (mbi.State != MEM_COMMIT || (mbi.Protect & (PAGE_GUARD | PAGE_NOACCESS)) != 0) return false;
            switch (mbi.Protect & 0xFF) {
            case PAGE_READONLY: case PAGE_READWRITE: case PAGE_WRITECOPY:
            case PAGE_EXECUTE_READ: case PAGE_EXECUTE_READWRITE: case PAGE_EXECUTE_WRITECOPY:
                break;
            default:
                return false;
            }
            const uintptr_t regionBase = reinterpret_cast<uintptr_t>(mbi.BaseAddress);
            const uintptr_t regionEnd = regionBase + mbi.RegionSize;
            if (regionEnd <= cursor) return false;
            cursor = regionEnd;
        }
        return true;
    }

    inline bool LooksLikeProtoFrame(const uint8_t* data, uint32_t size) {
        if (!PlausiblePtr(data) || size < sizeof(MsgHdr) || size > kMaxPacketBytes) return false;
        if (!ReadableRange(data, size)) return false;
        MsgHdr hdr{};
        std::memcpy(&hdr, data, sizeof(hdr));
        if ((static_cast<uint32_t>(hdr.eMsg) & kMsgHdrProtoFlag) == 0) return false;
        const uint32_t bodyOffset = static_cast<uint32_t>(sizeof(MsgHdr)) + hdr.headerLength;
        return hdr.headerLength <= size - sizeof(MsgHdr) && bodyOffset <= size;
    }

    // Try every known layout without touching global state. Returns its index or -1.
    inline int DetectLayout(const void* packet, Fields& out) {
        if (!packet) return -1;
        const auto* bytes = static_cast<const uint8_t*>(packet);
        for (int i = 0; i < kKnownLayoutCount; ++i) {
            const Layout& layout = kKnownLayouts[i];
            Fields candidate{};
            std::memcpy(&candidate.data, bytes + layout.dataOffset, sizeof(candidate.data));
            std::memcpy(&candidate.size, bytes + layout.sizeOffset, sizeof(candidate.size));
            if (!LooksLikeProtoFrame(candidate.data, candidate.size)) continue;
            out = candidate;
            return i;
        }
        return -1;
    }

    inline std::atomic<int> g_layout{ -1 };

    inline Fields Read(const CNetPacket* packet) {
        if (!packet) return {};
        int index = g_layout.load(std::memory_order_acquire);
        if (index < 0) {
            Fields detected{};
            index = DetectLayout(packet, detected);
            if (index < 0) return {};
            g_layout.store(index, std::memory_order_release);
            return detected;
        }
        const Layout& layout = kKnownLayouts[index];
        const auto* bytes = reinterpret_cast<const uint8_t*>(packet);
        Fields fields{};
        std::memcpy(&fields.data, bytes + layout.dataOffset, sizeof(fields.data));
        std::memcpy(&fields.size, bytes + layout.sizeOffset, sizeof(fields.size));
        return fields;
    }

    // Only valid after Read() accepted a layout for this packet.
    inline bool Set(CNetPacket* packet, uint8_t* data, uint32_t size) {
        const int index = g_layout.load(std::memory_order_acquire);
        if (!packet || data == nullptr || index < 0) return false;
        auto* bytes = reinterpret_cast<uint8_t*>(packet);
        const Layout& layout = kKnownLayouts[index];
        std::memcpy(bytes + layout.dataOffset, &data, sizeof(data));
        std::memcpy(bytes + layout.sizeOffset, &size, sizeof(size));
        return true;
    }

    inline int ActiveLayoutIndex() { return g_layout.load(std::memory_order_acquire); }

    inline void ResetForTesting() { g_layout.store(-1, std::memory_order_release); }
}
