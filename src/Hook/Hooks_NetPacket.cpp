#include "Hooks_NetPacket.h"
#include "Utils/SteamMetadata/ManifestClient.h"
#include "Utils/Config/Config.h"
#include "Hooks_Misc.h"
#include "Hooks_FamilyBypass.h"
#include "FamilyStopAckPolicy.h"
#include "Hooks_Package.h"
#include "Hooks_SteamUI.h"
#include "HookMacros.h"
#include "dllmain.h"
#include "Steam/NetPacket.h"
#include "Utils/SteamMetadata/PicsRequest.h"
#include "Utils/Tickets/AppTicket.h"
#include "Utils/Tickets/LegacyCDKey.h"
#include "Utils/Tickets/EticketClient.h"
#include "Utils/Support/FnvHash.h"
#include "Utils/CloudRedirect/CloudRedirectHost.h"
#include "Utils/CloudRedirect/CloudRedirectPolicy.h"
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <format>
#include <fstream>
#include <string>
#include <future>
#include <mutex>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "steam_messages.pb.h"

// ════════════════════════════════════════════════════════════════
//  Shared infrastructure
// ════════════════════════════════════════════════════════════════
namespace {

    constexpr uint32 kMaxBodySize   = 65536;
    constexpr uint32 kMaxHdrSize    = 1024;
    constexpr uint32 kMaxPacketSize = 8 + kMaxHdrSize + kMaxBodySize;
    constexpr int    kPacketPoolSize = 8;

    // ── Incoming (RecvPkt) packet pool ─────────────────────
    uint8  g_NewBody[kMaxBodySize];
    uint32 g_cbNewBody   = 0;
    uint8  g_NewHdr[kMaxHdrSize];
    uint32 g_cbNewHdr    = 0;
    bool   g_NeedReplaceBody = false;
    bool   g_NeedReplaceHdr  = false;
    bool   g_ResizedInPlace = false;
    uint32 g_NewBodySize    = 0;
    uint8  g_RecvPacketPool[kPacketPoolSize][kMaxPacketSize];
    int    g_RecvPacketPoolIdx = 0;

    // ── Outgoing (BBuildAndAsyncSendFrame) — same pattern ───────
    uint8  g_SendNewBody[kMaxBodySize];
    uint32 g_cbSendNewBody = 0;
    bool   g_NeedReplaceSend = false;
    bool   g_SuppressSend    = false;   // drop the outbound frame entirely (cloud RPC answered locally)
    uint8  g_SendPacketPool[kPacketPoolSize][kMaxPacketSize];
    int    g_SendPacketPoolIdx = 0;

    // Last logon/logoff response on the receive path. Unknown until Steam tells us.
    std::atomic<int> g_loginState{ static_cast<int>(Hooks_NetPacket::LoginState::Unknown) };

    // ── EMsg -> name lookup  ─────────────────────────
    RESOLVE_FUNC(PchMsgNameFromEMsg, char*, EMsg eMsg);
    inline const char* MsgName(EMsg eMsg) {
        if (oPchMsgNameFromEMsg) return oPchMsgNameFromEMsg(eMsg);
        return "?";
    }


    // ── Packet layout ──────────────────────────────────────────

    // 数据指针来自 Steam（发送侧是调用参数；接收侧来自 CNetPacket 的字段，而该结构体的
    // 布局会随客户端版本变化），所以这里的门槛必须是「可读」而不只是「非空」：
    // 2026-10-14 稳定版把 CNetPacket.m_pubData 推到 +0x10，旧布局在 +0x08 读到的
    // 0xFFFFFFFF 一路当指针解引用，Steam 启动 5 秒即崩（原崩溃点见下方 UnpackRaw）。
    inline bool PlausiblePtr(const void* p)
    {
        const uintptr_t a = reinterpret_cast<uintptr_t>(p);
        return a >= 0x10000 && a < 0x0000800000000000ULL;
    }

    void WarnUnknownPacketLayout()
    {
        static std::atomic<bool> warned{ false };
        if (warned.exchange(true)) return;
        LOG_WARN("RecvPkt: CNetPacket 布局不在已知候选内（+0x10/+0x18 与 +0x08/+0x10 均未通过校验）；"
                 "已跳过该帧的修改，原样交给 Steam");
    }

    inline bool UnpackRaw(const uint8* data, uint32 size,
                          EMsg& eMsg, const uint8*& pHdr, uint32& cbHdr,
                          const uint8*& pBody, uint32& cbBody,
                          const char* origin)
    {
        if (data && !PlausiblePtr(data)) {
            // 一次性告警：同类事故以后以「忽略这一帧 + 一行日志」收场，而不是把 Steam 带走
            static bool warned = false;
            if (!warned) {
                warned = true;
                LOG_WARN("UnpackRaw: 非法数据指针 0x{:X} size={} origin={}；已忽略该帧"
                         "（CNetPacket 或钩子参数布局可能再次发生变化）",
                         static_cast<uint64>(reinterpret_cast<uintptr_t>(data)), size,
                         origin ? origin : "?");
            }
        }
        if (!data || !PlausiblePtr(data) || size < sizeof(MsgHdr)) {
        fail:
            eMsg = static_cast<EMsg>(0);
            cbHdr = 0;
            pHdr = nullptr;
            pBody = nullptr;
            cbBody = 0;
            return false;
        }
        const MsgHdr* hdr = reinterpret_cast<const MsgHdr*>(data);
        if (!(hdr->eMsg & kMsgHdrProtoFlag)) goto fail;

        eMsg  = static_cast<EMsg>(hdr->eMsg & ~kMsgHdrProtoFlag);
        cbHdr = hdr->headerLength;
        // 减法比较：cbHdr 由对端给出，sizeof(MsgHdr) + cbHdr 会在 uint32 上回绕，
        // 回绕后的小值能骗过 `off > size`，而下游仍按原始 cbHdr 解析 header（越界读）。
        if (cbHdr > size - sizeof(MsgHdr)) goto fail;
        const uint32 off = static_cast<uint32>(sizeof(MsgHdr)) + cbHdr;
        pHdr   = data + sizeof(MsgHdr);
        pBody  = data + off;
        cbBody = size - off;
        return true;
    }

    // ── Incoming: replace header and/or body (ring-buffer pool) ──
    inline void ReplaceRecvPacket(CNetPacket* p,
                                  const uint8* pNewHdr, uint32 cbNewHdr,
                                  const uint8* pNewBody, uint32 cbNewBody)
    {
        const NetPkt::Fields fields = NetPkt::Read(p);
        if (!fields) return;
        uint32 newSize = sizeof(MsgHdr) + cbNewHdr + cbNewBody;
        if (newSize > sizeof(g_RecvPacketPool[0])) return;

        uint8* buf = g_RecvPacketPool[g_RecvPacketPoolIdx];
        const MsgHdr* orig = reinterpret_cast<const MsgHdr*>(fields.data);
        MsgHdr* out = reinterpret_cast<MsgHdr*>(buf);
        out->eMsg         = orig->eMsg;
        out->headerLength = cbNewHdr;
        memcpy(buf + sizeof(MsgHdr), pNewHdr, cbNewHdr);
        if (cbNewBody)
            memcpy(buf + sizeof(MsgHdr) + cbNewHdr, pNewBody, cbNewBody);
        NetPkt::Set(p, buf, newSize);

        g_RecvPacketPoolIdx = (g_RecvPacketPoolIdx + 1) % kPacketPoolSize;
    }

    // ── Outgoing: assemble modified packet (ring-buffer pool) ────
    inline uint8* ReplaceSendPacket(const uint8* pubData,
                                    uint32 cbHdr, const uint8* pHdr,
                                    const uint8* pNewBody, uint32 cbNewBody,
                                    uint32* pNewSize)
    {
        *pNewSize = sizeof(MsgHdr) + cbHdr + cbNewBody;
        if (*pNewSize > sizeof(g_SendPacketPool[0])) return nullptr;

        uint8* buf = g_SendPacketPool[g_SendPacketPoolIdx];
        const MsgHdr* orig = reinterpret_cast<const MsgHdr*>(pubData);
        MsgHdr* out = reinterpret_cast<MsgHdr*>(buf);
        out->eMsg         = orig->eMsg;
        out->headerLength = cbHdr;
        memcpy(buf + sizeof(MsgHdr), pHdr, cbHdr);
        memcpy(buf + sizeof(MsgHdr) + cbHdr, pNewBody, cbNewBody);
        g_SendPacketPoolIdx = (g_SendPacketPoolIdx + 1) % kPacketPoolSize;
        return buf;
    }

