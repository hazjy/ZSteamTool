#include "Pipe/Features/DenuvoAuth/DenuvoAuth.h"

 #include "Hook/Hooks_Decryption.h"
 #include "Pipe/Features/DenuvoAuth/ProtectionScan.h"
 #include "Utils/Logging/Log.h"
 #include "Utils/Tickets/AppTicket.h"
 #include "Utils/Config/LuaConfig.h"
 
 #include <cstring>
 #include <optional>
 #include <unordered_map>
 #include <vector>

namespace PipeManager::DenuvoAuth {
namespace {

    constexpr uint32 kEndDenuvoVerificationHandshake = 2;

    enum class Stage {
        None,
        Authorizing,
        EndAuthorization,
    };

    const char* ToString(Stage stage) {
        switch (stage) {
        case Stage::None:             return "None";
        case Stage::Authorizing:      return "Authorizing";
        case Stage::EndAuthorization: return "EndAuthorization";
        }
        return "?";
    }

    struct ProcessAuth {
        bool scanned = false;
        bool denuvo = false;
        Stage stage = Stage::None;
        uint32 pid = 0;
        uint32 handshakeCount = 0;

        std::optional<PipeKey> authorizationPipe;
        AppId_t authorizedAppId = k_uAppIdInvalid;

        std::string DebugString() const {
            return std::format("denuvo={} stage={} handshakeCount={} auth_appid={} pid={}",
                               denuvo, ToString(stage), handshakeCount, authorizedAppId, pid);
        }

        void OnHandshake(const PipeContext& ctx, const PipeKey& pipeKey) {
            ++handshakeCount;

            if (!denuvo) {
                stage = Stage::None;
                return;
            }

            if (!authorizationPipe.has_value()) {
                authorizationPipe = pipeKey;
                authorizedAppId = ctx.appId;
                pid = ctx.process.pid;
                stage = Stage::Authorizing;
                LOG_PIPE_INFO("DenuvoAuth: authorization pipe selected {}", this->DebugString());
            }

            if (stage == Stage::Authorizing &&
                handshakeCount >= kEndDenuvoVerificationHandshake) {
                stage = Stage::EndAuthorization;
                LOG_PIPE_INFO("DenuvoAuth: authorization window ended {}", this->DebugString());
                 // 配置里有这个 app，就把这次验证用到的票和身份整套存下来。只存身份
                 // 不够：切号之后本地没有这个游戏的票，D 加密要验票时无票可用；分开
                 // 存的票和身份还可能来自不同账号，交叉校验直接失败。
                 // 判据只看「该 app 在内核管辖的 lua 里」：HasDepot 默认 checkOwned=true
                 // 会把 Steam 认自己拥有的 app 排掉（MarkOwned 之后返回 false），那等于
                 // 让正版号永远落不了票。
                 if (LuaConfig::HasDepot(authorizedAppId, false)) {
                     PersistAuthorization(authorizedAppId);
                 }
            }
        }

        bool CanUseAuthorizedIdentity(const PipeKey& key) const {
            return denuvo && stage == Stage::Authorizing && authorizationPipe == key;
        }

