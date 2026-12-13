#include "Hooks_IPC.h"
#include "Hooks_IPC_ISteamUser.h"
#include "PendingAPICalls.h"
#include "Utils/Tickets/AppTicket.h"
#include "Utils/Tickets/EticketClient.h"
#include "Pipe/PipeManager.h"
#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"
#include "Utils/Logging/Log.h"
#include "Hooks_Misc.h"
#include "Utils/Config/LuaConfig.h"
#include "Utils/Config/Config.h"
#include "Hooks_Package.h"

#include <algorithm>
#include <span>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace {
    using namespace IPCMessages::IClientUser;

    // Fresh, nonce-bound etickets minted on-demand in RequestEncryptedAppTicket
    // (keyed by appId) and consumed by GetEncryptedAppTicket on the same launch.
    // Lets the strict-Denuvo path serve a ticket matching the launch nonce while
    // keeping GetEncryptedAppTicket's credential-store serve as the fallback.
    std::mutex g_freshEticketMutex;
    std::unordered_map<AppId_t, std::vector<uint8_t>> g_freshEticket;

    // Capture the ticket Steam itself just returned — only reached when the
    // credential store had nothing to serve (the store branch above returns
    // early otherwise). Gated on a genuine license so fake-library apps never
    // persist a stale/forged ticket. Mirrors the 858 handler's capture, so a
    // launch that only goes through IPC still fills the store.
    void CaptureOrigOwnershipTicket(CUtlBuffer* pWrite, const GetAppOwnershipTicketExtendedDataReq& req, AppId_t appId)
    {
         // HasDepot 默认 checkOwned=true 会把 Steam 认自己拥有的 app 排掉（MarkOwned
         // 之后返回 false），与这里「genuine license」的意图相反；只问「该 app 是否在
         // 内核管辖的 lua 里」。HasValidLicense 保留：IPC 路径拿不到服务端的 eresult，
         // 本地许可集合是唯一信号。
         const bool tracked  = LuaConfig::HasDepot(appId, false);
         const bool licensed = Hooks_Package::HasValidLicense(appId);
         if (!tracked || !licensed) {
             LOG_IPC_DEBUG("CaptureOrigOwnershipTicket: AppId={} skipped (tracked={} licensed={})",
                           appId, tracked, licensed);
             return;
         }

        GetAppOwnershipTicketExtendedDataResp orig{pWrite, static_cast<size_t>(req.cbMaxTicket())};
        if (!orig.ok() || orig.returnValue() == 0) return;

        const auto span = orig.pTicket();
        const size_t size = (std::min)(span.size(), static_cast<size_t>(orig.returnValue()));
        if (size < AppTicket::kAppTicketMinimumValidSize) return;

        AppTicket::CaptureServerAppTicket(appId, std::vector<uint8_t>(span.data(), span.data() + size));
    }

    // [Post-Handler]: IClientUser::GetSteamID
    void HandlerPost_IClientUser_GetSteamID(CPipeClient* pipe,CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();
        GetSteamIDResp resp{pWrite};
        if (!resp.ok()) return;

        // [本地补丁 2026-09-13] 身份一致性 / Identity coherence.
        // normal (默认) = 上游 OpenSteamTool 语义：只在 Denuvo 授权窗口内伪装成
        // 出票账号（窗口内需要它去比对 eticket/offline license），窗口外一律返回
        // 当前登录账号 —— 游戏按 SteamID 派生的用户数据（存档目录/云存档/设置）
        // 因此始终绑定玩家自己的账号，从结构上杜绝“存档跑到出票账号名下”。
        // compat = BST 现行行为（整场伪装），供窗口外仍会复验 SteamID 的严格标题
        // 使用；代价是该游戏的用户数据会绑定出票账号。
        const bool compatIdentity = Config::GetDenuvoMode() == Config::DenuvoMode::Compat;
        if (!compatIdentity && !PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)) {
            LOG_IPC_TRACE("IClientUser::GetSteamID: AppId={} not in authorization window (normal mode), skip spoofing", appId);
            return;
        }

        const uint64 spoofed = AppTicket::GetSpoofSteamID(appId);
        if (!spoofed) {
            return;
        }

        LOG_IPC_DEBUG("IClientUser::GetSteamID: AppId={} Original: {} -> Spoofed: 0x{:X}({})", 
                        appId,resp.DebugString(),spoofed, spoofed);
        resp.set_returnValue(spoofed);
    }

    // [Post-Handler]: IClientUser::GetAppOwnershipTicketExtendedData
    void HandlerPost_IClientUser_GetAppOwnershipTicketExtendedData(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        GetAppOwnershipTicketExtendedDataReq req{pRead};
        if (!req.ok()) return;

        LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData:{}", req.DebugString());
        if (req.cbMaxTicket() < 0) return;

        AppTicket::AppOwnershipTicket ticket{};
        AppId_t appId = req.unAppID() == Hooks_Misc::SessionAppId() ? Hooks_Misc::ResolveAppId() : req.unAppID();
        
        AppTicket::AppTicketSource ticketSource;
        if (PipeManager::DenuvoAuth::IsAuthorizedPipe(pipe)) {
            ticketSource = AppTicket::AppTicketSource::CredentialStoreOnly;
        } else if (Config::GetDenuvoMode() == Config::DenuvoMode::Compat) {
            // Outside the auth window: prefer credential-store ticket (pool SteamID)
            // over ForgeOnly (which uses app 7's ticket and carries the real SteamID).
            // When the 858 network spoof is also active, both paths must agree on the
            // same SteamID or Denuvo cross-checks them and rejects (error 54).
            LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} not in authorization window, credential store preferred", appId);
            ticketSource = AppTicket::AppTicketSource::CredentialStoreThenForge;
        } else {
            // [本地补丁 2026-09-13] normal：窗口外与上游一致用 ForgeOnly。forge 票取自
            // app 7 的缓存票，身份=当前登录账号，与窗口外 GetSteamID 返回的真实账号一致 ——
            // 这是“身份不分裂”的另一半（compat 下这两者都指向出票账号）。
            LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} not in authorization window (normal mode), forge only", appId);
            ticketSource = AppTicket::AppTicketSource::ForgeOnly;
        }        
        if (!AppTicket::GetAppOwnershipTicket(appId, ticket, ticketSource)) {
            CaptureOrigOwnershipTicket(pWrite, req, appId);
            return;
        }

        if (ticket.data.size() > static_cast<size_t>(req.cbMaxTicket())) {
            LOG_IPC_WARN("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} ticket too large ({} bytes) for buffer ({} bytes)",
                         appId, ticket.data.size(), req.cbMaxTicket());
            return;
        }

        // steamclient 回"最小失败响应"时 m_Put 很小，直接构造响应会 Fits() 失败、
        // 补丁被静默丢弃（游戏侧永远拿不到 OK）。写之前先保证容量够。
        const uint32 ticketExtCapacity = static_cast<uint32>(sizeof(uint32))       // EIPCResult
                                       + static_cast<uint32>(sizeof(uint32))       // returnValue
                                       + static_cast<uint32>(req.cbMaxTicket())    // pTicket
                                       + static_cast<uint32>(sizeof(uint32) * 4);  // 四个偏移/长度
        if (pWrite && pWrite->m_Put < static_cast<int>(ticketExtCapacity)) {
            if (!Hooks_Misc::EnsureBufferCapacity(pWrite, ticketExtCapacity, true)) {
                LOG_IPC_DEBUG("GetAppOwnershipTicketExtendedData: AppId={} - failed to ensure buffer size", appId);
                return;
            }
        }

        GetAppOwnershipTicketExtendedDataResp resp{pWrite, static_cast<size_t>(req.cbMaxTicket())};
        if (!resp.ok()) return;

        resp.set_returnValue(ticket.totalSize);
        if (!resp.set_pTicket(ticket.data)) return;
        resp.set_piAppId(ticket.appIdOffset);
        resp.set_piSteamId(ticket.steamIdOffset);
        resp.set_piSignature(ticket.signatureOffset);
        resp.set_pcbSignature(ticket.signatureSize);

        LOG_IPC_DEBUG("IClientUser::GetAppOwnershipTicketExtendedData: AppId={} {}", 
                        appId,resp.DebugString());
    }

    // [Post-Handler]: IClientUser::RequestEncryptedAppTicket
    // Reads the hAsyncCall steamclient already wrote into the response,
    // so we know which AppId to mint an eticket for in GetAPICallResult.
    void HandlerPost_IClientUser_RequestEncryptedAppTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        RequestEncryptedAppTicketResp resp{pWrite};
        if (!resp.ok()) return;

        AppId_t appId = Hooks_Misc::ResolveAppId();

        // Strict Denuvo passes a per-launch nonce (pData) here and rejects a
        // stale/cached ticket (88500012). Try an on-demand mint bound to that
        // exact nonce; cache it for GetEncryptedAppTicket. Any failure falls
        // through to the static credential store below.
        {
            RequestEncryptedAppTicketReq req{pRead};
            std::span<const uint8_t> nonce;
            if (req.ok()) nonce = req.pData();
            // Whatever account the registry's current static ticket already
            // belongs to (0 if none) — lets the backend pin the mint to that
            // SAME account instead of risking a different pool pick.
            const uint64_t existingSteamId = AppTicket::ExtractSteamIdFromTicketBytes(
                AppTicket::GetAppOwnershipTicketFromCredentialStore(appId));
            // Mint a fresh eticket whenever the credential store already has a ticket
            // for this app (existingSteamId != 0). The minted eticket is pinned to
            // the same pool account via existingSteamId, which matches GetSteamID's
            // spoof (also sourced from the credential store via CredentialStoreThenForge)
            // — no error-54 risk. This fixes error 05 for games launched more than
            // 30 min after activation (stored ticket expired, fresh mint is current).
            if (existingSteamId != 0) {
                if (auto fresh = EticketClient::FetchFreshEticket(appId, nonce, existingSteamId)) {
                    std::lock_guard<std::mutex> lock(g_freshEticketMutex);
                    g_freshEticket[appId] = std::move(*fresh);
                } else {
                    // 铸造失败时丢掉本会话内上一次启动留下的旧票：它绑的是旧 nonce，
                    // 严格 Denuvo 会拒（88500012）。清掉后 GetEncryptedAppTicket 回落到
                    // 凭据库票，行为与"从未铸造过"一致。
                    std::lock_guard<std::mutex> lock(g_freshEticketMutex);
                    g_freshEticket.erase(appId);
                }
            }
        }

        bool haveFresh;
        {
            std::lock_guard<std::mutex> lock(g_freshEticketMutex);
            haveFresh = g_freshEticket.find(appId) != g_freshEticket.end();
        }

        std::vector<uint8_t> ticket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
        if (ticket.empty() && !haveFresh) {
            LOG_IPC_DEBUG("RequestEncryptedAppTicket: AppId={} - no cached eticket, skip", appId);
            return;
        }

        const SteamAPICall_t hAsyncCall = resp.returnValue();
        PendingAPICalls::RecordEncryptedTicket(hAsyncCall, appId);
        LOG_IPC_DEBUG("RequestEncryptedAppTicket: AppId={} hAsyncCall=0x{:X} - recorded (fresh={})",
                      appId, hAsyncCall, haveFresh);
    }

    // Steam 原生签发的加密票，为空表示这次没有。票里带着 D 加密真正需要的授权
    // 信息：有许可的账号能拿到、纯假入库拿不到，所以必须趁有许可时抄一份进凭据库，
    // 切号之后才有得用。摘自 huanyuejue/OpenSteamTool f09a397。
    std::vector<uint8_t> TakeNativeEncryptedTicket(CUtlBuffer* pWrite)
    {
        if (!pWrite) return {};

        GetEncryptedAppTicketResp native{pWrite};
        if (!native.ok() || !native.returnValue()) return {};

        const uint32_t size = native.pcbTicket();
        if (size == 0 || size > 4096) return {};

        const auto raw = native.pTicket();
        if (raw.size() < size) return {};

        return std::vector<uint8_t>(raw.data(), raw.data() + size);
    }

    // [Post-Handler]: IClientUser::GetEncryptedAppTicket
    void HandlerPost_IClientUser_GetEncryptedAppTicket(CPipeClient* pipe, CUtlBuffer* pRead, CUtlBuffer* pWrite)
    {
        AppId_t appId = Hooks_Misc::ResolveAppId();

         // Steam 自己给出票了，说明当前账号本来就有这个游戏的许可，响应里就是可用的
         // 票，原样放行；同时抄一份进凭据库供切号使用。不要拿库里的旧票替换它 ——
         // 那可能来自别的账号，和本次会话对不上。
         // 摘自 huanyuejue/OpenSteamTool f09a397（见 THIRD-PARTY-NOTICES.md）。
         const std::vector<uint8_t> native = TakeNativeEncryptedTicket(pWrite);
         if (!native.empty()) {
             if (AppTicket::WriteEncryptedTicket(appId, native)) {
                 LOG_IPC_INFO("GetEncryptedAppTicket: AppId={} stored native eticket ({} bytes)",
                              appId, native.size());
             }
             bool haveFresh = false;
             {
                 std::lock_guard<std::mutex> lock(g_freshEticketMutex);
                 haveFresh = g_freshEticket.find(appId) != g_freshEticket.end();
             }
             if (!haveFresh) {
                 LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} native ticket present, keep it", appId);
                 return;
             }
             // 本会话铸造过绑 nonce 的票时以它为准（严格 Denuvo 只认那个 nonce），
             // 继续走下面的覆盖逻辑。
         }
 
        // Prefer a fresh nonce-bound ticket minted in RequestEncryptedAppTicket;
        // fall back to the static credential-store ticket (titles that don't
        // need the on-demand path keep working unchanged).
        std::vector<uint8_t> ticket;
        {
            std::lock_guard<std::mutex> lock(g_freshEticketMutex);
            auto it = g_freshEticket.find(appId);
            if (it != g_freshEticket.end()) ticket = it->second;
        }
        const bool fromFresh = !ticket.empty();
        if (ticket.empty()) {
            ticket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
        }
        if (ticket.empty()) {
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} - no cached eticket, skip", appId);
            return;
        }
        LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} serving source={}", appId, fromFresh ? "fresh" : "store");

        uint32 ticketSize = static_cast<uint32>(ticket.size());
        uint32 newCapacity = pWrite->Capacity() + ticketSize;
        if (!Hooks_Misc::EnsureBufferCapacity(pWrite, newCapacity,true)) {
            LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} - failed to ensure buffer size", appId);
            return;
        }

        GetEncryptedAppTicketResp resp{pWrite};
        if (!resp.ok()) return;

        resp.set_returnValue(true);
        resp.set_pcbTicket(ticketSize);
        if (!resp.set_pTicket(ticket)) return;

        LOG_IPC_DEBUG("GetEncryptedAppTicket: AppId={} {}", appId, resp.DebugString());
    }

} // namespace

namespace Hooks_IPC_ISteamUser {
    void Register() {
        IPCHandlerEntry UserEntries[] = {
            ADD_IPC_POST_HANDLER(IClientUser, GetSteamID),
            ADD_IPC_POST_HANDLER(IClientUser, GetAppOwnershipTicketExtendedData),
            ADD_IPC_POST_HANDLER(IClientUser, RequestEncryptedAppTicket),
            ADD_IPC_POST_HANDLER(IClientUser, GetEncryptedAppTicket),
        };
        Hooks_IPC::RegisterHandlers(UserEntries);
    }
}
