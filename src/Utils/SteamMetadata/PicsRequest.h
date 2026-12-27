#pragma once

#include "steam_messages.pb.h"

#include <cstdint>
#include <utility>
#include <vector>

namespace PicsRequest {
    using ConfiguredApp = std::pair<uint32_t, uint64_t>;

    // 把 Lua 已配置的 ID 补进原生 PICS 请求（带 token），不另发一帧，
    // 原 job/sequence/packages/single_response/meta_data_only 全部保留。
    // 不强制完整数据：实测把 101+ 个 App 的 meta 请求改成完整数据会让原生
    // UpdatesJob 超时并退避约 20 秒；保留 meta_data_only 时原生自行 HTTP 拉取。
    // 返回 false 表示请求无需改动，调用方必须继续发送原包。
    inline bool Amend(CMsgClientPICSProductInfoRequest& request,
                      const std::vector<ConfiguredApp>& configured)
    {
        if (configured.empty())
            return false;

        auto amended = request;
        bool changed = false;
        bool hasConfigured = false;
        for (const auto& [appId, token] : configured)
        {
            if (!appId)
                continue;

            CMsgClientPICSProductInfoRequest::AppInfo* existing = nullptr;
            for (auto& app : *amended.mutable_apps())
            {
                if (app.appid() == appId)
                {
                    existing = &app;
                    break;
                }
            }

            if (existing)
            {
                hasConfigured = true;
                if (token && (!existing->has_access_token() || !existing->access_token()))
                {
                    existing->set_access_token(token);
                    changed = true;
                }
                continue;
            }

            auto* app = amended.add_apps();
            app->set_appid(appId);
            if (token)
                app->set_access_token(token);
            changed = true;
            hasConfigured = true;
        }

        if (!hasConfigured || !changed)
            return false;
        request.Swap(&amended);
        return true;
    }
}