    // ── Hash constants for target_job_name dispatch ─────────────
    constexpr uint32 HASH_JOB_NotifyRunningApps = Fnv1aHash("FamilyGroupsClient.NotifyRunningApps#1");
    constexpr uint32 HASH_JOB_GetUserStats = Fnv1aHash("Player.GetUserStats#1");
    constexpr uint32 HASH_JOB_ClientGetLastPlayedTimes = Fnv1aHash("Player.ClientGetLastPlayedTimes#1");
    constexpr uint32 HASH_JOB_GetManifestRequestCode = Fnv1aHash("ContentServerDirectory.GetManifestRequestCode#1");
    // Master-server查询族（服务器浏览器）：body 结构不在我们的 IDL 里，见 HandleSend_GameServersJob。
    constexpr uint32 HASH_JOB_GameServersMasterQuery = Fnv1aHash("GameServers.MasterServerQuery#1");
    constexpr uint32 HASH_JOB_GameServersRepository  = Fnv1aHash("GameServers.Repository#1");
    constexpr uint32 HASH_JOB_GameServersFriends     = Fnv1aHash("GameServers.FriendsQuery#1");
    constexpr uint32 HASH_JOB_GameServersPingReply   = Fnv1aHash("GameServers.ReportServerPingReply#1");

} // anonymous namespace


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_AccessToken
//
//  Outgoing: CMsgClientPICSProductInfoRequest (eMsg 8903)
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_AccessToken {

    bool HandleSend(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientPICSProductInfoRequest req;
        if (!req.ParseFromArray(pBody, cbBody)) {
            LOG_PICS_WARN("Failed to ParseFromArray CMsgClientPICSProductInfoRequest");
            return false;
        }
        LOG_PICS_DEBUG("CMsgClientPICSProductInfoRequest original body:\n{}", req.DebugString());

        const std::vector<AppId_t> configuredIds = LuaConfig::GetAllDepotIds();
        std::vector<PicsRequest::ConfiguredApp> configured;
        configured.reserve(configuredIds.size());
        for (AppId_t appId : configuredIds)
            configured.emplace_back(appId, LuaConfig::GetAccessToken(appId));

        const int originalApps = req.apps_size();
        if (!PicsRequest::Amend(req, configured))
        {
            LOG_PICS_TRACE("CMsgClientPICSProductInfoRequest: no change needed, skip");
            return false;
        }

        const size_t bodySize = req.ByteSizeLong();
        if (bodySize > kMaxBodySize)
        {
            LOG_PICS_WARN("Amended PICS request exceeds body limit: bytes={}", bodySize);
            return false;
        }
        if (!req.SerializeToArray(g_SendNewBody, kMaxBodySize))
        {
            LOG_PICS_WARN("Failed to encode amended PICS request");
            return false;
        }
        g_cbSendNewBody = static_cast<uint32>(bodySize);
        LOG_PICS_INFO("PICS request amended: apps {} -> {}, configured={}, meta_data_only={}, bytes={}",
                      originalApps, req.apps_size(), configuredIds.size(),
                      req.meta_data_only(), bodySize);
        LOG_PICS_DEBUG("CMsgClientPICSProductInfoRequest amended body:\n{}", req.DebugString());
        return true;
    }

    // 8904 在本钩子里先于 Steam 原生处理执行：这里只记录分类、唤醒等待者。
    // 真正可用的 appinfo 由本地缓存观测（GetOrAddAppData / 名称查询）确认后才入队。
    void HandleRecv(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientPICSProductInfoResponse response;
        if (!response.ParseFromArray(pBody, static_cast<int>(cbBody)))
        {
            LOG_PICS_WARN("Failed to parse PICS product-info response eMsg=8904 (body={} bytes)", cbBody);
            return;
        }

        std::vector<AppId_t> unresolved;
        for (const auto& app : response.apps())
        {
            if (!app.has_appid()) continue;
            const AppId_t appId = app.appid();
            if (!LuaConfig::HasDepot(appId, false)) continue;
            // 已有 appinfo 或已明确为 depot 的不重复入队；其余先保留待处理状态，
            // 原生解析并写入缓存后由 GetOrAddAppData 观测重新排队。
            if (!Hooks_Misc::IsAppInfoId(appId) && !Hooks_Misc::IsDepotOnlyId(appId) &&
                std::find(unresolved.begin(), unresolved.end(), appId) == unresolved.end())
                unresolved.push_back(appId);
        }
        if (!unresolved.empty())
            Hooks_SteamUI::QueueAdditions(unresolved);
        const size_t unresolvedApps = unresolved.size();

        size_t newlyUnknown = 0;
        for (AppId_t appId : response.unknown_appids())
        {
            if (!LuaConfig::HasDepot(appId, false)) continue;
            if (Hooks_Misc::MarkPicsDepotOnly(appId)) ++newlyUnknown;
            Hooks_SteamUI::CancelRemoval(appId);
        }

        if (unresolvedApps || newlyUnknown)
            LOG_PICS_INFO("PICS response 8904: apps={}, unknown_appids={}, meta_data_only={}, response_pending={}, unresolved configured apps={}, newly classified depots={}",
                          response.apps_size(), response.unknown_appids_size(),
                          response.meta_data_only(), response.response_pending(),
                          unresolvedApps, newlyUnknown);
        else
            LOG_PICS_DEBUG("PICS response 8904: apps={}, unknown_appids={}, meta_data_only={}, response_pending={}",
                           response.apps_size(), response.unknown_appids_size(),
                           response.meta_data_only(), response.response_pending());
    }

} // namespace Hooks_NetPacket_AccessToken
// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_UserStats
//
//  Outgoing: CPlayer_GetUserStats_Request  (eMsg 151 -> target: Player.GetUserStats#1)
//            CMsgClientGetUserStats        (eMsg 818)
//  Incoming: CPlayer_GetUserStats_Response (eMsg 147 ← target: Player.GetUserStats#1)
//            CMsgClientGetUserStatsResponse(eMsg 819)
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_UserStats {

    // jobid_source -> appid mapping (eMsg 151 request -> eMsg 147 response)
    std::unordered_map<uint64, AppId_t> g_JobIdToAppId;

    // ── Send: CPlayer_GetUserStats_Request (eMsg 151) ──────────
    bool HandleSend_GetUserStats(const uint8* pBody, uint32 cbBody,
                                 const uint8* pHdr, uint32 cbHdr)
    {

        CPlayer_GetUserStats_Request req;
        if (!req.ParseFromArray(pBody, cbBody)) {
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats request: failed to ParseFromArray");
            return false;
        }
        if (!req.has_appid()) {
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats request: missing appid");
            return false;
        }

        LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats request: original body:\n{}", req.DebugString());

        AppId_t appId = req.appid();
        bool hasShaSchema = req.has_sha_schema() && !req.sha_schema().empty();

        if (hasShaSchema) {
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats request: sha_schema is present, do not spoof");
            return false;
        }
        if (!LuaConfig::HasDepot(appId)) {
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats request: appid={} is not in addappid", appId);
            return false;
        }

        // Save jobid_source -> appid for the response handler
        CMsgProtoBufHeader hdr;
        if (hdr.ParseFromArray(pHdr, cbHdr) && hdr.has_jobid_source()) {
            uint64 jobId = hdr.jobid_source();
            g_JobIdToAppId[jobId] = appId;
            LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats request: stored jobid={} -> appid={}", jobId, appId);
        }

        uint64_t newSteamId = LuaConfig::GetStatSteamId(appId);
        req.set_steamid(newSteamId);

        g_cbSendNewBody = static_cast<uint32>(req.ByteSizeLong());
        if (!req.SerializeToArray(g_SendNewBody, kMaxBodySize)) {
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats request: failed to encode");
            return false;
        }

        LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats request: modified body:\n{}", req.DebugString());
        return true;
    }

    // ── Recv: CPlayer_GetUserStats_Response (eMsg 147) ─────────
    //     Header: set eresult=OK.  Body: strip stats (field 4).
    void HandleRecv_GetUserStatsResponse(const uint8* pHdr, uint32 cbHdr,
                                    const uint8* pBody, uint32 cbBody)
    {
        // Header: set eresult=OK
        CMsgProtoBufHeader hdrMsg;
        if (!hdrMsg.ParseFromArray(pHdr, cbHdr)){
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats response: failed to ParseFromArray original header");
            return;
        }
        LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats response: original header:\n{}", hdrMsg.DebugString());

        // Look up appid via jobid_target -> jobid_source match
        AppId_t appId = 0;
        bool hasAppId = false;
        if (hdrMsg.has_jobid_target()) {
            uint64 jobId = hdrMsg.jobid_target();
            auto it = g_JobIdToAppId.find(jobId);
            if (it != g_JobIdToAppId.end()) {
                appId = it->second;
                hasAppId = true;
                LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats response: matched jobid={} -> appid={}", jobId, appId);
                g_JobIdToAppId.erase(it);
            }
        }

        hdrMsg.set_eresult(static_cast<int32_t>(k_EResultOK));
        g_cbNewHdr = static_cast<uint32>(hdrMsg.ByteSizeLong());
        if (g_cbNewHdr > kMaxHdrSize || !hdrMsg.SerializeToArray(g_NewHdr, kMaxHdrSize))
            return;
        LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats response: modified header:\n{}", hdrMsg.DebugString());
        g_NeedReplaceHdr = true;

        // Body: strip stats (only if appid was matched and is in our config)
        CPlayer_GetUserStats_Response resp;
        if (!resp.ParseFromArray(pBody, cbBody)){
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats response: failed to ParseFromArray original response");
            return;
        }
        LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats response: original body:\n{}", resp.DebugString());

        if (!hasAppId || !LuaConfig::HasDepot(appId)) {
            LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats response: no appid match, skip body strip");
            return;
        }

        resp.clear_stats();
        g_NewBodySize = static_cast<uint32>(resp.ByteSizeLong());
        if (!resp.SerializeToArray(const_cast<uint8*>(pBody), cbBody)){
            LOG_ACHIEVEMENT_WARN("Player::GetUserStats response: failed to SerializeToArray modified response");
            return;
        }
        g_ResizedInPlace = true;

        LOG_ACHIEVEMENT_DEBUG("Player::GetUserStats response: modified body:\n{}", resp.DebugString());
    }

    // ── Send: CMsgClientGetUserStats (eMsg 818) ────────────────
    bool HandleSend_ClientGetUserStats(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientGetUserStats req;
        if (!req.ParseFromArray(pBody, cbBody)) {
            LOG_ACHIEVEMENT_WARN("ClientGetUserStats request: failed to ParseFromArray");
            return false;
        }
        LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats request: original body:\n{}", req.DebugString());

        if (!req.has_game_id()) {
            LOG_ACHIEVEMENT_WARN("ClientGetUserStats request: missing game_id");
            return false;
        }
        AppId_t appId = static_cast<AppId_t>(req.game_id());
        if (!LuaConfig::HasDepot(appId)) {
            LOG_ACHIEVEMENT_WARN("ClientGetUserStats request: appid={} is not in addappid", appId);
            return false;
        }
        if (req.schema_local_version() != -1) {
            req.set_schema_local_version(-1);
            LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats request: forced schema_local_version to -1");
        }

        uint64_t newSteamId = LuaConfig::GetStatSteamId(appId);
        req.set_steam_id_for_user(newSteamId);

        g_cbSendNewBody = static_cast<uint32>(req.ByteSizeLong());
        if (!req.SerializeToArray(g_SendNewBody, kMaxBodySize)) {
            LOG_ACHIEVEMENT_WARN("ClientGetUserStats request: failed to SerializeToArray");
            return false;
        }

        LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats request: modified body:\n{}", req.DebugString());
        return true;
    }

    // ── Recv: CMsgClientGetUserStatsResponse (eMsg 819) ────────
    //     Clear donor stats, overlay CR achievements, patch eresult->OK.
    bool HandleRecv_ClientGetUserStatsResponse(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientGetUserStatsResponse resp;
        if (!resp.ParseFromArray(pBody, cbBody))
            return false;
        LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats response: original body:\n{}", resp.DebugString());
        if(!resp.has_game_id() || !LuaConfig::HasDepot(static_cast<AppId_t>(resp.game_id()))) {
            LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats response: no modification needed");
            return false;
        }
        resp.clear_stats();
        resp.clear_achievement_blocks();
        resp.set_eresult(1);  // k_EResultOK

        // Overlay CR's cloud-synced achievement state
        const auto appId = static_cast<uint32_t>(resp.game_id());
        CloudRedirectHost::AchievementBlock blocks[64];
        uint32_t n = CloudRedirectHost::GetAchievements(appId, blocks, 64);
        if (n > 0) {
            uint32_t crc = 0;
            for (uint32_t i = 0; i < n; i++) {
                auto* s = resp.add_stats();
                s->set_stat_id(blocks[i].statId);
                s->set_stat_value(blocks[i].bits);
                auto* ab = resp.add_achievement_blocks();
                ab->set_achievement_id(blocks[i].statId);
                for (uint32_t bit = 0; bit < 32; bit++)
                    ab->add_unlock_time(blocks[i].unlockTimes[bit]);
                crc ^= blocks[i].bits ^ blocks[i].statId;
            }
            resp.set_crc_stats(crc);
            LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats response: injected {} CR achievement blocks for app {}", n, appId);
        } else {
            LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats response: cleared stats/achievements (no CR data for app {})", appId);
        }

        auto newSize = resp.ByteSizeLong();
        if (newSize > sizeof(g_NewBody)) {
            LOG_ACHIEVEMENT_WARN("ClientGetUserStats response: modified message too large ({} bytes)", newSize);
            return false;
        }
        if (!resp.SerializeToArray(g_NewBody, sizeof(g_NewBody)))
            return false;

        g_cbNewBody = static_cast<uint32>(newSize);
        g_NeedReplaceBody = true;
        LOG_ACHIEVEMENT_DEBUG("ClientGetUserStats response: modified body:\n{}", resp.DebugString());
        return true;
    }

} // namespace Hooks_NetPacket_UserStats


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_Playtime
//
//  Incoming: CPlayer_GetLastPlayedTimes_Response (eMsg 147, target job name
//  Player.ClientGetLastPlayedTimes#1). Merge CR_GetPlaytime() into the official
//  response so unowned Lua games show their cloud-backed playtime in the
//  library. Officially owned / family-shared games are never touched.
//
//  This is deliberately host-side: CR 2.7.0 also has a slot5 hook for this RPC,
//  but it only fires when that vtable path is taken; the RecvPkt merge keeps
//  working on the normal 147 path and is idempotent for an app already present
//  in games[] (updates in place, never appends a duplicate appid).
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_Playtime {

    void HandleRecv_ClientGetLastPlayedTimesResponse(const uint8* pBody, uint32 cbBody)
    {
        if (!CloudRedirectHost::IsActive()) return;

        CPlayer_GetLastPlayedTimes_Response resp;
        if (!resp.ParseFromArray(pBody, cbBody)) {
            LOG_NETPACKET_WARN("Player::ClientGetLastPlayedTimes response: failed to ParseFromArray");
            return;
        }

        // Existing games are updated in place. Collect the pointers first and
        // only call add_games() in a second pass, so no earlier Game* can be
        // invalidated by a repeated-field growth.
        std::unordered_map<int32_t, CPlayer_GetLastPlayedTimes_Response::Game*> existing;
        existing.reserve(static_cast<size_t>(resp.games_size()));
        for (int i = 0; i < resp.games_size(); ++i)
            existing[resp.games(i).appid()] = resp.mutable_games(i);

        const std::vector<uint32_t> candidates = CloudRedirectHost::GetRedirectedAppIds();
        const auto updates = CloudRedirectPolicy::PlanPlaytimeMerge(
            candidates,
            [](uint32_t appId) { return Hooks_Package::HasValidLicense(appId); },
            [&existing](uint32_t appId) {
                return existing.find(static_cast<int32_t>(appId)) != existing.end();
            },
            [](uint32_t appId, CloudRedirectPolicy::PlaytimeInfo* out) {
                return CloudRedirectHost::GetPlaytime(appId, out);
            });
        if (updates.empty()) return;

        auto apply = [](CPlayer_GetLastPlayedTimes_Response::Game* game,
                        const CloudRedirectPolicy::PlaytimeUpdate& update) {
            const auto& pt = update.info;
            game->set_appid(static_cast<int32_t>(update.appId));
            game->set_last_playtime(pt.lastPlayedTime);
            game->set_playtime_2weeks(static_cast<int32_t>(pt.minutesLastTwoWeeks));
            game->set_playtime_forever(static_cast<int32_t>(pt.minutesForever));
            if (pt.playtimeWindows) game->set_playtime_windows_forever(static_cast<int32_t>(pt.playtimeWindows));
            if (pt.playtimeMac)     game->set_playtime_mac_forever(static_cast<int32_t>(pt.playtimeMac));
            if (pt.playtimeLinux)   game->set_playtime_linux_forever(static_cast<int32_t>(pt.playtimeLinux));
        };

        uint32_t updated = 0;
        uint32_t added = 0;
        for (const auto& update : updates) {
            if (!update.existing) continue;
            auto* game = existing[static_cast<int32_t>(update.appId)];
            apply(game, update);
            ++updated;
            LOG_NETPACKET_DEBUG("Player::ClientGetLastPlayedTimes response: updated appid={} (forever={}m, last={})",
                                 update.appId, update.info.minutesForever, update.info.lastPlayedTime);
        }
        for (const auto& update : updates) {
            if (update.existing) continue;
            apply(resp.add_games(), update);
            ++added;
            LOG_NETPACKET_DEBUG("Player::ClientGetLastPlayedTimes response: added appid={} (forever={}m, last={})",
                                 update.appId, update.info.minutesForever, update.info.lastPlayedTime);
        }

        const size_t newSize = resp.ByteSizeLong();
        if (newSize > sizeof(g_NewBody)) {
            LOG_NETPACKET_WARN("Player::ClientGetLastPlayedTimes response: merged body too large ({} bytes)",
                               newSize);
            return;
        }
        if (!resp.SerializeToArray(g_NewBody, static_cast<int>(sizeof(g_NewBody)))) {
            LOG_NETPACKET_WARN("Player::ClientGetLastPlayedTimes response: failed to SerializeToArray merged body");
            return;
        }
        g_cbNewBody = static_cast<uint32>(newSize);
        g_NeedReplaceBody = true;
        LOG_NETPACKET_INFO("Player::ClientGetLastPlayedTimes response: merged {} playtime app(s) ({} updated, {} added)",
                           updates.size(), updated, added);
    }

} // namespace Hooks_NetPacket_Playtime


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_ETicket
//
//  Incoming: CMsgClientRequestEncryptedAppTicketResponse (eMsg 5527)
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_ETicket {

    void HandleEncryptedAppTicketResponse(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientRequestEncryptedAppTicketResponse resp;
        if (!resp.ParseFromArray(pBody, cbBody)) {
            LOG_NETPACKET_WARN("ClientRequestEncryptedAppTicketResponse: failed to ParseFromArray");
            return;
        }
        LOG_NETPACKET_DEBUG("ClientRequestEncryptedAppTicketResponse: original body:\n{}", resp.DebugString());

        if (resp.eresult() == k_EResultOK) return;
        if (!LuaConfig::HasDepot(resp.app_id())) return;

        auto ticket = AppTicket::GetEncryptedTicketFromCredentialStore(resp.app_id());
        if (ticket.empty()) return;

        if (!resp.mutable_encrypted_app_ticket()->ParseFromArray(
                ticket.data(), static_cast<int>(ticket.size()))) {
            LOG_NETPACKET_WARN("ClientRequestEncryptedAppTicketResponse: failed to ParseFromArray EncryptedAppTicket");
            return;
        }

        resp.set_eresult(k_EResultOK);

        auto encSize = resp.ByteSizeLong();
        if (encSize > sizeof(g_NewBody)) {
            LOG_NETPACKET_WARN("ClientRequestEncryptedAppTicketResponse: modified message too large");
            return;
        }
        if (!resp.SerializeToArray(g_NewBody, sizeof(g_NewBody))) {
            LOG_NETPACKET_WARN("ClientRequestEncryptedAppTicketResponse: failed to SerializeToArray modified response");
            return;
        }

        LOG_NETPACKET_DEBUG("ClientRequestEncryptedAppTicketResponse: modified body:\n{}", resp.DebugString());

        g_cbNewBody = static_cast<uint32>(encSize);
        g_NeedReplaceBody = true;
    }

} // namespace Hooks_NetPacket_ETicket


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_OwnershipTicket
//
//  Incoming: MsgClientGetAppOwnershipTicketResponse (eMsg 858).
//  Some Denuvo titles (e.g. Suicide Squad: KTJL) verify ownership via this
//  network message instead of the IPC GetAppOwnershipTicketExtendedData hook,
//  so OST's IPC ownership spoof never engages and the real (non-owning) account
//  leaks through -> 88500012. 858 is a legacy NON-protobuf message with no
//  schema in-tree and responses of varying size, so log the raw layout first;
//  the spoof (inject the owner's signed ticket from the credential store) is
//  wired once the exact field offsets are confirmed from a live capture.
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_OwnershipTicket {

    void HandleRecv(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientGetAppOwnershipTicketResponse resp;
        if (!resp.ParseFromArray(pBody, cbBody)) {
            LOG_NETPACKET_WARN("OwnershipTicketResponse[858]: failed to ParseFromArray (cbBody={})", cbBody);
            return;
        }

        // Steam already returned a valid ticket (account owns it) — leave it.
        // But this is the one moment a genuine (owned / family-shared) session exposes
        // a real Valve-signed ticket. Persist it into the credential store, otherwise
        // switching to another account leaves the store empty and the auth window has
        // nothing to serve but a forged ticket (88500000).
        // HasDepot 默认 checkOwned=true 会把 Steam 认自己拥有的 app 排掉（MarkOwned
        // 之后返回 false），真拥有账号启动反而不落票，与上面注释写的 genuine
        // (owned / family-shared) session 相反；传 false，只问「该 app 是否在 lua 里」。
        // 也不再用 HasValidLicense 复核：858 回 eresult==OK 本身就是服务端对「这条许可
        // 有效」的权威判定，本地两套集合只是它的影子，拿影子复核权威会误伤。
        if (resp.eresult() == k_EResultOK) {
            const bool tracked  = LuaConfig::HasDepot(resp.app_id(), false);
            const bool hasBytes = resp.has_ticket() && !resp.ticket().empty();
            if (hasBytes && tracked) {
                const std::vector<uint8_t> bytes(resp.ticket().begin(), resp.ticket().end());
                LOG_NETPACKET_INFO(
                    "OwnershipTicketResponse[858]: appid={} OK ticket {} bytes tracked={} HasValidLicense={} -> capturing",
                    resp.app_id(), bytes.size(), tracked, Hooks_Package::HasValidLicense(resp.app_id()));
                AppTicket::CaptureServerAppTicket(resp.app_id(), bytes);
            } else {
                LOG_NETPACKET_WARN(
                    "OwnershipTicketResponse[858]: appid={} OK but not captured (hasBytes={} tracked={})",
                    resp.app_id(), hasBytes, tracked);
            }
            return;
        }
        if (!LuaConfig::HasDepot(resp.app_id())) return;

        const int32 origEresult = resp.eresult();

        // Prefer the credential-store ticket when it is already valid: that
        // ensures GetAppOwnershipTicketExtendedData and the 858 response hand
        // Denuvo the identical bytes. Serving a different (backend-minted) ticket
        // here caused a cross-check mismatch → 012 even when the SteamID was the
        // same account. Only mint from the backend when the credential store has
        // no valid ticket (existingSteamId == 0).
        auto stored = AppTicket::GetAppOwnershipTicketFromCredentialStore(resp.app_id());
        const uint64_t existingSteamId = AppTicket::ExtractSteamIdFromTicketBytes(stored);

        std::vector<uint8_t> ticketBytes;
        if (existingSteamId != 0) {
            ticketBytes = std::move(stored);
        } else {
            auto minted = EticketClient::FetchOwnershipTicket(resp.app_id(), {}, 0);
            if (!minted) {
                // [本地补丁 2026-09-09] 无凭据库票、无铸造后端时，退到 IPC 同款 off-by-four
                // 伪造所有权票（app7 源票换 appid）。否则"所有权票更新"被 CM 拒（eresult=15）
                // → Steam 直接取消下载（failed to update ownership ticket），manifest 环节
                // 根本轮不到。与 Hooks_IPC_ISteamUser 的 ForgeOnly 路径行为对齐。
                AppTicket::AppOwnershipTicket forged{};
                if (!AppTicket::GetAppOwnershipTicket(resp.app_id(), forged,
                                                      AppTicket::AppTicketSource::ForgeOnly)) {
                    LOG_NETPACKET_WARN("OwnershipTicketResponse[858]: appid={} eresult={} but no owner ticket available",
                                       resp.app_id(), origEresult);
                    return;
                }
                ticketBytes = std::move(forged.data);
                LOG_NETPACKET_INFO("OwnershipTicketResponse[858]: appid={} forged ownership ticket (no store/backend)",
                                   resp.app_id());
            } else {
                ticketBytes = std::move(*minted);
            }
        }

        resp.set_ticket(ticketBytes.data(), ticketBytes.size());
        resp.set_eresult(k_EResultOK);

        const auto encSize = resp.ByteSizeLong();
        if (encSize > sizeof(g_NewBody)) {
            LOG_NETPACKET_WARN("OwnershipTicketResponse[858]: modified message too large ({})", encSize);
            return;
        }
        if (!resp.SerializeToArray(g_NewBody, sizeof(g_NewBody))) {
            LOG_NETPACKET_WARN("OwnershipTicketResponse[858]: failed to SerializeToArray");
            return;
        }

        g_cbNewBody = static_cast<uint32>(encSize);
        g_NeedReplaceBody = true;
        LOG_NETPACKET_INFO("OwnershipTicketResponse[858]: spoofed appid={} ticket_bytes={} (orig eresult={} -> OK)",
                           resp.app_id(), ticketBytes.size(), origEresult);
    }

} // namespace Hooks_NetPacket_OwnershipTicket


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_FamilySharing
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_FamilySharing {

    // 默认只观测、不改内容。名额占用、到期收回交给 Steam 原生规则。
    // 曾经只在这里丢锁库/停玩通知，实测服务端不认，倒计时后仍返回码 6 断线。
    // 现在仅在 [family] experimental_concurrent=true 时重开实验策略；它必须和
    // CheckAppOwnership/BIsSubscribedFromFamilySharing/出站 owner_id 改写配套，
    // 单独丢通知没有意义。默认关闭时这里仍是纯日志。

    void ObserveStopPlaying(const CMsgClientSharedLibraryStopPlaying& msg);

    void ClearInboundBody(const char* reason, uint32 cbBody)
    {
        g_cbNewBody = 0;
        g_NeedReplaceBody = true;
        LOG_NETPACKET_INFO("FamilyConcurrent: suppressed {} body ({} bytes)", reason, cbBody);
    }

    // 停玩通知里写着要停哪个 AppId、归属给谁、还剩多少秒，落盘便于排查。
    void LogStopPlaying(const uint8* pBody, uint32 cbBody)
    {
        CMsgClientSharedLibraryStopPlaying msg;
        if (!msg.ParseFromArray(pBody, cbBody)) {
            LOG_NETPACKET_WARN("FamilySharing: StopPlaying body unparsable ({} bytes)", cbBody);
            return;
        }

        // 正常一次只有一两条，这里仍然设上限：包由服务端给出，
        // 万一内容异常也不该让日志字符串无界膨胀。
        constexpr int kMaxLogged = 8;
        std::string detail;
        for (int i = 0; i < msg.stop_apps_size() && i < kMaxLogged; ++i) {
            const auto& app = msg.stop_apps(i);
            if (!detail.empty()) detail += ", ";
            detail += std::format("app_id={} owner_id={}",
                                  app.has_app_id() ? app.app_id() : 0,
                                  app.has_owner_id() ? app.owner_id() : 0);
        }
        if (msg.stop_apps_size() > kMaxLogged) {
            detail += std::format(", ...(+{})", msg.stop_apps_size() - kMaxLogged);
        }
        LOG_NETPACKET_INFO("FamilySharing: StopPlaying seconds_left={} stop_apps=[{}]",
                           msg.has_seconds_left() ? msg.seconds_left() : -1, detail);
        ObserveStopPlaying(msg);
    }

    // 运行列表只记录不修改，用于确认服务器对占用名额的判定。
    void LogRunningApps(const uint8* pBody, uint32 cbBody)
    {
        CFamilyGroupsClient_NotifyRunningApps_Notification notify;
        if (!notify.ParseFromArray(pBody, cbBody)) return;
        LOG_NETPACKET_DEBUG("FamilySharing: NotifyRunningApps (family_groupid {}, {} running apps)",
                            notify.family_groupid(), notify.running_apps_size());

        if (!Hooks_FamilyBypass::IsActive()) return;

        // Experimental policy: hide the whole running_apps list from the local client.
        // playing_members and the rest of the notification stay untouched.
        const int original = notify.running_apps_size();
        notify.clear_running_apps();
        const size_t encoded = notify.ByteSizeLong();
        if (encoded > kMaxBodySize ||
            !notify.SerializeToArray(g_NewBody, kMaxBodySize)) {
            LOG_NETPACKET_WARN("FamilyConcurrent: failed to encode NotifyRunningApps after clearing {} apps", original);
            return;
        }
        g_cbNewBody = static_cast<uint32>(encoded);
        g_NeedReplaceBody = true;
        LOG_NETPACKET_INFO("FamilyConcurrent: cleared NotifyRunningApps.running_apps ({} -> 0)", original);
    }

    // Shared by the normal WebSocket send path and the experimental UDP hook.
    // Only apps recorded by the ownership detour and not already reported as 0/1 change.
    bool ApplyOwnerOverrides(CMsgClientGamesPlayed& msg)
    {
        bool changed = false;
        for (int i = 0; i < msg.games_played_size(); ++i) {
            auto* game = msg.mutable_games_played(i);
            const AppId_t appId = static_cast<AppId_t>(game->game_id() & UINT32_MAX);
            if (!Hooks_FamilyBypass::IsUpgraded(appId)) continue;
            const AccountID_t reported = game->has_owner_id() ? game->owner_id() : 0;
            if (!Hooks_FamilyBypass::ShouldRewriteOwner(true, true, game->has_owner_id(), reported))
                continue;
            game->set_owner_id(1);
            changed = true;
            LOG_NETPACKET_INFO("FamilyConcurrent: GamesPlayed appid {} owner_id {} -> 1", appId, reported);
        }
        return changed;
    }

    // ── Experimental stop acknowledgement ─────────────────────────────
    // A sample-equivalent close of the concurrent-play loop: hide 9406 from
    // Steam, then tell the service (empty 5410) that this client stopped the
    // game while the local process keeps running. The acknowledgement is built
    // from a cloned GamesPlayed protocol header and sent through the original
    // transport function on a worker thread, never through this file's shared
    // send scratch buffers.

    enum class FamilySendTransport { WebSocket, Udp };

    struct FamilySendContext {
        FamilySendTransport transport = FamilySendTransport::WebSocket;
        void* object = nullptr;
        uintptr_t udpArg4 = 0;
        std::vector<uint8> protoHeader;
        uint64_t epoch = 0;
    };

    std::mutex g_guardMutex;
    std::condition_variable g_guardCv;
    FamilyStopAckPolicy::PendingAck g_pendingAck;
    std::unordered_set<AppId_t> g_playingUpgraded;
    FamilySendContext g_sendContext;
    bool g_hasSendContext = false;
    uint64_t g_guardEpoch = 1;
    uint64_t g_ackToken = 0;
    bool g_ackWorkerStop = false;
    bool g_guardSendInFlight = false;
    std::atomic<bool> g_ackWorkerArmed{ false };
    std::thread g_ackWorker;
    std::atomic<uint64_t> g_ackJobSeq{ 1 };

    uint64_t GuardNowMs()
    {
        return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now().time_since_epoch()).count());
    }

    uint64_t NextAckJobId()
    {
        const uint64_t seq = g_ackJobSeq.fetch_add(1, std::memory_order_relaxed);
        const uint64_t mix = (static_cast<uint64_t>(GetCurrentProcessId() & 0xffffu) << 48)
                           ^ (static_cast<uint64_t>(GetTickCount64() & 0xffffffffull) << 16)
                           ^ (seq & 0xffffu);
        return (mix == 0 || mix == UINT64_MAX) ? (seq | 1u) : mix;
    }

    // Defined after the transport hook declarations, once both original function
    // pointers are in scope.
    bool SendStopAck(const FamilySendContext& context);

    void AckWorkerMain()
    {
        std::unique_lock lock(g_guardMutex);
        for (;;) {
            if (g_ackWorkerStop) return;
            if (!g_pendingAck.active) {
                g_guardCv.wait(lock, [] { return g_ackWorkerStop || g_pendingAck.active; });
                continue;
            }

            const auto pending = g_pendingAck;
            if (!Hooks_FamilyBypass::IsActive()) {
                g_pendingAck = {};
                LOG_NETPACKET_INFO("FamilyConcurrent: cancelled pending stop ack (feature disabled)");
                continue;
            }
            if (g_playingUpgraded.count(pending.appId) == 0) {
                g_pendingAck = {};
                LOG_NETPACKET_INFO("FamilyConcurrent: cancelled pending stop ack for app {} (no longer playing)",
                                   pending.appId);
                continue;
            }

            const uint64_t now = GuardNowMs();
            if (now < pending.dueMs) {
                g_guardCv.wait_until(lock, std::chrono::steady_clock::now() +
                                            std::chrono::milliseconds(pending.dueMs - now));
                continue;
            }

            FamilyStopAckPolicy::PendingAck attempt;
            if (!FamilyStopAckPolicy::TakeDue(g_pendingAck, now, g_guardEpoch, attempt)) continue;

            if (!g_hasSendContext || g_sendContext.epoch != attempt.epoch) {
                FamilyStopAckPolicy::Finish(g_pendingAck, attempt, false, now);
                LOG_NETPACKET_WARN("FamilyConcurrent: stop ack for app {} has no current GamesPlayed send context; retry in 10s",
                                   attempt.appId);
                continue;
            }

            const FamilySendContext context = g_sendContext;
            g_guardSendInFlight = true;
            lock.unlock();
            const bool sent = SendStopAck(context);
            lock.lock();
            g_guardSendInFlight = false;
            g_guardCv.notify_all();
            if (g_ackWorkerStop) return;
            if (FamilyStopAckPolicy::Finish(g_pendingAck, attempt, sent, GuardNowMs())) {
                if (sent) {
                    LOG_NETPACKET_INFO("FamilyConcurrent: stop ack for app {} accepted by send path; pending cleared",
                                       attempt.appId);
                } else {
                    LOG_NETPACKET_WARN("FamilyConcurrent: stop ack for app {} failed; retry in 10s",
                                       attempt.appId);
                }
            }
        }
    }

    void StopAckWorker();

    void StartAckWorker()
    {
        if (!Config::GetFamilyExperimentalConcurrent()) return;
        if (g_ackWorker.joinable()) StopAckWorker();
        {
            std::lock_guard lock(g_guardMutex);
            g_ackWorkerStop = false;
            g_pendingAck = {};
            g_playingUpgraded.clear();
            g_sendContext = {};
            g_hasSendContext = false;
            g_ackWorkerArmed.store(true, std::memory_order_release);
            ++g_guardEpoch;
        }
        g_ackWorker = std::thread(AckWorkerMain);
        LOG_INFO("FamilyConcurrent: stop-ack worker started");
    }

    void StopAckWorker()
    {
        {
            std::lock_guard lock(g_guardMutex);
            g_ackWorkerStop = true;
            g_ackWorkerArmed.store(false, std::memory_order_release);
            g_pendingAck = {};
            g_playingUpgraded.clear();
            g_sendContext = {};
            g_hasSendContext = false;
            ++g_guardEpoch;
        }
        g_guardCv.notify_all();
        if (g_ackWorker.joinable()) g_ackWorker.join();
    }

    void OnSessionChanged()
    {
        uint64_t epoch = 0;
        {
            std::unique_lock lock(g_guardMutex);
            epoch = ++g_guardEpoch;
            g_pendingAck = {};
            g_playingUpgraded.clear();
            g_sendContext = {};
            g_hasSendContext = false;
            g_guardCv.notify_all();
            // The network thread calls this before the old connection returns from
            // RecvPkt. Let an already-running acknowledgement finish while that
            // connection is still alive; a not-yet-started one sees the cleared epoch.
            g_guardCv.wait(lock, [] { return !g_guardSendInFlight; });
        }
        LOG_NETPACKET_INFO("FamilyConcurrent: reset family guard state (epoch {})", epoch);
    }

    // Called after normal GamesPlayed rewriting, including when nothing was changed.
    void TrackGamesPlayed(const CMsgClientGamesPlayed& msg)
    {
        if (!g_ackWorkerArmed.load(std::memory_order_acquire)) return;
        bool cancelled = false;
        AppId_t cancelledApp = 0;
        std::unordered_set<AppId_t> next;
        {
            std::lock_guard lock(g_guardMutex);
            for (int i = 0; i < msg.games_played_size(); ++i) {
                const AppId_t appId = static_cast<AppId_t>(msg.games_played(i).game_id() & UINT32_MAX);
                if (Hooks_FamilyBypass::IsUpgraded(appId)) next.insert(appId);
            }
            g_playingUpgraded.swap(next);
            if (g_pendingAck.active && g_playingUpgraded.count(g_pendingAck.appId) == 0) {
                cancelled = true;
                cancelledApp = g_pendingAck.appId;
                g_pendingAck = {};
            }
        }
        if (cancelled) {
            LOG_NETPACKET_INFO("FamilyConcurrent: cancelled pending stop ack for app {} (left GamesPlayed)",
                               cancelledApp);
        }
        g_guardCv.notify_all();
    }

    void CaptureSendContext(FamilySendTransport transport, void* object, uintptr_t udpArg4,
                            const uint8* pHdr, uint32 cbHdr)
    {
        if (!Hooks_FamilyBypass::IsActive() || object == nullptr || pHdr == nullptr ||
            cbHdr == 0 || cbHdr > kMaxHdrSize)
            return;
        {
            std::lock_guard lock(g_guardMutex);
            g_sendContext.transport = transport;
            g_sendContext.object = object;
            g_sendContext.udpArg4 = udpArg4;
            g_sendContext.protoHeader.assign(pHdr, pHdr + cbHdr);
            g_sendContext.epoch = g_guardEpoch;
            g_hasSendContext = true;
        }
        g_guardCv.notify_all();
    }

    void ObserveStopPlaying(const CMsgClientSharedLibraryStopPlaying& msg)
    {
        AppId_t matchedApp = 0;
        AccountID_t matchedOwner = 0;
        {
            std::lock_guard lock(g_guardMutex);
            if (!Hooks_FamilyBypass::IsActive()) return;
            for (int i = 0; i < msg.stop_apps_size(); ++i) {
                const auto& app = msg.stop_apps(i);
                if (!app.has_app_id()) continue;
                const AppId_t appId = app.app_id();
                const bool upgraded = Hooks_FamilyBypass::IsUpgraded(appId);
                const bool playing = g_playingUpgraded.count(appId) != 0;
                if (!FamilyStopAckPolicy::ShouldSchedule(true, upgraded, playing,
                                                         msg.has_seconds_left(), msg.seconds_left()))
                    continue;
                matchedApp = appId;
                matchedOwner = app.has_owner_id() ? static_cast<AccountID_t>(app.owner_id()) : 0;
                break;
            }
            if (matchedApp == 0) return;
            FamilyStopAckPolicy::Schedule(g_pendingAck, matchedApp, matchedOwner,
                                          GuardNowMs(), g_guardEpoch, ++g_ackToken);
        }
        g_guardCv.notify_all();
        LOG_NETPACKET_INFO("FamilyConcurrent: scheduled empty GamesPlayed ack for app {} owner {} in 10s",
                           matchedApp, matchedOwner);
    }

} // namespace Hooks_NetPacket_FamilySharing


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_Manifest
//
//  Outgoing: ContentServerDirectory.GetManifestRequestCode#1  (eMsg 151)
//  Incoming: ContentServerDirectory.GetManifestRequestCode#1  (eMsg 147)
//
//  Launches an async HTTP fetch on send; the recv handler waits up to
//  12 s for the result and patches both header (eresult=OK) and body
//  (manifest_request_code).  On timeout or failure the original
//  response passes through unmodified.
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_Manifest {

    std::unordered_map<uint64, std::shared_future<uint64>> g_CodeFutures;
    std::mutex g_CodeMutex;
    // [本地补丁 2026-09-09] 12 -> 30：内置源（opensteamtool 等）在本机慢网络下实测响应
    // 可达 ~9s，且可叠加 Lua 端点的串行等待；12s 窗口会在响应回来前超时（Steam 侧
    // 表现为 failed to get manifest request code / No connection）。
    constexpr uint32 kMaxWaitSeconds = 30;

    bool HandleSend(const uint8* pBody, uint32 cbBody,
                    const uint8* pHdr, uint32 cbHdr)
    {
        CContentServerDirectory_GetManifestRequestCode_Request req;
        if (!req.ParseFromArray(pBody, cbBody)) {
            LOG_MANIFEST_WARN("GetManifestRequestCode: failed to parse request");
            return false;
        }
        if (!req.has_depot_id() || !req.has_manifest_id()) return false;
        if (!LuaConfig::HasDepot(req.depot_id())) return false;

        CMsgProtoBufHeader hdr;
        if (!hdr.ParseFromArray(pHdr, cbHdr) || !hdr.has_jobid_source()) {
            LOG_MANIFEST_WARN("GetManifestRequestCode: missing jobid_source in header");
            return false;
        }

        uint64 jobId       = hdr.jobid_source();
        uint64 manifestGid = req.manifest_id();
        uint32 depotId     = req.depot_id();
        uint32 appId       = req.has_app_id() ? req.app_id() : 0;

        LOG_MANIFEST_DEBUG("GetManifestRequestCode send: depot={} gid={} jobid={} app_id={}",
                            depotId, manifestGid, jobId, appId);

        auto task = std::async(std::launch::async,
            [manifestGid, depotId, appId]() -> uint64 {
                uint64 code = 0;
                ManifestClient::FetchManifestRequestCode(manifestGid, &code, appId, depotId);
                return code;
            });

        {
            std::lock_guard<std::mutex> lock(g_CodeMutex);
            g_CodeFutures[jobId] = task.share();
        }

        return false; // Don't modify the outgoing request body
    }

    void HandleRecv(const uint8* pBody, uint32 cbBody,
                    const uint8* pHdr, uint32 cbHdr)
    {
        CMsgProtoBufHeader hdr;
        if (!hdr.ParseFromArray(pHdr, cbHdr)){
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: failed to ParseFromArray original header");
            return;
        }

        uint64 jobId = hdr.jobid_target();
        std::shared_future<uint64> future;

        {
            std::lock_guard<std::mutex> lock(g_CodeMutex);
            auto it = g_CodeFutures.find(jobId);
            if (it == g_CodeFutures.end()) return;
            future = it->second;
            g_CodeFutures.erase(it); // Always clean up immediately
        }
        // Wait up to kMaxWaitSeconds seconds for the HTTP fetch to complete
        auto status = future.wait_for(std::chrono::seconds(kMaxWaitSeconds));
        if (status != std::future_status::ready) {
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: HTTP timed out for jobid={}", jobId);
            return;
        }

        // future.get() 会重抛任务内的异常；异常一旦穿过 RecvPkt 钩子就会把 Steam 带走。
        uint64 code = 0;
        try {
            code = future.get();
        } catch (const std::exception& e) {
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: fetch threw for jobid={}: {}", jobId, e.what());
            return;
        } catch (...) {
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: fetch threw unknown exception for jobid={}", jobId);
            return;
        }
        if (!code) {
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: HTTP returned 0 for jobid={}", jobId);
            return;
        }

        LOG_MANIFEST_DEBUG("GetManifestRequestCode recv: injecting code={} for jobid={}",
                            code, jobId);

        // Header: set eresult=OK
        hdr.set_eresult(static_cast<int32_t>(k_EResultOK));
        g_cbNewHdr = static_cast<uint32>(hdr.ByteSizeLong());
        if (g_cbNewHdr > kMaxHdrSize || !hdr.SerializeToArray(g_NewHdr, kMaxHdrSize)){
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: failed to SerializeToArray modified header,"
                    "g_cbNewHdr: {}, kMaxHdrSize: {}", g_cbNewHdr, kMaxHdrSize);
            return;
        }
        g_NeedReplaceHdr = true;

        // Body: set manifest_request_code
        CContentServerDirectory_GetManifestRequestCode_Response resp;
        resp.set_manifest_request_code(code);

        g_cbNewBody = static_cast<uint32>(resp.ByteSizeLong());
        if (g_cbNewBody > kMaxBodySize || !resp.SerializeToArray(g_NewBody, kMaxBodySize)){
            LOG_MANIFEST_WARN("GetManifestRequestCode recv: failed to SerializeToArray modified body,"
                "g_cbNewBody:{}, kMaxBodySize:{}", g_cbNewBody, kMaxBodySize);
            return;
        }
        g_NeedReplaceBody = true;
    }

} // namespace Hooks_NetPacket_Manifest


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_RichPresence
//
//  Outgoing: CMsgClientGamesPlayed   (eMsg 742 / 5410)
//  Incoming: CMsgClientPersonaState  (eMsg 766)
//
//  The server drops friend-side broadcasts for unowned AppIds, so the
//  banner stays on the last cached state.  Cache real self-pushes and
//  re-deliver a patched copy through oRecvPkt by borrowing the next
//  carrier packet's data pointer.
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_RichPresence {

    AppId_t g_PlayingAppId = 0;
    uint64  g_LocalSteamId = 0;

    // Most recent self-PersonaState bytes captured from a real server push.
    // Reused as the template every game launch.
    uint8   g_SelfHdr [kMaxHdrSize];
    uint32  g_cbSelfHdr      = 0;
    uint8   g_SelfBody[kMaxBodySize];
    uint32  g_cbSelfBody     = 0;
    bool    g_HaveSelfCached = false;

    // Manufactured PersonaState packet (eMsg 766) ready to inject.
    uint8   g_InjectPkt[kMaxPacketSize];
    uint32  g_cbInjectPkt   = 0;
    bool    g_InjectPending = false;

    // Rich presence KVs per AppId, captured from outbound
    // CMsgClientRichPresenceUpload.  Per-AppId so a multi-game stack
    // does not conflate KV state.
    std::unordered_map<AppId_t, std::vector<std::pair<std::string, std::string>>> g_RPKvsByAppId;

    // [presence] display = "none" 时跳过全部好友广播改写，让服务器按原始状态广播；
    // 其余取值（默认 spacewar）保持现有行为。排障开关，正常不需要改。
    bool BroadcastEnabled() {
        return Config::GetPresenceBroadcastEnabled();
    }

    // Walk Steam's binary KV1 stream (a top-level "RP" struct around
    // string KVs) and collect every string KV at any depth.  Type 0x00
    // starts a struct, 0x01 a string KV, 0x08 ends a struct.  String KVs
    // are null-terminated key + null-terminated value.
    static void ExtractStringKVs(const uint8* data, uint32 size,
                                 std::vector<std::pair<std::string, std::string>>& out)
    {
        uint32 pos = 0;
        int depth = 0;
        auto readCStr = [&](std::string& s) -> bool {
            uint32 start = pos;
            while (pos < size && data[pos] != 0) ++pos;
            if (pos >= size) return false;
            s.assign(reinterpret_cast<const char*>(data + start), pos - start);
            ++pos;
            return true;
        };
        while (pos < size) {
            uint8 type = data[pos++];
            if (type == 0x08) {
                if (depth > 0) { --depth; continue; }
                break;
            }
            if (type == 0x00) {
                std::string name;
                if (!readCStr(name)) return;
                ++depth;
            } else if (type == 0x01) {
                std::string key, value;
                if (!readCStr(key) || !readCStr(value)) return;
                out.emplace_back(std::move(key), std::move(value));
            } else {
                return;
            }
        }
    }

    // Patch the self Friend entry with the appid (0 = stopped) and per-app
    // KVs.  Mask status_flags's RichPresence bit (0x1000) on appid + empty
    // KVs so a freshly launched game's first inject does not wipe the UI's
    // m_mapRichPresence, which is rebuilt from rich_presence() whenever
    // that bit is set.
    static void ApplyGameFields(CMsgClientPersonaState& msg,
                                CMsgClientPersonaState::Friend* entry,
                                AppId_t appid)
    {
        // EClientPersonaStateFlag::k_EClientPersonaStateFlagRichPresence
        constexpr uint32 kStatusFlagRichPresence = 0x1000;

        if (appid) {
            entry->set_game_played_app_id(appid);
            entry->set_gameid(static_cast<uint64>(appid));
            std::string name = Hooks_Misc::GetGameNameByAppID(appid);
            if (!name.empty()) entry->set_game_name(name);
            entry->clear_rich_presence();
            auto it = g_RPKvsByAppId.find(appid);
            const bool hasKvs = (it != g_RPKvsByAppId.end()) && !it->second.empty();
            if (hasKvs) {
                for (const auto& [k, v] : it->second) {
                    auto* kv = entry->add_rich_presence();
                    kv->set_key(k);
                    kv->set_value(v);
                }
                msg.set_status_flags(msg.status_flags() | kStatusFlagRichPresence);
            } else {
                msg.set_status_flags(msg.status_flags() & ~kStatusFlagRichPresence);
            }
        } else {
            entry->clear_game_played_app_id();
            entry->clear_gameid();
            entry->clear_game_name();
            entry->clear_rich_presence();
            msg.set_status_flags(msg.status_flags() | kStatusFlagRichPresence);
        }
    }

    static bool BuildInject(AppId_t appid)
    {
        if (!g_HaveSelfCached) return false;

        CMsgClientPersonaState msg;
        if (!msg.ParseFromArray(g_SelfBody, g_cbSelfBody)) return false;

        // Find our entry (a self-push always contains it).
        CMsgClientPersonaState::Friend* entry = nullptr;
        for (int i = 0; i < msg.friends_size(); ++i) {
            auto* f = msg.mutable_friends(i);
            if (f->has_friendid() && f->friendid() == g_LocalSteamId) {
                entry = f;
                break;
            }
        }
        if (!entry) return false;

        ApplyGameFields(msg, entry, appid);

        uint32 hdrSize  = g_cbSelfHdr;
        uint32 bodySize = static_cast<uint32>(msg.ByteSizeLong());
        uint32 total    = sizeof(MsgHdr) + hdrSize + bodySize;
        if (total > sizeof(g_InjectPkt) || bodySize > kMaxBodySize) {
            LOG_RICHPRESENCE_WARN("Inject packet too large ({} bytes)", total);
            return false;
        }

        auto* mhdr = reinterpret_cast<MsgHdr*>(g_InjectPkt);
        mhdr->eMsg = static_cast<EMsg>(
            static_cast<uint32>(k_EMsgClientPersonaState) | kMsgHdrProtoFlag);
        mhdr->headerLength = hdrSize;
        memcpy(g_InjectPkt + sizeof(MsgHdr), g_SelfHdr, hdrSize);
        if (!msg.SerializeToArray(g_InjectPkt + sizeof(MsgHdr) + hdrSize, bodySize))
            return false;

        g_cbInjectPkt = total;
        LOG_RICHPRESENCE_INFO("Built inject for appid {} ({} bytes)", appid, total);
        return true;
    }

    // Decode outbound CMsgClientRichPresenceUpload into per-AppId KVs
    // and stage a fresh PersonaState inject.
    void TrackRPSend(const uint8* pBody, uint32 cbBody)
    {
        if (g_LocalSteamId == 0 || g_PlayingAppId == 0) return;

        CMsgClientRichPresenceUpload up;
        if (!up.ParseFromArray(pBody, cbBody)) return;
        if (!up.has_rich_presence_kv()) return;

        const std::string& kv = up.rich_presence_kv();
        auto& kvs = g_RPKvsByAppId[g_PlayingAppId];
        kvs.clear();
        ExtractStringKVs(reinterpret_cast<const uint8*>(kv.data()),
                         static_cast<uint32>(kv.size()), kvs);
        LOG_RICHPRESENCE_DEBUG("RP upload appid={}: kv_bytes={} extracted={} pairs",
            g_PlayingAppId, kv.size(), kvs.size());

        if (BroadcastEnabled() && BuildInject(g_PlayingAppId)) g_InjectPending = true;
    }

    void TrackSend(const CMsgClientGamesPlayed& msg, const uint8* pHdr, uint32 cbHdr)
    {
        if (g_LocalSteamId == 0) {
            CMsgProtoBufHeader hdr;
            if (hdr.ParseFromArray(pHdr, cbHdr) && hdr.has_steamid() && hdr.steamid()) {
                g_LocalSteamId = hdr.steamid();
                LOG_RICHPRESENCE_DEBUG("Captured local SteamID 0x{:X}", g_LocalSteamId);
                CloudRedirectHost::SetAccountId(
                    static_cast<uint32_t>(g_LocalSteamId & 0xFFFFFFFF));
            }
        }

        // Steam stacks running games in games_played; the banner follows
        // the tail (most recently launched).  Mirror that — only the
        // tail's appid drives our inject.
        AppId_t topmost = 0;
        if (msg.games_played_size() > 0) {
            topmost = static_cast<AppId_t>(
                msg.games_played(msg.games_played_size() - 1).game_id() & UINT32_MAX);
        }

        // Only track when the topmost is an unlocked AppId we can inject for.
        // Owned games on top let the server's natural broadcast paint the
        // cache; -onlinefix games are already handled by the OnlineFix path.
        AppId_t newTracked = 0;
        if (topmost != 0 && topmost != Hooks_Misc::SessionAppId() && LuaConfig::HasDepot(topmost))
            newTracked = topmost;

        if (g_PlayingAppId == newTracked) return;
        AppId_t oldTracked = g_PlayingAppId;
        g_PlayingAppId = newTracked;

        if (oldTracked != 0)
            CloudRedirectHost::NotifyAppRunning(oldTracked, false);
        if (newTracked != 0)
            CloudRedirectHost::NotifyAppRunning(newTracked, true);

        // [presence] display = "none"：运行态跟踪照旧，只是不排广播注入。
        if (!BroadcastEnabled()) return;

        if (newTracked != 0) {
            LOG_RICHPRESENCE_INFO("Tracking topmost appid {}", newTracked);
            if (BuildInject(newTracked)) g_InjectPending = true;
        } else if (topmost == 0) {
            // Stack went empty — inject a clear so the cache reverts.
            LOG_RICHPRESENCE_DEBUG("GamesPlayed empty, scheduling cache clear");
            if (BuildInject(0)) g_InjectPending = true;
        } else {
            // Topmost is owned (or -onlinefix); let the server's broadcast
            // paint it.  Skipping the clear-inject here avoids a brief
            // "Online" flicker between our drop and the server's push.
            LOG_RICHPRESENCE_DEBUG("Topmost is appid {} (owned or onlinefix); deferring to server", topmost);
        }
    }

    // Cache real self-pushes as the inject template; if we are tracking
    // an unowned game, patch the live message in place so a periodic
    // refresh does not overwrite the injected game info.
    bool HandleRecv(const uint8* pBody, uint32 cbBody, const uint8* pHdr, uint32 cbHdr)
    {
        CMsgClientPersonaState msg;
        if (!msg.ParseFromArray(pBody, cbBody)) return false;

        // ── OnlineFix identity glue [本地合并：BST 版删除了本段，按本地实测方向保留] ──
        // While an -onlinefix session is live, friends playing in the same
        // Spacewar(480) world report gameid/appid 480. The client caches this
        // persona data and serves it to the game through GetFriendGamePlayed,
        // so the game's "friend playing same game" checks see 480 vs its own
        // real AppId and silently hide/refuse co-op partners. Rewrite friend
        // entries 480 -> real AppId here, in the same inbound persona, so both
        // the client cache (and therefore the game) see a consistent world.
        //
        // NOTE: this runs BEFORE the self-entry early-out -- friend deltas
        // usually arrive WITHOUT a self entry, and gating on it would drop
        // exactly the updates we need to patch. Self is intentionally skipped
        // inside the loop: ApplyGameFields below drives self.
        if (Hooks_Misc::IsOnlineFixActive()) {
            const AppId_t real = Hooks_Misc::ResolveAppId();
            bool friendPatched = false;
            for (int i = 0; i < msg.friends_size(); ++i) {
                auto* f = msg.mutable_friends(i);
                if (f->has_friendid() && f->friendid() == g_LocalSteamId) continue;
                const AppId_t fp = static_cast<AppId_t>(f->game_played_app_id());
                if (fp == Hooks_Misc::SessionAppId()) {
                    f->set_game_played_app_id(real);
                    if (f->has_gameid()) f->set_gameid(real);
                    friendPatched = true;
                    LOG_ONLINEFIX_INFO("Persona friend {:016X}: gameid {} -> {} (OnlineFix)",
                                       f->friendid(), Hooks_Misc::SessionAppId(), real);
                }
            }
            if (friendPatched) {
                g_cbNewBody = static_cast<uint32>(msg.ByteSizeLong());
                if (g_cbNewBody > kMaxBodySize) {
                    LOG_ONLINEFIX_WARN("Friend patch too large ({} bytes)", g_cbNewBody);
                } else if (msg.SerializeToArray(g_NewBody, kMaxBodySize)) {
                    LOG_ONLINEFIX_INFO("Patched friend persona entries ({} -> {})",
                                       Hooks_Misc::SessionAppId(), real);
                    return true;
                } else {
                    LOG_ONLINEFIX_WARN("Friend patch SerializeToArray failed");
                }
            }
        }

        CMsgClientPersonaState::Friend* selfEntry = nullptr;
        for (int i = 0; i < msg.friends_size(); ++i) {
            auto* f = msg.mutable_friends(i);
            if (f->has_friendid() && f->friendid() == g_LocalSteamId) {
                selfEntry = f;
                break;
            }
        }
        if (!selfEntry) return false;

        LOG_RICHPRESENCE_DEBUG(
            "Recv self PersonaState: status_flags=0x{:X} friends_size={}",
            msg.status_flags(), msg.friends_size());

        if (cbHdr <= sizeof(g_SelfHdr) && cbBody <= sizeof(g_SelfBody)) {
            memcpy(g_SelfHdr,  pHdr,  cbHdr);
            memcpy(g_SelfBody, pBody, cbBody);
            g_cbSelfHdr      = cbHdr;
            g_cbSelfBody     = cbBody;
            g_HaveSelfCached = true;
        }

        if (g_PlayingAppId == 0) return false;

        // [presence] display = "none"：只缓存模板（切回来时仍可用），不改进来的推送。
        if (!BroadcastEnabled()) return false;

        ApplyGameFields(msg, selfEntry, g_PlayingAppId);
        g_cbNewBody = static_cast<uint32>(msg.ByteSizeLong());
        if (g_cbNewBody > kMaxBodySize) {
            LOG_RICHPRESENCE_WARN("In-place patch too large ({} bytes)", g_cbNewBody);
            return false;
        }
        if (!msg.SerializeToArray(g_NewBody, kMaxBodySize)) {
            LOG_RICHPRESENCE_WARN("In-place patch SerializeToArray failed");
            return false;
        }
        LOG_RICHPRESENCE_INFO("Patched live self push with appid {}", g_PlayingAppId);
        return true;
    }

    // Deliver the pending manufactured PersonaState by borrowing the
    // carrier's data pointer for one oRecvPkt call, then restore.
    void TryInject(void* pThis, CNetPacket* pCarrier,
                   bool (*invokeOriginal)(void*, CNetPacket*))
    {
        if (!g_InjectPending || g_cbInjectPkt == 0) return;
        const NetPkt::Fields orig = NetPkt::Read(pCarrier);
        if (!orig) return;
        g_InjectPending = false;

        NetPkt::Set(pCarrier, g_InjectPkt, g_cbInjectPkt);
        invokeOriginal(pThis, pCarrier);
        NetPkt::Set(pCarrier, orig.data, orig.size);
        LOG_RICHPRESENCE_INFO("Delivered manufactured self-PersonaState ({} bytes)", g_cbInjectPkt);
    }

} // namespace Hooks_NetPacket_RichPresence


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_OnlineFix
//
//  Outgoing: CMsgClientGamesPlayed (eMsg 742 / 5410)
//
//  When a game launched with -onlinefix reports appid 480, replace
//  game_extra_info with the real game's localized name so friends
//  see the correct title.
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_OnlineFix {

    // 扫描 <Steam>\userdata\*\config\shortcuts.vdf，取第一个快捷方式的 appid，
    // 拼成 CGameID（类型 = shortcut，modid = appid）；没有快捷方式时返回 0。
    // 结果缓存一次：本次会话内不重复读盘。
    static uint64 FindShortcutGameId()
    {
        static uint64 s_cached = 0;
        static bool   s_tried  = false;
        if (s_tried) return s_cached;
        s_tried = true;

        std::error_code ec;
        const std::string root = std::string(SteamInstallPath) + "\\userdata";
        for (const auto& entry : std::filesystem::directory_iterator(root, ec)) {
            if (ec || !entry.is_directory()) continue;
            std::ifstream f(entry.path().string() + "\\config\\shortcuts.vdf", std::ios::binary);
            if (!f) continue;
            const std::vector<uint8> data((std::istreambuf_iterator<char>(f)),
                                          std::istreambuf_iterator<char>());
            const uint8 marker[] = { 0x02, 'a','p','p','i','d', 0x00 };
            for (size_t i = 0; i + sizeof(marker) + 4 <= data.size(); ++i) {
                if (memcmp(&data[i], marker, sizeof(marker)) != 0) continue;
                uint32 shortcutAppId = 0;
                memcpy(&shortcutAppId, &data[i + sizeof(marker)], sizeof(shortcutAppId));
                s_cached = (static_cast<uint64>(shortcutAppId) << 32) | (2ULL << 24);
                LOG_ONLINEFIX_INFO("Shortcut game_id=0x{:016X}", s_cached);
                return s_cached;
            }
        }
        return 0;
    }

    bool HandleSend(const uint8* pBody, uint32 cbBody,
                    const uint8* pHdr, uint32 cbHdr)
    {
        CMsgClientGamesPlayed msg;
        if (!msg.ParseFromArray(pBody, cbBody)) {
            LOG_ONLINEFIX_WARN("OnlineFix: failed to parse CMsgClientGamesPlayed");
            return false;
        }
        LOG_ONLINEFIX_DEBUG("OnlineFix: original body:\n{}", msg.DebugString());

        Hooks_NetPacket_RichPresence::TrackSend(msg, pHdr, cbHdr);

        // [presence] display = "none" 时不做下面的名字广播修饰，报文原样放行，
        // -onlinefix 游戏在服务器侧显示为 Spacewar。
        const bool broadcast = Hooks_NetPacket_RichPresence::BroadcastEnabled();

        bool patched = false;
        // 广播改写过的条目单独打标记：下面家庭共享分支要按"报文里的 game_id
        // 此刻是什么"来判断，广播段改过之后它自然不再是原来那个 appid，
        // 不能再用 patched 兼作这个用途。
        bool didBroadcastRewrite = false;
        for (int i = 0; broadcast && i < msg.games_played_size(); ++i) {
            auto* game = msg.mutable_games_played(i);
            AppId_t appid = static_cast<AppId_t>(game->game_id() & UINT32_MAX);

            // SpawnProcess rewrites pGameID to the session AppId, so game_id already
            // reports it. Fill game_extra_info with the real game name.
            const AppId_t session = Hooks_Misc::SessionAppId();
            if (appid == session) {
                AppId_t realAppId = Hooks_Misc::ResolveAppId();
                if (realAppId && realAppId != session) {
                    std::string name = Hooks_Misc::GetGameNameByAppID(realAppId);
                    if (!name.empty()) {
                        game->set_game_extra_info(name);
                        patched = true;
                        didBroadcastRewrite = true;
                        LOG_ONLINEFIX_INFO("OnlineFix: {} -> name '{}' (real appid {})",
                            session, name, realAppId);
                    }
                }
            }
        }

        // 富状态：仅 addappid 的单机游戏（没有 -onlinefix 会话）把栈顶 game_id 改写成
        // 第一个快捷方式的 CGameID，服务器按"非 Steam 游戏"广播，好友侧即可看到游戏名；
        // 没有快捷方式时退回会话身份。触发面受 RichPresence 跟踪条件限制：只有
        // "栈顶不是会话身份、且该 appid 在 lua 里配过"时 g_PlayingAppId 才有值。
        if (broadcast && !didBroadcastRewrite && msg.games_played_size() > 0) {
            const AppId_t trackedId = Hooks_NetPacket_RichPresence::g_PlayingAppId;
            if (trackedId != 0 && trackedId != Hooks_Misc::SessionAppId()) {
                const std::string name = Hooks_Misc::GetGameNameByAppID(trackedId);
                if (!name.empty()) {
                    auto* topGame = msg.mutable_games_played(msg.games_played_size() - 1);
                    const uint64 shortcutId = FindShortcutGameId();
                    topGame->set_game_id(shortcutId ? shortcutId : kOnlineFixAppId);
                    topGame->set_game_extra_info(name);
                    topGame->clear_owner_id();
                    patched = true;
                    didBroadcastRewrite = true;
                    LOG_ONLINEFIX_INFO("RichPresence: appid {} -> name '{}' (game_id {})",
                                       trackedId, name, shortcutId ? "shortcut" : "480");
                }
            }
        }

        // Opt-in experiment: rewrite owner_id for pure shared apps already upgraded by
        // CheckAppOwnership. Default off => this is a no-op.
        if (Hooks_NetPacket_FamilySharing::ApplyOwnerOverrides(msg)) patched = true;

        // 家庭共享相关的上报处理，按「lua 里有没有」和「Steam 有没有把它当
        // 借来的」两个条件分成四种情况：
        //
        //   自购 + lua      : 走正版路线，报文原样透传（为了补 DLC 才写的 lua）
        //   家庭共享 + lua  : 改成占位 AppId。服务器只要看到真实 appid 就会按
        //                     共享许可记账、占用出借方名额并下发停玩通知；
        //                     换成别的 id 它就认不出来。开了好友播报时这条走不到，
        //                     前面广播段已经把 game_id 改掉了。
        //   纯 lua 假入库   : 清空归属，服务器查不到这条 AppId 的许可记录，不占名额
        //   纯家庭共享      : 还原成真实出借方，让客户端和服务器账本对得上，
        //                     否则倒计时走完会断线；名额按 Steam 规则正常占用
        for (int i = 0; i < msg.games_played_size(); ++i) {
            auto* game = msg.mutable_games_played(i);
            const AppId_t playedAppId = static_cast<AppId_t>(game->game_id() & UINT32_MAX);
            const AccountID_t reported = game->has_owner_id() ? game->owner_id() : 0;
            const AccountID_t lender = Hooks_Package::GetFamilySharedOwner(playedAppId);
            // inLua 传 true 会把已标记为真拥有的 AppId 排除掉：自购游戏写进
            // lua 只是为了补 DLC，主游戏本身走正版路线，上报不能动它的报文。
            const bool inLua = LuaConfig::HasDepot(playedAppId, true);

            LOG_NETPACKET_DEBUG("FamilySharing: appid {} reported_owner={} lender_lookup={} inLua={}",
                                playedAppId, reported, lender, inLua);

            if (lender > 1 && inLua) {
                // 共享游戏又写了 lua：改成占位 AppId 上报。服务器只要看到真实
                // appid 就会按共享许可记账、占用出借方名额；换成别的 id 就认不出来。
                // 这个 AppId 在服务器上不存在，所以既不会播报也不会记录时长。
                game->set_game_id(kFamilySharedMaskAppId);
                // 不填 game_extra_info：这个字段会被服务器拿去当播报的游戏名，
                // 填上就等于告诉好友在玩什么，和「不播报」的目标相反。
                game->clear_game_extra_info();
                game->clear_owner_id();
                patched = true;
                LOG_NETPACKET_INFO("FamilySharing: appid {} -> {} (shared+lua, lender {})",
                                   playedAppId, kFamilySharedMaskAppId, lender);
                continue;
            }

            if (inLua) {
                // 纯 lua 假入库：清空归属，服务器查不到这条 AppId 的许可就
                // 不按共享许可记账。自购场景在这之前已经被 owned 拦掉了，
                // 走到这里的都是真正靠假许可跑起来的游戏。
                if (reported != 0) {
                    game->clear_owner_id();
                    patched = true;
                }
                continue;
            }

            // Experimental upgraded apps already report owner_id=1 above; do not let
            // the normal pure-shared path put the lender back.
            if (Hooks_FamilyBypass::IsUpgraded(playedAppId)) continue;

            if (lender <= 1 || reported == lender) continue;

            // 只有共享、没写 lua：还原真实出借方
            game->set_owner_id(lender);
            patched = true;
            LOG_NETPACKET_INFO("FamilySharing: Restoring owner_id {} -> {} for game_id {}",
                               reported, lender, playedAppId);
        }

        Hooks_NetPacket_FamilySharing::TrackGamesPlayed(msg);

        if (!patched) return false;

        g_cbSendNewBody = static_cast<uint32>(msg.ByteSizeLong());
        if (g_cbSendNewBody > kMaxBodySize) {
            LOG_ONLINEFIX_WARN("OnlineFix: encoded size {} exceeds buffer", g_cbSendNewBody);
            return false;
        }
        if (!msg.SerializeToArray(g_SendNewBody, kMaxBodySize)) {
            LOG_ONLINEFIX_WARN("OnlineFix: failed to SerializeToArray");
            return false;
        }

        LOG_ONLINEFIX_DEBUG("OnlineFix: modified body:\n{}", msg.DebugString());
        return true;
    }

} // namespace Hooks_NetPacket_OnlineFix


