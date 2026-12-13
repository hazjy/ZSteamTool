#include "AppTicket.h"
#include "Hook/Hooks_Decryption.h"
#include "OSTPlatform/include/SteamCredentialStore.h"
#include "Utils/Config/Config.h"
#include "Utils/Config/LuaConfig.h"
#include "Utils/Logging/Log.h"

namespace AppTicket {
    constexpr size_t kSteamIdTicketMinimumSize = 16;

    static uint64_t GetSteamIDFromCredentialStore(AppId_t appId) {
        uint64_t steamId = 0;
        const auto status = OSTPlatform::SteamCredentialStore::GetSteamId(appId, steamId);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_TRACE("GetSpoofSteamID for AppId {}: SteamID unavailable in credential store ({})",
                      appId, OSTPlatform::SteamCredentialStore::ToString(status));
            return 0;
        }

        LOG_DEBUG("GetSpoofSteamID for AppId {}: SteamID credential -> 0x{:X}({})", appId, steamId, steamId);
        return steamId;
    }

    std::vector<uint8_t> GetAppOwnershipTicketFromCredentialStore(AppId_t appId) {
        // exclude those appids that are not in addappid
        // 第二个参数传 false：只问「是否在 lua 里」，不看 Steam 认不认拥有。默认值会把
        // MarkOwned 过的 app（真拥有）排除，导致正版账号反而读不到自己落下的票。
        if (!LuaConfig::HasDepot(appId, false)) {
            LOG_DEBUG("GetAppOwnershipTicketFromCredentialStore for AppId {}: not in addappid, skip", appId);
            return {};
        }
        std::vector<uint8_t> ticket;
        const auto status = OSTPlatform::SteamCredentialStore::GetAppTicket(appId, ticket);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_TRACE("Read App Ownership Ticket for AppId {}: cached credential unavailable ({})",
                      appId, OSTPlatform::SteamCredentialStore::ToString(status));
            return {};
        }

        LOG_INFO("Successfully retrieved App Ownership Ticket from credential store, AppId: {}, Ticket Size: {}", appId, ticket.size());
        return ticket;
    }

    // 伪造票的"供体"：原先固定用 AppId 7 的缓存票 —— 7 的票缺失或失效时整条链就断
    // （表现为非 Denuvo 假入库游戏启动即 54）。按可靠性依次试：228980（Steamworks
    // 运行库，几乎必有）、480（Spacewar）、7（旧供体，保留兼容）。
    // upstream 8b4f5e0 走了 provider 注入 + 基线梯度的写法，这里只要梯度，不引入那层间接。
    constexpr AppId_t kSourceAppIdLadder[] = { 228980, 480, 7 };

    // Exploit steamdrmp's off-by-four ticket parsing vulnerability:
    static std::vector<uint8_t> ForgeLocalAppOwnershipTicket(AppId_t appId) {
        for (AppId_t sourceAppId : kSourceAppIdLadder) {
            std::vector<uint8_t> source = Hooks_Decryption::GetCacheAppOwnershipTicket(sourceAppId);
            if (source.size() <= kAppTicketSignatureSize) continue;

            const size_t signedSize = source.size() - kAppTicketSignatureSize;
            // 供体签名前的内容太短时，伪造出来的票连 appid 都装不下，游戏读不了。
            if (signedSize < kAppTicketMinimumValidSize) continue;
            std::vector<uint8_t> ticket;
            ticket.reserve(source.size() + sizeof(AppId_t));
            ticket.insert(ticket.end(), source.begin(), source.begin() + signedSize);

            const uint8_t* appIdBytes = reinterpret_cast<const uint8_t*>(&appId);
            ticket.insert(ticket.end(), appIdBytes, appIdBytes + sizeof(AppId_t));
            ticket.insert(ticket.end(), source.begin() + signedSize, source.end());

            LOG_INFO("Forged App Ownership Ticket, AppId: {}, SourceAppId: {}, Physical Size: {}, Total Size: {}",
                     appId, sourceAppId, ticket.size(), source.size());
            return ticket;
        }
        LOG_DEBUG("ForgeLocalAppOwnershipTicket for AppId {}: no source appticket", appId);
        return {};
    }

    bool GetAppOwnershipTicket(AppId_t appId, AppOwnershipTicket& ticket, AppTicketSource source) {
        ticket = {};
        
        if (source == AppTicketSource::CredentialStoreOnly || source == AppTicketSource::CredentialStoreThenForge) {
            ticket.data = GetAppOwnershipTicketFromCredentialStore(appId);
            // 只判"非空且至少 4 字节"是不够的：凭据库里的票可能偏短或首 4 字节被写坏，
            // 那样按下面的正常偏移交给游戏，游戏会读到界外 —— SteamStub 直接报 54。
            // 因此要求长度够装下 appid，且签名偏移/长度确实落在票内。
            if (!ticket.data.empty() && ticket.data.size() >= kAppTicketMinimumValidSize) {
                ticket.totalSize = static_cast<uint32>(ticket.data.size());
                ticket.appIdOffset = kAppTicketAppIdOffset;
                ticket.steamIdOffset = kAppTicketSteamIdOffset;
                ticket.signatureOffset = *reinterpret_cast<const uint32*>(ticket.data.data());
                ticket.signatureSize = kAppTicketSignatureSize;
                const bool boundsOk =
                    ticket.signatureOffset <= ticket.totalSize &&
                    ticket.signatureSize <= ticket.totalSize - ticket.signatureOffset &&
                    (ticket.appIdOffset + sizeof(AppId_t)) <= ticket.totalSize;
                if (boundsOk) return true;
                LOG_WARN("AppTicket: corrupted ticket bounds for appId={} (size={}, sigOffset={}, sigSize={}), discarding",
                         appId, ticket.totalSize, ticket.signatureOffset, ticket.signatureSize);
                ticket = {};
            } else if (!ticket.data.empty()) {
                LOG_WARN("AppTicket: ticket for appId={} too short ({} bytes, need {}), discarding",
                         appId, ticket.data.size(), kAppTicketMinimumValidSize);
                ticket = {};
            }
        }

        if (source == AppTicketSource::CredentialStoreOnly) return false;

        ticket.data = ForgeLocalAppOwnershipTicket(appId);
        if (ticket.data.empty()) return false;

        ticket.totalSize = static_cast<uint32>(ticket.data.size() - sizeof(AppId_t));
        ticket.appIdOffset = ticket.totalSize - kAppTicketSignatureSize;
        ticket.steamIdOffset = kAppTicketSteamIdOffset;
        ticket.signatureOffset = ticket.appIdOffset + sizeof(AppId_t);
        ticket.signatureSize = kAppTicketSignatureSize;
        return true;
    }

    std::vector<uint8_t> GetEncryptedTicketFromCredentialStore(AppId_t appId) {
        LOG_DEBUG("appid={}", appId);    
        // exclude those appids that are not in addappid
        // 同上：不看 owned，只看是否在 lua 里，否则真拥有账号取不到自己的加密票。
        if (!LuaConfig::HasDepot(appId, false)) {
            LOG_DEBUG("GetEncryptedTicketFromCredentialStore for AppId {}: not in addappid, skip", appId);
            return {};
        }
        std::vector<uint8_t> ticket;
        const auto status = OSTPlatform::SteamCredentialStore::GetETicket(appId, ticket);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_TRACE("Read Encrypted App Ticket for AppId {}: cached credential unavailable ({})",
                      appId, OSTPlatform::SteamCredentialStore::ToString(status));
            return {};
        }

        LOG_INFO("Successfully retrieved Encrypted App Ticket from credential store, AppId: {}, Ticket Size: {}", appId, ticket.size());
        return ticket;
    }

    bool WriteAppOwnershipTicket(AppId_t appId, const std::vector<uint8_t>& data) {
        // we can't execlude appids here 
        const auto status = OSTPlatform::SteamCredentialStore::WriteAppTicket(appId, data);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_ERROR("Failed to write AppTicket for AppId {} to credential store: {}",
                      appId, OSTPlatform::SteamCredentialStore::ToString(status));
            return false;
        }

        LOG_INFO("Wrote AppTicket for AppId {} ({} bytes)", appId, data.size());
        return true;
    }

    bool WriteEncryptedTicket(AppId_t appId, const std::vector<uint8_t>& data) {
        // we can't execlude appids here 
        const auto status = OSTPlatform::SteamCredentialStore::WriteETicket(appId, data);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_ERROR("Failed to write ETicket for AppId {} to credential store: {}",
                      appId, OSTPlatform::SteamCredentialStore::ToString(status));
            return false;
        }

        LOG_INFO("Wrote ETicket for AppId {} ({} bytes)", appId, data.size());
        return true;
    }

    bool WriteSteamID(AppId_t appId, uint64_t steamId) {
        const auto status = OSTPlatform::SteamCredentialStore::WriteSteamId(appId, steamId);
        if (status != OSTPlatform::SteamCredentialStore::Status::Ok) {
            LOG_ERROR("Failed to write SteamID for AppId {} to credential store: {}",
                      appId, OSTPlatform::SteamCredentialStore::ToString(status));
            return false;
        }

        LOG_INFO("Wrote SteamID for AppId {} ({})", appId, steamId);
        return true;
    }

    bool CaptureServerAppTicket(AppId_t appId, const std::vector<uint8_t>& data) {
        // A real Valve-signed ticket is what makes an account switch work: the bytes
        // carry the issuing account's SteamID and signature, so the auth window can
        // serve them verbatim and report the matching identity. Never persist
        // something that fails the basic layout checks.
        if (data.size() < kAppTicketMinimumValidSize || data.size() > 1024) {
            LOG_WARN("CaptureServerAppTicket: AppId {} ticket size {} out of range, skip", appId, data.size());
            return false;
        }

        const uint64_t steamId = ExtractSteamIdFromTicketBytes(data);
        if (steamId == 0) {
            LOG_WARN("CaptureServerAppTicket: AppId {} ticket has no SteamID, skip", appId);
            return false;
        }

        std::vector<uint8_t> existing;
        const auto status = OSTPlatform::SteamCredentialStore::GetAppTicket(appId, existing);
        if (status == OSTPlatform::SteamCredentialStore::Status::Ok && existing == data) {
            LOG_TRACE("CaptureServerAppTicket: AppId {} store already holds this ticket, skip", appId);
            return false;
        }

        if (!WriteAppOwnershipTicket(appId, data)) return false;
        WriteSteamID(appId, steamId);
        LOG_INFO("CaptureServerAppTicket: AppId {} captured real ticket ({} bytes, steamid={})",
                 appId, data.size(), steamId);
        return true;
    }

    uint64_t ExtractSteamIdFromTicketBytes(const std::vector<uint8_t>& ticket) {
        // Layout: ticket bytes start with [uint32 Size][uint32 Version][uint64 SteamID][...].
        if (ticket.size() < kSteamIdTicketMinimumSize) return 0;
        return reinterpret_cast<const uint64_t*>(ticket.data())[1];
    }

    uint64_t GetSpoofSteamID(AppId_t appId) {
        // exclude those appids that are not in addappid
        // 同上：真拥有账号被 MarkOwned 之后默认值会返回 false，窗口内就不伪装了。
        if (!LuaConfig::HasDepot(appId, false)) {
            LOG_DEBUG("GetSpoofSteamID for AppId {}: not in addappid, skip spoofing", appId);
            return 0;
        }

        // [本地补丁 2026-09-13] compat：凭证库 SteamID 优先（BST 现行行为不变）。
        // normal：只认票据内身份 —— 注册表 Apps\<appid>\SteamID 是旧 compat 运行
        // 写进去的“当时登录账号”，在 normal 下拿它做窗口内身份会和票据里的出票
        // 账号对不上（Denuvo 交叉校验 → 012/54）。票据字节才是许可的真正身份。
        if (Config::GetDenuvoMode() == Config::DenuvoMode::Compat) {
            const uint64_t credentialSteamID = GetSteamIDFromCredentialStore(appId);
            if (credentialSteamID != 0) {
                return credentialSteamID;
            }
        }

        // The SteamID baked into the cached AppOwnershipTicket is the same
        // one Steam itself uses for this app — pull it straight out of the
        // ticket so spoofed responses match what the DRM layer expects.
        const uint64_t steamID = ExtractSteamIdFromTicketBytes(GetAppOwnershipTicketFromCredentialStore(appId));
        if (steamID) {
            LOG_DEBUG("GetSpoofSteamID for AppId {}: -> 0x{:X}({})", appId, steamID, steamID);
        }
        return steamID;
    }
}
