#pragma once

#include <cstdint>

namespace SteamUiPolicy {
    // 假授权 DLC 没有真实购买时间。Steam 会把 PurchasedTime 当作 DLC 的
    // rtPurchaseDate，最近 14 天内的时间会让 AppDetails 反复展示“新 DLC 已添加”。
    // 用固定的旧时间避开该判定，同时避免省略字段时被前端当成无效数值。
    inline constexpr uint32_t kFakeDlcPurchaseTime = 946684800u; // 2000-01-01 UTC

    inline bool IsDlc(uint32_t protoAppType, uint32_t appId, uint32_t parentAppId) {
        constexpr uint32_t kAppIdInvalid = 0xFFFFFFFFu;
        const bool validParent = parentAppId != 0 && parentAppId != kAppIdInvalid && parentAppId != appId;
        return (protoAppType & 32u) != 0 || validParent;
    }

    inline uint32_t FakePurchasedTime(uint32_t luaFileTime, uint32_t protoAppType,
                                      uint32_t appId, uint32_t parentAppId) {
        return IsDlc(protoAppType, appId, parentAppId) ? kFakeDlcPurchaseTime : luaFileTime;
    }
}