// ════════════════════════════════════════════════════════════════
//  Hooks_NetPacket_Cloud
//
//  Steam Cloud save redirection via CloudRedirect (cloud_redirect.dll).
//
//  Outgoing: ServiceMethodCallFromClient (eMsg 151) with target_job_name
//            "Cloud.*" for an addappid()-unlocked game.
//  Incoming: a synthesized ServiceMethodResponse (eMsg 147) carrying the
//            answer produced by CloudRedirect, correlated by jobid.
//
//  CloudRedirect answers the RPC locally (reading/writing the real save
//  bytes to the user's cloud provider). We therefore SUPPRESS the outbound
//  request (it must not reach Valve) and DELIVER the response the same way
//  the RichPresence path injects packets: by borrowing the next inbound
//  "carrier" packet for one oRecvPkt call (CloudRedirect's "Approach D").
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_Cloud {

    std::mutex                     g_queueMutex;
    std::deque<std::vector<uint8>> g_pending;        // ready-to-inject 147 packets
    uint64                         g_localSteamId = 0;

    // ── minimal top-level protobuf varint field reader ──────────
    // Avoids pulling the Cloud.* request message definitions into the
    // proto set just to read one appid field.
    static bool ReadVarint(const uint8* d, uint32 size, uint32& pos, uint64& out) {
        out = 0;
        int shift = 0;
        while (pos < size) {
            uint8 b = d[pos++];
            out |= static_cast<uint64>(b & 0x7F) << shift;
            if (!(b & 0x80)) return true;
            shift += 7;
            if (shift >= 64) return false;
        }
        return false;
    }

    static bool FindVarintField(const uint8* d, uint32 size, uint32 target, uint64& out) {
        uint32 pos = 0;
        while (pos < size) {
            uint64 tag;
            if (!ReadVarint(d, size, pos, tag)) return false;
            const uint32 field   = static_cast<uint32>(tag >> 3);
            const uint32 wireType = static_cast<uint32>(tag & 7);
            if (field == target && wireType == 0)
                return ReadVarint(d, size, pos, out);

            switch (wireType) {
            case 0: { uint64 tmp; if (!ReadVarint(d, size, pos, tmp)) return false; break; }
            case 1: if (pos + 8 > size) return false; pos += 8; break;
            case 5: if (pos + 4 > size) return false; pos += 4; break;
            case 2: {
                uint64 len;
                if (!ReadVarint(d, size, pos, len)) return false;
                if (pos + len > size) return false;
                pos += static_cast<uint32>(len);
                break;
            }
            default: return false;   // groups (3/4) — bail
            }
        }
        return false;
    }

    // appid lives in field 1 of every Cloud.* request except
    // ClientCommitFileUpload, where it is field 2 (mirrors CloudRedirect's
    // CloudRpcUtils::ExtractAppId).
    static uint32 ExtractAppId(const char* jobName, const uint8* body, uint32 cbBody) {
        uint32 fieldNum = 1;
        if (std::strcmp(jobName, "Cloud.ClientCommitFileUpload#1") == 0)
            fieldNum = 2;
        uint64 v = 0;
        if (FindVarintField(body, cbBody, fieldNum, v))
            return static_cast<uint32>(v);
        return 0;
    }

    // Returns true when CloudRedirect handled the request — the caller must
    // then suppress the outbound frame.
    bool HandleSend(const char* jobName,
                    const uint8* pBody, uint32 cbBody,
                    const uint8* pHdr, uint32 cbHdr)
    {
        if (!CloudRedirectHost::IsActive()) return false;

        CMsgProtoBufHeader reqHdr;
        if (!reqHdr.ParseFromArray(pHdr, cbHdr)) return false;
        if (reqHdr.has_steamid() && reqHdr.steamid())
            g_localSteamId = reqHdr.steamid();

        const uint32 appId = ExtractAppId(jobName, pBody, cbBody);
        if (appId == 0 || !CloudRedirectHost::IsApp(appId)) return false;

        const uint32 accountId = static_cast<uint32>(g_localSteamId & 0xFFFFFFFFull);

        static thread_local uint8 respBuf[kMaxBodySize];
        uint32  respLen  = 0;
        int32_t eresult  = 2;   // EResult::Fail
        if (!CloudRedirectHost::HandleCloudRpc(jobName, appId, accountId,
                                               pBody, cbBody,
                                               respBuf, static_cast<uint32_t>(sizeof(respBuf)),
                                               &respLen, &eresult)) {
            return false;   // not a namespace app / unrecognised — let it pass through
        }

        // Build the 147 ServiceMethodResponse correlated to the request job.
        CMsgProtoBufHeader respHdr;
        if (reqHdr.has_jobid_source()) respHdr.set_jobid_target(reqHdr.jobid_source());
        respHdr.set_eresult(eresult);
        respHdr.set_target_job_name(jobName);

        const uint32 cbRespHdr = static_cast<uint32>(respHdr.ByteSizeLong());
        const uint32 total     = sizeof(MsgHdr) + cbRespHdr + respLen;
        if (cbRespHdr > kMaxHdrSize || respLen > kMaxBodySize || total > kMaxPacketSize) {
            // Can't deliver a response this big — fall through so Steam errors
            // normally instead of leaving the job hung.
            LOG_NETPACKET_WARN("Cloud: {} response too large ({} bytes), passing through",
                               jobName, total);
            return false;
        }

        std::vector<uint8> pkt(total);
        auto* mhdr = reinterpret_cast<MsgHdr*>(pkt.data());
        mhdr->eMsg = static_cast<EMsg>(
            static_cast<uint32>(k_EMsgServiceMethodResponse) | kMsgHdrProtoFlag);
        mhdr->headerLength = cbRespHdr;
        if (!respHdr.SerializeToArray(pkt.data() + sizeof(MsgHdr), cbRespHdr))
            return false;
        if (respLen)
            memcpy(pkt.data() + sizeof(MsgHdr) + cbRespHdr, respBuf, respLen);

        {
            std::lock_guard lk(g_queueMutex);
            // 队列满时丢最旧的一条，而不是把新来的丢掉：对应的 RPC 在客户端是同步等待的，
            // 丢新包会让它永久挂起；丢旧包最多少一次历史响应，并留一行日志可查。
            if (g_pending.size() >= 64) {
                g_pending.pop_front();
                LOG_NETPACKET_WARN("Cloud: pending queue full (64), dropped the oldest response");
            }
            g_pending.push_back(std::move(pkt));
        }
        LOG_NETPACKET_DEBUG("Cloud: handled {} app={} -> queued {}-byte response (eresult={})",
                            jobName, appId, total, eresult);
        return true;
    }

    // Deliver any queued cloud responses by borrowing the carrier packet for
    // one oRecvPkt call each (same trick as RichPresence::TryInject). Runs on
    // the network thread from inside the RecvPkt hook.
    void Drain(void* pThis, CNetPacket* pCarrier,
               bool (*invokeOriginal)(void*, CNetPacket*))
    {
        const NetPkt::Fields orig = NetPkt::Read(pCarrier);
        if (!orig) return;
        for (;;) {
            std::vector<uint8> pkt;
            {
                std::lock_guard lk(g_queueMutex);
                if (g_pending.empty()) return;
                pkt = std::move(g_pending.front());
                g_pending.pop_front();
            }

            NetPkt::Set(pCarrier, pkt.data(), static_cast<uint32>(pkt.size()));
            invokeOriginal(pThis, pCarrier);
            NetPkt::Set(pCarrier, orig.data, orig.size);
            LOG_NETPACKET_DEBUG("Cloud: delivered {}-byte response", pkt.size());
        }
    }

} // namespace Hooks_NetPacket_Cloud