         // 把这次验证用到的票和身份整套写进凭据库，供切号后直接使用。三样必须同源：
         // 所有权票、加密票、身份。摘自 huanyuejue/OpenSteamTool f09a397，按本仓库
         // 的结构改写（见 THIRD-PARTY-NOTICES.md）。
         void PersistAuthorization(AppId_t appId) const {
             if (appId == k_uAppIdInvalid) {
                 LOG_PIPE_WARN("DenuvoAuth: persist skipped without auth app");
                 return;
             }
 
             // 所有权票从 Steam 的 ConfigStore 现取，不读凭据库：那里可能躺着别的
             // 账号留下的旧值，再存一遍等于把过期数据固化下去。加密票由
             // GetEncryptedAppTicket 的原生路径抄进凭据库，这里读回的就是本次会话
             // 刚签的那张。
             const std::vector<uint8_t> appTicket = Hooks_Decryption::GetCacheAppOwnershipTicket(appId);
             const std::vector<uint8_t> eTicket = AppTicket::GetEncryptedTicketFromCredentialStore(appId);
 
             // 票太短就读不出身份，存下来只会让下次启动的身份和票对不上，宁可不写。
             if (appTicket.size() < AppTicket::kAppTicketSteamIdOffset + sizeof(uint64_t)) {
                 LOG_PIPE_WARN("DenuvoAuth: persist skipped, appticket too short appid={} size={}",
                               appId, appTicket.size());
                 return;
             }
 
             uint64_t steamId = 0;
             std::memcpy(&steamId, appTicket.data() + AppTicket::kAppTicketSteamIdOffset, sizeof(steamId));
             if (steamId == 0) {
                 LOG_PIPE_WARN("DenuvoAuth: persist skipped, appticket has no owner appid={}", appId);
                 return;
             }
 
             // 三样各自独立写入：失败的那项只影响下次切号能不能用，不破坏现有数据。
             // eticket 缺失不算失败：不少标题根本不请求它（红色沙漠整场没有 5526/5527），
             // 这类标题库里没有 eticket 是正常状态，不该每次启动都报一条 incomplete。
             const bool hasEticket = !eTicket.empty();
             const bool appOk = AppTicket::WriteAppOwnershipTicket(appId, appTicket);
             const bool idOk  = AppTicket::WriteSteamID(appId, steamId);
             const bool eOk   = hasEticket && AppTicket::WriteEncryptedTicket(appId, eTicket);

             LOG_PIPE_INFO("DenuvoAuth: persisted authorization appid={} steamid={} appticket={}({}) eticket={}",
                           appId, steamId, appTicket.size(), appOk,
                           hasEticket ? std::format("{}({})", eTicket.size(), eOk) : std::string("absent"));
             if (!appOk || !idOk || (hasEticket && !eOk)) {
                 LOG_PIPE_WARN("DenuvoAuth: persist incomplete appid={} app={} id={} eticket={}",
                               appId, appOk, idOk, hasEticket ? eOk : true);
             }
         }
    };

    // All access runs on the single Steam IPC thread, so these need no lock.
    std::unordered_map<ProcessKey, ProcessAuth, ProcessKeyHash> g_processAuth;
    std::unordered_map<PipeKey, ProcessKey, PipeKeyHash> g_pipeProcess;

    ProcessAuth* FindAuthForPipe(const PipeKey& pipeKey) {
        const auto pipeIt = g_pipeProcess.find(pipeKey);
        if (pipeIt == g_pipeProcess.end()) return nullptr;

        const auto authIt = g_processAuth.find(pipeIt->second);
        return authIt == g_processAuth.end() ? nullptr : &authIt->second;
    }

    void EnsureScanned(ProcessAuth& auth, const ProcessKey& process, AppId_t appId) {
        if (auth.scanned) {
            LOG_PIPE_TRACE("DenuvoAuth: reusing cached protection result {} denuvo={}",
                           process.DebugString(), auth.denuvo);
            return;
        }

        auth.scanned = true;
        if (LuaConfig::IsForcedDenuvo(appId)) {
            auth.denuvo = true;
            LOG_PIPE_INFO("DenuvoAuth: forcedenuvo appid={} — skipping ProtectionScan", appId);
        } else {
            auth.denuvo = ScanProtection(process.pid).denuvoDetected;
        }
        if (!auth.denuvo) auth.stage = Stage::None;
    }

} // namespace

void Apply(const PipeContext& ctx) {
    if (!ctx.gameProcess || !ctx.trackedApp) return;

    const PipeKey pipeKey = MakePipeKey(ctx.pipe);
    if (!pipeKey.IsValid()) return;

    ProcessAuth& auth = g_processAuth[ctx.process];
    g_pipeProcess[pipeKey] = ctx.process;

    EnsureScanned(auth, ctx.process, ctx.appId);
    auth.OnHandshake(ctx, pipeKey);
}

bool IsAuthorizedPipe(const CPipeClient* pipe) {
    if (!pipe) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not in authorization window: null pipe");
        return false;
    }

    const PipeKey pipeKey = MakePipeKey(pipe);
    const ProcessAuth* auth = FindAuthForPipe(pipeKey);
    if (!auth) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not tracked by DenuvoAuth {}", pipeKey.DebugString());
        return false;
    }

    if (!auth->CanUseAuthorizedIdentity(pipeKey)) {
        LOG_PIPE_TRACE("DenuvoAuth: pipe not in authorization window {} {}", pipeKey.DebugString(), auth->DebugString());
        return false;
    }
    LOG_PIPE_INFO("DenuvoAuth: pipe in authorization window {} {}", pipeKey.DebugString(), auth->DebugString());
    return true;
}

} // namespace PipeManager::DenuvoAuth