// ════════════════════════════════════════════════════════════════
//  Legacy third-party CD key ("Updating product key")
//
//  k_EMsgClientGetLegacyGameKey (730) is a non-proto STRUCT message, so it
//  never reaches the proto SendJob/RecvJob path (UnpackRaw bails on the missing
//  proto flag). We catch the outbound request straight off the send hook,
//  answer it locally with a resolved key, suppress the real send, and deliver
//  the synthesized 785 response from the RecvPkt hook — the exact "answered
//  locally" trick Hooks_NetPacket_Cloud uses.
// ════════════════════════════════════════════════════════════════
namespace Hooks_NetPacket_LegacyKey {

    std::mutex                     g_queueMutex;
    std::deque<std::vector<uint8>> g_pending;   // ready-to-inject 785 struct frames

    // Returns true when we answered the request locally — the caller must then
    // suppress the outbound frame.
    bool HandleSend(const uint8* pubData, uint32 cubData) {
        if (cubData < sizeof(ExtendedMsgHdr) + sizeof(MsgClientGetLegacyGameKey))
            return false;

        const auto* reqHdr  = reinterpret_cast<const ExtendedMsgHdr*>(pubData);
        const auto* reqBody = reinterpret_cast<const MsgClientGetLegacyGameKey*>(
                                  pubData + sizeof(ExtendedMsgHdr));
        const AppId_t appId     = reqBody->m_unAppId;
        const uint32  accountId = static_cast<uint32>(reqHdr->m_ulSteamID & 0xFFFFFFFFull);

        std::optional<std::string> key = LegacyCDKey::Resolve(appId, accountId);
        if (!key) return false;   // not a managed app — let Steam's real flow run

        // Steam stores the legacy key as a NUL-terminated string; length counts
        // the terminator. (One runtime-verify point — see plan.)
        const uint32 cchKey = static_cast<uint32>(key->size()) + 1;
        const uint32 total  = sizeof(ExtendedMsgHdr)
                            + sizeof(MsgClientGetLegacyGameKeyResponse) + cchKey;
        if (total > kMaxPacketSize) {
            LOG_NETPACKET_WARN("LegacyKey: app={} response too large ({} bytes), passing through",
                               appId, total);
            return false;
        }

        std::vector<uint8> pkt(total);
        auto* rh = reinterpret_cast<ExtendedMsgHdr*>(pkt.data());
        *rh = *reqHdr;                                            // keep version/canary/steamid/session
        rh->eMsg          = k_EMsgClientGetLegacyGameKeyResponse; // non-proto (flag stays clear)
        rh->m_JobIDTarget = reqHdr->m_JobIDSource;               // correlate response to request
        rh->m_JobIDSource = k_GIDNil;

        auto* rb = reinterpret_cast<MsgClientGetLegacyGameKeyResponse*>(
                       pkt.data() + sizeof(ExtendedMsgHdr));
        rb->m_unAppId = appId;
        rb->m_eResult = k_EResultOK;
        rb->m_cchKey  = cchKey;
        memcpy(pkt.data() + sizeof(ExtendedMsgHdr) + sizeof(MsgClientGetLegacyGameKeyResponse),
               key->c_str(), cchKey);                             // includes the NUL

        {
            std::lock_guard lk(g_queueMutex);
            // 队列满时丢最旧的一条，而不是把新来的丢掉：对应的 RPC 在客户端是同步等待的，
            // 丢新包会让它永久挂起；丢旧包最多少一次历史响应，并留一行日志可查。
            if (g_pending.size() >= 64) {
                g_pending.pop_front();
                LOG_NETPACKET_WARN("Cloud: pending queue full (64), dropped the oldest response");
            }
            g_pending.push_back(std::move(pkt));
        }
        LOG_NETPACKET_DEBUG("LegacyKey: app={} answered locally ({} bytes, key '{}')",
                            appId, total, *key);
        return true;
    }

    // Deliver queued responses by borrowing the carrier packet for one oRecvPkt
    // call each — identical to Hooks_NetPacket_Cloud::Drain. Runs on the network
    // thread from inside the RecvPkt hook.
    void Drain(void* pThis, CNetPacket* pCarrier,
               bool (*invokeOriginal)(void*, CNetPacket*))
    {
        const NetPkt::Fields orig = NetPkt::Read(pCarrier);
        if (!orig) return;
        for (;;) {
            std::vector<uint8> pkt;
            {
                std::lock_guard lk(g_queueMutex);
                if (g_pending.empty()) return;
                pkt = std::move(g_pending.front());
                g_pending.pop_front();
            }

            NetPkt::Set(pCarrier, pkt.data(), static_cast<uint32>(pkt.size()));
            invokeOriginal(pThis, pCarrier);
            NetPkt::Set(pCarrier, orig.data, orig.size);
            LOG_NETPACKET_DEBUG("LegacyKey: delivered {}-byte response", pkt.size());
        }
    }

} // namespace Hooks_NetPacket_LegacyKey


// ════════════════════════════════════════════════════════════════
//  Dispatch
// ════════════════════════════════════════════════════════════════
namespace {

    // ── 极简 protobuf 手术（不需要 schema）────────────────────────────────
    // 只做一件事：把「字段号 1、值为 from」的 varint 改成 to。结构未知，所以
    // 严格按 wire type 走；任何一步对不上就整体放弃（返回 false，调用方原样放行）。
    // 注意：varint 长度会变（480 是 2 字节，4108000 是 4 字节），所以必须重建
    // body 并同步 length-delimited 字段的长度前缀 —— 不能原地改。
    bool PbReadVarint(const uint8* p, uint32 n, uint32& pos, uint64& out) {
        uint64 v = 0;
        uint32 shift = 0;
        while (pos < n && shift < 64) {
            const uint8 b = p[pos++];
            v |= static_cast<uint64>(b & 0x7F) << shift;
            if ((b & 0x80) == 0) { out = v; return true; }
            shift += 7;
        }
        return false;
    }

    // ── 极简 protobuf 字段转储（诊断用）──────────────────────────────────────
    // 把字段按「编号=值」打印出来，供没有 IDL 的消息（MMS 大厅那批）使用。
    // 对 length-delimited 字段再**下钻一层**：若其内容本身能解析成 protobuf 就打印
    // 内层字段（实测 6601 的 #10 有 183 字节，很可能也带着 appid —— 只改顶层字段会
    // 让请求自相矛盾，这正是"改写后从 AccessDenied 变成 Fail"的可疑原因）。
    std::string DumpProtoFields(const uint8* p, uint32 n, uint32 maxFields, int depth) {
        std::string out;
        uint32 pos = 0, count = 0;
        while (pos < n && count < maxFields) {
            uint64 tag = 0;
            if (!PbReadVarint(p, n, pos, tag)) break;
            const uint32 field = static_cast<uint32>(tag >> 3);
            const uint32 wire  = static_cast<uint32>(tag & 0x7);
            if (wire == 0) {
                uint64 v = 0;
                if (!PbReadVarint(p, n, pos, v)) break;
                out += std::format(" #{}={}", field, v);
            } else if (wire == 2) {
                uint64 len = 0;
                if (!PbReadVarint(p, n, pos, len)) break;
                if (pos + len > n) break;
                bool text = (len > 0 && len <= 64);
                for (uint64 i = 0; i < len && text; ++i) {
                    const uint8 c = p[pos + i];
                    if (c < 0x20 || c > 0x7E) text = false;
                }
                if (text) {
                    out += std::format(" #{}='{}'", field,
                        std::string(reinterpret_cast<const char*>(p + pos), static_cast<size_t>(len)));
                } else if (depth < 1 && len > 0) {
                    const std::string nested =
                        DumpProtoFields(p + pos, static_cast<uint32>(len), 6, depth + 1);
                    if (!nested.empty())
                        out += std::format(" #{}<{}B>{{{}}}", field, len, nested);
                    else
                        out += std::format(" #{}<{}B>", field, len);
                } else {
                    out += std::format(" #{}<{}B>", field, len);
                }
                pos += static_cast<uint32>(len);
            } else if (wire == 5) {
                if (pos + 4 > n) break;
                uint32 v = 0; std::memcpy(&v, p + pos, 4);
                out += std::format(" #{}:u32={}", field, v);
                pos += 4;
            } else if (wire == 1) {
                if (pos + 8 > n) break;
                uint64 v = 0; std::memcpy(&v, p + pos, 8);
                out += std::format(" #{}:u64={}", field, v);
                pos += 8;
            } else break;
            ++count;
        }
        return out;
    }

    // MMS（大厅）消息：dump 前若干条，用来确认「这个房间在哪个 appid 世界」以及
    // 大厅操作的返回码（也没有 IDL，所以走通用字段转储）。
    std::unordered_map<uint32, int> g_MmsDumpCount;

    void DumpMms(const char* dir, EMsg eMsg, const uint8* pBody, uint32 cbBody) {
        const uint32 id = static_cast<uint32>(eMsg);
        if (id < 6600 || id > 6699) return;
        if (cbBody == 0 || cbBody > 4096) return;
        int& seen = g_MmsDumpCount[id];
        if (seen++ >= 4) return;        // 每个 eMsg 只 dump 前 4 条
        LOG_NETPACKET_INFO("MMS dump {} {}({}) cbBody={} fields:{}",
                           dir, MsgName(eMsg), id, cbBody,
                           DumpProtoFields(pBody, cbBody, 12, 0));
    }

    // ── MMS 大厅族：把请求里的"真实 appid"改写成会话 appid ──────────────────
    //
    // 实测（2026-10-16，机械狂欢 4108000）：
    //   send 6601 k_EMsgClientMMSCreateLobby  fields: #1=4108000 …
    //   recv 6602 …Response                    fields: #1=4108000  #3=15
    // `#3=15` = k_EResultAccessDenied —— 未拥有该 appid 就不许建大厅。后果连锁：
    // 游戏拿到的大厅 ID = 0（「复制房间ID」显示 0）→ SetLobbyData 返回 false →
    // 「邀请」调用 IPC 层成功但方法返回 false，界面上什么都不弹。
    //
    // 关键观察：这个 `#1` **不是游戏填的**——纯 480 模式（无 -realappid）下它仍是
    // 4108000，说明它由 steamclient 按"该游戏以 4108000 启动"填入；我们的 480 伪装
    // 只改了游戏侧（env / GetAppID）。所以这里把请求里的 appid 换成会话 appid
    // （默认 480 / Spacewar，免费可用），响应里的 appid 再换回真实值，让游戏侧视角
    // 保持不变。字段号 1 的 varint 已由 DumpMms 实测确认，属精确改写而非盲扫。
    // ── MMS 建厅 appid 改写：已删除（2026-10-17）────────────────────────────
    // 2026-10-16 实测三种 appid 全部失败：4108000 -> #3=15（AccessDenied）、
    // 改写为 480 -> #3=2（Fail）、改写为 1046930（真拥有）-> #3=2。结论见
    // doc/报告-机械狂欢联机可行性-2026-10-16.md §二。这里只保留 DumpMms 观测。

    // ── GameServers.*（服务器浏览器）：只做观测 ────────────────────────────────
    //
    // -onlinefix 下 Steam 侧身份是会话 appid（480），所以游戏的 master server 查询
    // 问的是 **Spacewar 的服务器列表**（各家的 480 服混在一个池子里）。
    // 出站改写已删除（2026-10-17）：2026-10-16 实测把查询 appid 改成真值后列表反而变空。
    bool HandleSend_GameServersJob(const char* jobName,
                                   const uint8* pBody, uint32 cbBody)
    {
        if (!pBody || cbBody < 2)
            return false;

        const AppId_t session = Hooks_Misc::SessionAppId();
        const AppId_t real    = Hooks_Misc::ResolveAppId();

        const uint32 dump = cbBody < 256 ? cbBody : 256;
        std::string hex;
        for (uint32 i = 0; i < dump; ++i)
            hex += std::format("{:02X} ", pBody[i]);

        LOG_NETPACKET_INFO("{}: cbBody={} session={} real={}", jobName, cbBody, session, real);
        LOG_NETPACKET_DEBUG("{}: body[{}] {}", jobName, dump, hex);
        return false;
    }

    bool SendServiceJob(const char* targetJobName,
                        const uint8* pBody, uint32 cbBody,
                        const uint8* pHdr, uint32 cbHdr)
    {
        LOG_NETPACKET_DEBUG("Send target_job_name: {}", targetJobName);

        // Steam Cloud save redirection: hand every "Cloud.*" request to
        // CloudRedirect. If it answers, suppress the outbound frame (the
        // synthesized response is delivered from the RecvPkt hook).
        // ExitSyncDone/ConflictResolution are notifications that must reach
        // Steam's internal cloud state machine untouched.
        if (std::strncmp(targetJobName, "Cloud.", 6) == 0) {
            if (std::strcmp(targetJobName, "Cloud.SignalAppExitSyncDone#1") == 0 ||
                std::strcmp(targetJobName, "Cloud.ClientConflictResolution#1") == 0)
                return false;
            if (Hooks_NetPacket_Cloud::HandleSend(targetJobName, pBody, cbBody, pHdr, cbHdr))
                g_SuppressSend = true;
            return false;   // never body-replace a cloud frame
        }

        switch (Fnv1aHash(targetJobName)) {

        case HASH_JOB_GetUserStats:
            return Hooks_NetPacket_UserStats::HandleSend_GetUserStats(pBody, cbBody, pHdr, cbHdr);

        case HASH_JOB_GetManifestRequestCode:
            return Hooks_NetPacket_Manifest::HandleSend(pBody, cbBody, pHdr, cbHdr);

        // 服务器浏览器：只观测命中情况（出站改写已删除，实测无效）
        case HASH_JOB_GameServersMasterQuery:
            return HandleSend_GameServersJob("GameServers.MasterServerQuery#1", pBody, cbBody);
        case HASH_JOB_GameServersRepository:
            return HandleSend_GameServersJob("GameServers.Repository#1", pBody, cbBody);
        case HASH_JOB_GameServersFriends:
            return HandleSend_GameServersJob("GameServers.FriendsQuery#1", pBody, cbBody);
        // 建房时向 Valve 登记本机服务（自报 appid）：只观测。
        case HASH_JOB_GameServersPingReply:
            return HandleSend_GameServersJob("GameServers.ReportServerPingReply#1", pBody, cbBody);

        // ---- add new 151 service methods here ----
        }
        return false;
    }

    void SendJob(EMsg eMsg, const uint8* pBody, uint32 cbBody,
                 const uint8* pHdr, uint32 cbHdr)
    {
        g_NeedReplaceSend = false;
        g_SuppressSend    = false;

        LOG_NETPACKET_DEBUG("Send eMsg {}({}) (cbBody={}, cbHdr={})",
                        MsgName(eMsg), static_cast<uint32>(eMsg), cbBody, cbHdr);
        DumpMms("send", eMsg, pBody, cbBody);

        switch (eMsg) {

        case k_EMsgServiceMethodCallFromClient: {   // 151
            CMsgProtoBufHeader hdr;
            if (hdr.ParseFromArray(pHdr, cbHdr) && hdr.has_target_job_name()) {
                g_NeedReplaceSend = SendServiceJob(hdr.target_job_name().c_str(), pBody, cbBody, pHdr, cbHdr);
            }
            return;
        }

        case k_EMsgClientPICSProductInfoRequest:     // 8903
            g_NeedReplaceSend = Hooks_NetPacket_AccessToken::HandleSend(pBody, cbBody);
            return;

        case k_EMsgClientGamesPlayed:                 // 742
        case k_EMsgClientGamesPlayedWithDataBlob:     // 5410
            g_NeedReplaceSend = Hooks_NetPacket_OnlineFix::HandleSend(pBody, cbBody, pHdr, cbHdr);
            return;

        case k_EMsgClientRichPresenceUpload:           // 7501
            Hooks_NetPacket_RichPresence::TrackRPSend(pBody, cbBody);
            return;

        case k_EMsgClientGetUserStats:               // 818
            g_NeedReplaceSend = Hooks_NetPacket_UserStats::HandleSend_ClientGetUserStats(pBody, cbBody);
            return;

        case k_EMsgClientStoreUserStats2: {         // 5466
            AppId_t appId = Hooks_NetPacket_RichPresence::g_PlayingAppId;
            if (appId != 0)
                CloudRedirectHost::NotifyStatsStored(appId);
            return;
        }

        default:
            return;
        }
    }

    // 裸 protobuf：字段 1（eresult）是 varint，tag 0x08。按最保守的方式读，畸形输入只返回 false。
    bool DecodeFirstVarintField(const uint8* pBody, uint32 cbBody, uint64& value)
    {
        value = 0;
        if (cbBody == 0 || pBody[0] != 0x08) return false;
        uint32 pos = 1;
        uint32 shift = 0;
        for (int consumed = 0; consumed < 10 && pos < cbBody; ++consumed) {
            const uint8 b = pBody[pos++];
            if (shift < 64) value |= static_cast<uint64>(b & 0x7F) << shift;
            if (!(b & 0x80)) return true;
            shift += 7;
        }
        return false;
    }

    void RecvServiceJob(const char* targetJobName,
                        const uint8* pBody, uint32 cbBody,
                        const uint8* pHdr, uint32 cbHdr)
    {
        LOG_NETPACKET_DEBUG("Recv target_job_name: {}", targetJobName);
        g_NeedReplaceBody = false;
        g_NeedReplaceHdr  = false;

        switch (Fnv1aHash(targetJobName)) {

        case HASH_JOB_NotifyRunningApps:
            Hooks_NetPacket_FamilySharing::LogRunningApps(pBody, cbBody);
            return;

        case HASH_JOB_GetUserStats:
            Hooks_NetPacket_UserStats::HandleRecv_GetUserStatsResponse(pHdr, cbHdr, pBody, cbBody);
            return;

        case HASH_JOB_ClientGetLastPlayedTimes:
            Hooks_NetPacket_Playtime::HandleRecv_ClientGetLastPlayedTimesResponse(pBody, cbBody);
            return;

        case HASH_JOB_GetManifestRequestCode:
            Hooks_NetPacket_Manifest::HandleRecv(pBody, cbBody, pHdr, cbHdr);
            return;

        // ---- add new 147 service methods here ----
        }
    }

    void RecvJob(EMsg eMsg, const uint8* pBody, uint32 cbBody,
                 const uint8* pHdr, uint32 cbHdr)
    {
        g_NeedReplaceBody = false;
        g_NeedReplaceHdr  = false;

        if(eMsg == k_EMsgMulti) {
            LOG_NETPACKET_TRACE("Received k_EMsgMulti, skipping dispatch");
            return;
        }
        LOG_NETPACKET_DEBUG("Recv eMsg {}({}) (cbBody={}, cbHdr={})",
                        MsgName(eMsg), static_cast<uint32>(eMsg), cbBody, cbHdr);
        DumpMms("recv", eMsg, pBody, cbBody);

        switch (eMsg) {

        // 登录响应只更新低级重试日志用的登录态，不改包。
        case k_EMsgClientLogOnResponse: {              // 751
            uint64 eresult = 0;
            if (DecodeFirstVarintField(pBody, cbBody, eresult)) {
                const bool loggedIn = eresult == 1;
                const int next = static_cast<int>(loggedIn ? Hooks_NetPacket::LoginState::LoggedIn
                                                           : Hooks_NetPacket::LoginState::LoggedOut);
                const int previous = g_loginState.exchange(next, std::memory_order_relaxed);
                if (previous != next) Hooks_NetPacket_FamilySharing::OnSessionChanged();
                LOG_NETPACKET_INFO("ClientLogOnResponse: eresult={} ({})", eresult,
                                   loggedIn ? "logged in" : "not logged in");
            } else {
                LOG_NETPACKET_INFO("ClientLogOnResponse: eresult not decodable ({} bytes)", cbBody);
            }
            return;
        }

        // 掉线原因只在这条包里，协议是裸 varint：字段 1 = eresult。
        // 不解出来只能看到"掉线了"，看不出是别处登录、会话被替换还是远端断开。
        case k_EMsgClientLoggedOff: {                  // 757
            uint64 eresult = 0;
            const bool decoded = DecodeFirstVarintField(pBody, cbBody, eresult);
            const int next = static_cast<int>(Hooks_NetPacket::LoginState::LoggedOut);
            const int previous = g_loginState.exchange(next, std::memory_order_relaxed);
            if (previous != next) Hooks_NetPacket_FamilySharing::OnSessionChanged();
            if (decoded) {
                LOG_NETPACKET_INFO("ClientLoggedOff: eresult={} (0=无 1=OK 6=别处登录 34=会话被替换 38=远端断开)",
                                   eresult);
            } else {
                LOG_NETPACKET_INFO("ClientLoggedOff: eresult not decodable ({} bytes)", cbBody);
            }
            return;
        }

        case k_EMsgServiceMethodResponse: {     // 147
            CMsgProtoBufHeader hdr;
            if (hdr.ParseFromArray(pHdr, cbHdr) && hdr.has_target_job_name())
                RecvServiceJob(hdr.target_job_name().c_str(), pBody, cbBody, pHdr, cbHdr);
            return;
        }

        case k_EMsgClientPICSProductInfoResponse:     // 8904
            Hooks_NetPacket_AccessToken::HandleRecv(pBody, cbBody);
            return;

        // migrated to IPC Layer Hooks_IPC_ISteamUser::GetEncryptedAppTicketResponse
        // case k_EMsgClientRequestEncryptedAppTicketResponse:     // 5527
        //     Hooks_NetPacket_ETicket::HandleEncryptedAppTicketResponse(pBody, cbBody);
        //     return;

        case k_EMsgClientGetUserStatsResponse:     // 819
            g_NeedReplaceBody = Hooks_NetPacket_UserStats::HandleRecv_ClientGetUserStatsResponse(
                pBody, cbBody);
            return;

        case k_EMsgClientSharedLibraryLockStatus:      // 9405
            if (Hooks_FamilyBypass::IsActive())
                Hooks_NetPacket_FamilySharing::ClearInboundBody("ClientSharedLibraryLockStatus[9405]", cbBody);
            return;

        case k_EMsgClientSharedLibraryStopPlaying:     // 9406
            Hooks_NetPacket_FamilySharing::LogStopPlaying(pBody, cbBody);
            if (Hooks_FamilyBypass::IsActive())
                Hooks_NetPacket_FamilySharing::ClearInboundBody("ClientSharedLibraryStopPlaying[9406]", cbBody);
            return;

        case k_EMsgClientPersonaState:                 // 766
            g_NeedReplaceBody = Hooks_NetPacket_RichPresence::HandleRecv(pBody, cbBody, pHdr, cbHdr);
            return;

        case k_EMsgClientGetAppOwnershipTicketResponse:   // 858
            Hooks_NetPacket_OwnershipTicket::HandleRecv(pBody, cbBody);
            return;

        default:
            return;
        }
    }

    // ════════════════════════════════════════════════════════════
    //  Hooks
    // ════════════════════════════════════════════════════════════

    HOOK_FUNC(BBuildAndAsyncSendFrame, bool,
              void* pObject, EWebSocketOpCode eWebSocketOpCode,
              uint8* pubData, uint32 cubData)
    {
        if (eWebSocketOpCode != k_eWebSocketOpCode_Binary)
            return oBBuildAndAsyncSendFrame(pObject, eWebSocketOpCode, pubData, cubData);

        // Legacy CD-key request (EMsg 730) is a non-proto struct message that
        // UnpackRaw skips. Intercept it here: if we answer it locally, suppress
        // the real send (the 785 response is delivered from the RecvPkt hook).
        if (pubData && PlausiblePtr(pubData) && cubData >= sizeof(ExtendedMsgHdr)) {
            const uint32 rawEMsg = *reinterpret_cast<const uint32*>(pubData);
            if (!(rawEMsg & kMsgHdrProtoFlag) &&
                static_cast<EMsg>(rawEMsg) == k_EMsgClientGetLegacyGameKey &&
                Hooks_NetPacket_LegacyKey::HandleSend(pubData, cubData)) {
                return true;   // answered locally; report success so Steam treats it as sent
            }
        }

        EMsg eMsg;
        const uint8 *pHdr, *pBody;
        uint32 cbHdr, cbBody;
        bool result;
        if (UnpackRaw(pubData, cubData, eMsg, pHdr, cbHdr, pBody, cbBody, "send")) {
            SendJob(eMsg, pBody, cbBody, pHdr, cbHdr);

            if (g_SuppressSend) {
                // CloudRedirect answered this RPC locally; do not forward to
                // Valve. Report success so Steam treats the frame as sent.
                return true;
            }

            if (g_NeedReplaceSend) {
                uint32 newSize = 0;
                uint8* buf = ReplaceSendPacket(pubData, cbHdr, pHdr,
                                               g_SendNewBody, g_cbSendNewBody, &newSize);
                result = buf
                    ? oBBuildAndAsyncSendFrame(pObject, eWebSocketOpCode, buf, newSize)
                    : oBBuildAndAsyncSendFrame(pObject, eWebSocketOpCode, pubData, cubData);
            } else {
                result = oBBuildAndAsyncSendFrame(pObject, eWebSocketOpCode, pubData, cubData);
            }
        } else {
            result = oBBuildAndAsyncSendFrame(pObject, eWebSocketOpCode, pubData, cubData);
        }

        if (result && Hooks_FamilyBypass::IsActive() &&
            (eMsg == k_EMsgClientGamesPlayed || eMsg == k_EMsgClientGamesPlayedWithDataBlob)) {
            Hooks_NetPacket_FamilySharing::CaptureSendContext(
                Hooks_NetPacket_FamilySharing::FamilySendTransport::WebSocket,
                pObject, 0, pHdr, cbHdr);
        }

        return result;
    }

    HOOK_FUNC(RecvPkt, void*, void* pThis, CNetPacket* pPacket)
    {
        if (!pPacket)
            return oRecvPkt(pThis, pPacket);

        // Probe the carrier once before any helper touches it. An unknown layout means we
        // cannot locate data/size safely: leave the packet untouched and let Steam handle it.
        const NetPkt::Fields packetFields = NetPkt::Read(pPacket);
        if (!packetFields) {
            WarnUnknownPacketLayout();
            return oRecvPkt(pThis, pPacket);
        }
        {
            static std::atomic<bool> layoutLogged{ false };
            if (!layoutLogged.exchange(true)) {
                const NetPkt::Layout& layout = NetPkt::kKnownLayouts[NetPkt::ActiveLayoutIndex()];
                LOG_INFO("RecvPkt: CNetPacket 布局已确认 m_pubData=+0x{:X} m_cubData=+0x{:X}",
                         layout.dataOffset, layout.sizeOffset);
            }
        }

        Hooks_NetPacket_RichPresence::TryInject(
            pThis, pPacket,
            [](void* pT, CNetPacket* pP) -> bool { return oRecvPkt(pT, pP) != nullptr; });

        Hooks_NetPacket_Cloud::Drain(
            pThis, pPacket,
            [](void* pT, CNetPacket* pP) -> bool { return oRecvPkt(pT, pP) != nullptr; });

        Hooks_NetPacket_LegacyKey::Drain(
            pThis, pPacket,
            [](void* pT, CNetPacket* pP) -> bool { return oRecvPkt(pT, pP) != nullptr; });

        EMsg eMsg;
        const uint8 *pBody, *pHdr;
        uint32 cbBody, cbHdr;
        if (UnpackRaw(packetFields.data, packetFields.size,
                     eMsg, pHdr, cbHdr, pBody, cbBody, "recv")) {
            g_ResizedInPlace = false;
            RecvJob(eMsg, pBody, cbBody, pHdr, cbHdr);

            if (g_ResizedInPlace && g_NeedReplaceHdr) {
                // Body shrunk in-place + header changed -> full replace via pool
                ReplaceRecvPacket(pPacket,
                    g_NewHdr, g_cbNewHdr,
                    pBody, g_NewBodySize);
            } else if (g_ResizedInPlace) {
                NetPkt::Set(pPacket, packetFields.data, sizeof(MsgHdr) + cbHdr + g_NewBodySize);
            } else if (g_NeedReplaceHdr || g_NeedReplaceBody) {
                ReplaceRecvPacket(pPacket,
                    g_NeedReplaceHdr  ? g_NewHdr  : pHdr,
                    g_NeedReplaceHdr  ? g_cbNewHdr : cbHdr,
                    g_NeedReplaceBody ? g_NewBody : pBody,
                    g_NeedReplaceBody ? g_cbNewBody : cbBody);
            }
        }

        return oRecvPkt(pThis, pPacket);
    }

    // Experimental: the second outbound transport (UDP). Only installed when the
    // opt-in feature is enabled at startup. Handles only the owner_id rewrite on
    // GamesPlayed 742/5410; all other traffic and the disabled state pass through.
    HOOK_FUNC(UdpQueueEncrypt, uintptr_t,
              void* pObject, uint8* pubData, uint32 cubData, uintptr_t arg4)
    {
        if (pubData && PlausiblePtr(pubData)) {
            EMsg eMsg;
            const uint8 *pHdr, *pBody;
            uint32 cbHdr, cbBody;
            if (UnpackRaw(pubData, cubData, eMsg, pHdr, cbHdr, pBody, cbBody, "udp-send") &&
                (eMsg == k_EMsgClientGamesPlayed || eMsg == k_EMsgClientGamesPlayedWithDataBlob)) {
                CMsgClientGamesPlayed msg;
                const bool parsed = msg.ParseFromArray(pBody, cbBody);
                if (parsed &&
                    Hooks_NetPacket_FamilySharing::ApplyOwnerOverrides(msg)) {
                    const size_t encoded = msg.ByteSizeLong();
                    if (encoded <= kMaxBodySize && msg.SerializeToArray(g_SendNewBody, kMaxBodySize)) {
                        g_cbSendNewBody = static_cast<uint32>(encoded);
                        uint32 newSize = 0;
                        uint8* buf = ReplaceSendPacket(pubData, cbHdr, pHdr,
                                                       g_SendNewBody, g_cbSendNewBody, &newSize);
                        if (buf) {
                            const uintptr_t result = oUdpQueueEncrypt(pObject, buf, newSize, arg4);
                            if (result && Hooks_FamilyBypass::IsActive()) {
                                Hooks_NetPacket_FamilySharing::CaptureSendContext(
                                    Hooks_NetPacket_FamilySharing::FamilySendTransport::Udp,
                                    pObject, arg4, pHdr, cbHdr);
                            }
                            return result;
                        }
                    }
                    LOG_NETPACKET_WARN("FamilyConcurrent: UDP GamesPlayed rewrite failed ({} bytes)", encoded);
                }
                const uintptr_t result = oUdpQueueEncrypt(pObject, pubData, cubData, arg4);
                if (parsed && result && Hooks_FamilyBypass::IsActive()) {
                    Hooks_NetPacket_FamilySharing::CaptureSendContext(
                        Hooks_NetPacket_FamilySharing::FamilySendTransport::Udp,
                        pObject, arg4, pHdr, cbHdr);
                }
                return result;
            }
        }
        return oUdpQueueEncrypt(pObject, pubData, cubData, arg4);
    }

} // anonymous namespace

bool Hooks_NetPacket_FamilySharing::SendStopAck(const FamilySendContext& context)
{
    if (!Hooks_FamilyBypass::IsActive()) return false;

    CMsgProtoBufHeader header;
    if (context.protoHeader.empty() ||
        !header.ParseFromArray(context.protoHeader.data(),
                               static_cast<int>(context.protoHeader.size()))) {
        LOG_NETPACKET_WARN("FamilyConcurrent: captured GamesPlayed header is not a valid protobuf header");
        return false;
    }

    // GamesPlayed is fire-and-forget: keep the session/routing fields, drop any
    // stale correlation target, and allocate a fresh source job id per replay.
    header.clear_jobid_target();
    header.clear_target_job_name();
    header.set_jobid_source(Hooks_NetPacket_FamilySharing::NextAckJobId());

    const size_t headerBytes = header.ByteSizeLong();
    if (headerBytes == 0 || headerBytes > kMaxHdrSize) {
        LOG_NETPACKET_WARN("FamilyConcurrent: stop ack header size {} is out of range", headerBytes);
        return false;
    }

    std::vector<uint8> serializedHeader(headerBytes);
    if (!header.SerializeToArray(serializedHeader.data(), static_cast<int>(headerBytes))) {
        LOG_NETPACKET_WARN("FamilyConcurrent: failed to serialize stop ack header");
        return false;
    }

    std::vector<uint8> frame;
    if (!FamilyStopAckPolicy::BuildProtoFrame(
            static_cast<uint32_t>(k_EMsgClientGamesPlayedWithDataBlob),
            serializedHeader.data(), static_cast<uint32>(serializedHeader.size()),
            nullptr, 0, frame)) {
        LOG_NETPACKET_WARN("FamilyConcurrent: failed to assemble empty GamesPlayed frame");
        return false;
    }

    const bool udp = context.transport == Hooks_NetPacket_FamilySharing::FamilySendTransport::Udp;
    const bool sent = udp
        ? context.object != nullptr && oUdpQueueEncrypt != nullptr &&
              oUdpQueueEncrypt(context.object, frame.data(), static_cast<uint32>(frame.size()),
                               context.udpArg4) != 0
        : context.object != nullptr && oBBuildAndAsyncSendFrame != nullptr &&
              oBBuildAndAsyncSendFrame(context.object, k_eWebSocketOpCode_Binary,
                                       frame.data(), static_cast<uint32>(frame.size()));

    if (sent) {
        LOG_NETPACKET_INFO("FamilyConcurrent: sent empty GamesPlayed ack eMsg=5410 bytes={} via {}",
                           frame.size(), udp ? "udp" : "websocket");
    } else {
        LOG_NETPACKET_WARN("FamilyConcurrent: empty GamesPlayed ack send failed via {}",
                           udp ? "udp" : "websocket");
    }
    return sent;
}

namespace Hooks_NetPacket {
    LoginState GetLoginState() {
        return static_cast<LoginState>(g_loginState.load(std::memory_order_relaxed));
    }

    void Install() {
        g_loginState.store(static_cast<int>(LoginState::Unknown), std::memory_order_relaxed);
        RESOLVE_C(PchMsgNameFromEMsg);
        HOOK_BEGIN();
        INSTALL_HOOK_C(BBuildAndAsyncSendFrame);
        INSTALL_HOOK_C(RecvPkt);
        HOOK_END();

        // Experimental UDP path: opt-in only, so normal users get no extra detour.
        if (!Config::GetFamilyExperimentalConcurrent()) return;
        Hooks_NetPacket_FamilySharing::StartAckWorker();
        void* target = Hooks_FamilyBypass::ResolveTarget("UdpQueueEncrypt");
        if (!target) {
            LOG_WARN("FamilyConcurrent: UdpQueueEncrypt hook unavailable; UDP GamesPlayed owner rewrite is inactive");
            return;
        }
        oUdpQueueEncrypt = reinterpret_cast<UdpQueueEncrypt_t>(target);
        HOOK_BEGIN();
        if (!OSTPlatform::Detour::Attach(reinterpret_cast<void**>(&oUdpQueueEncrypt),
                                         reinterpret_cast<void*>(hkUdpQueueEncrypt))) {
            LOG_WARN("FamilyConcurrent: UdpQueueEncrypt detour attach failed");
            oUdpQueueEncrypt = nullptr;
            _ost_detour_transaction_ok_ = false;
        }
        HOOK_END();
    }

    void Uninstall() {
        Hooks_NetPacket_FamilySharing::StopAckWorker();
        if (oUdpQueueEncrypt) {
            UNHOOK_BEGIN();
            if (!OSTPlatform::Detour::Detach(reinterpret_cast<void**>(&oUdpQueueEncrypt),
                                             reinterpret_cast<void*>(hkUdpQueueEncrypt)))
                _ost_detour_transaction_ok_ = false;
            UNHOOK_END();
            oUdpQueueEncrypt = nullptr;
        }
        UNHOOK_BEGIN();
        UNINSTALL_HOOK(BBuildAndAsyncSendFrame);
        UNINSTALL_HOOK(RecvPkt);
        UNHOOK_END();
    }
}
