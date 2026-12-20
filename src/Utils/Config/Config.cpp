#include "Config.h"
#include "Utils/Logging/Log.h"
#include "Utils/SteamMetadata/ManifestClient.h"

#include <toml++/toml.hpp>

#include <filesystem>
#include <mutex>

namespace Config {
namespace {

    struct Snapshot {
        std::string manifestProvider = "opensteamtool";
        ManifestTimeouts manifestTimeouts;
        LogLevel logLevel = LogLevel::Debug;
        std::string logDir;
        std::vector<std::string> luaPaths;
        std::vector<std::string> remoteUrlTemplates;
        bool remoteForceRefresh = false;
        bool statsEnableApi = true;
        std::string presenceDisplay = "spacewar";
        bool updateEnabled = true;
        std::vector<InjectDll> injectDlls;
        CloudSettings cloud;
        DenuvoMode denuvoMode = DenuvoMode::Normal;
        bool onlinefixEnvSession = true;
        bool familyExperimentalConcurrent = false;
    };

    std::mutex g_mutex;
    bool g_loadedOnce = false;

    const char* ToString(LogLevel level) {
        switch (level) {
        case LogLevel::Trace: return "trace";
        case LogLevel::Debug: return "debug";
        case LogLevel::Info:  return "info";
        case LogLevel::Warn:  return "warn";
        case LogLevel::Error: return "error";
        }
        return "???";
    }

    Snapshot MakeDefaultSnapshot(const std::string& configPath) {
        Snapshot snapshot;
        std::filesystem::path p(configPath);
        snapshot.logDir = (p.parent_path() / "opensteamtool").string();
        return snapshot;
    }

    void ApplySnapshot(const Snapshot& snapshot) {
        manifestTimeoutResolve = snapshot.manifestTimeouts.resolve;
        manifestTimeoutConnect = snapshot.manifestTimeouts.connect;
        manifestTimeoutSend    = snapshot.manifestTimeouts.send;
        manifestTimeoutRecv    = snapshot.manifestTimeouts.recv;
        logLevel               = snapshot.logLevel;
        logDir                 = snapshot.logDir;
        luaPaths               = snapshot.luaPaths;
        remoteUrlTemplates     = snapshot.remoteUrlTemplates;
        remoteForceRefresh     = snapshot.remoteForceRefresh;
        statsEnableApi         = snapshot.statsEnableApi;
        presenceDisplay        = snapshot.presenceDisplay;
        updateEnabled          = snapshot.updateEnabled;
        injectDlls             = snapshot.injectDlls;
        cloudEnabled           = snapshot.cloud.enabled;
        cloudLibrary           = snapshot.cloud.library;
        denuvoMode             = snapshot.denuvoMode;
        onlinefixEnvSession    = snapshot.onlinefixEnvSession;
        familyExperimentalConcurrent = snapshot.familyExperimentalConcurrent;
    }

    const char* ToString(DenuvoMode mode) {
        return mode == DenuvoMode::Compat ? "compat" : "normal";
    }

    // One line per config load so the active identity model is always visible in
    // the log; compat is loud because it silently rebinds a game's per-user data.
    void LogDenuvoMode() {
        const DenuvoMode mode = GetDenuvoMode();
        if (mode == DenuvoMode::Compat) {
            LOG_WARN("denuvo.mode=compat: pool-account SteamID is spoofed for the whole session; "
                     "the game's per-user data (saves/cloud) binds to the ticket's account");
        } else {
            LOG_INFO("denuvo.mode=normal: outside the authorization window the game sees the logged-in account");
        }
    }

    void ApplyManifestProvider(const std::string& provider) {
        if (!ManifestClient::SetProvider(provider)) {
            LOG_WARN("Unknown manifest.url \"{}\", keeping default", provider);
            ManifestClient::SetProvider("opensteamtool");
        }
    }

    LoadResult ApplySnapshotLocked(const Snapshot& snapshot) {
        std::lock_guard lock(g_mutex);
        LoadResult result;
        result.luaPathsChanged = luaPaths != snapshot.luaPaths;
        ApplySnapshot(snapshot);
        g_loadedOnce = true;
        result.applied = true;
        return result;
    }

} // namespace

    LoadResult Load(const std::string& configPath) {
        Snapshot snapshot = MakeDefaultSnapshot(configPath);
        if (!std::filesystem::exists(configPath)) {
            LOG_INFO("Config file not found, using defaults");
            ApplyManifestProvider(snapshot.manifestProvider);
            LoadResult result = ApplySnapshotLocked(snapshot);
            LOG_INFO("Config loaded: manifest.url={} log.level={} lua.paths={} stats.enable_api={} remote.url_templates={} denuvo.mode={}",
                     ManifestClient::ActiveProviderName(),
                     ToString(GetLogLevel()),
                     (uint32_t)GetLuaPaths().size(),
                     GetStatsEnableApi(),
                     (uint32_t)GetRemoteUrlTemplates().size(),
                     ToString(snapshot.denuvoMode));
            LogDenuvoMode();
            return result;
        }

        try {
            auto tbl = toml::parse_file(configPath);

            // [manifest]
            if (auto manifest = tbl["manifest"].as_table()) {
                if (auto val = (*manifest)["url"].value<std::string>()) {
                    snapshot.manifestProvider = *val;
                }
                if (auto val = (*manifest)["timeout_resolve_ms"].value<int64_t>())
                    snapshot.manifestTimeouts.resolve = static_cast<uint32_t>(*val);
                if (auto val = (*manifest)["timeout_connect_ms"].value<int64_t>())
                    snapshot.manifestTimeouts.connect = static_cast<uint32_t>(*val);
                if (auto val = (*manifest)["timeout_send_ms"].value<int64_t>())
                    snapshot.manifestTimeouts.send = static_cast<uint32_t>(*val);
                if (auto val = (*manifest)["timeout_recv_ms"].value<int64_t>())
                    snapshot.manifestTimeouts.recv = static_cast<uint32_t>(*val);
            }

            // [log]
            if (auto log = tbl["log"].as_table()) {
                if (auto val = (*log)["level"].value<std::string>()) {
                    if (*val == "trace")           snapshot.logLevel = LogLevel::Trace;
                    else if (*val == "debug")       snapshot.logLevel = LogLevel::Debug;
                    else if (*val == "info")        snapshot.logLevel = LogLevel::Info;
                    else if (*val == "warn")        snapshot.logLevel = LogLevel::Warn;
                    else if (*val == "error")       snapshot.logLevel = LogLevel::Error;
                }
            }

            // [lua]
            if (auto lua = tbl["lua"].as_table()) {
                if (auto arr = (*lua)["paths"].as_array()) {
                    for (auto& elem : *arr) {
                        if (auto str = elem.value<std::string>()) {
                            snapshot.luaPaths.push_back(*str);
                        }
                    }
                }
            }

            // [remote] — url_template may be a single string or an array of strings.
            if (auto remote = tbl["remote"].as_table()) {
                if (auto arr = (*remote)["url_template"].as_array()) {
                    for (auto& elem : *arr) {
                        if (auto str = elem.value<std::string>()) {
                            snapshot.remoteUrlTemplates.push_back(*str);
                        }
                    }
                } else if (auto val = (*remote)["url_template"].value<std::string>()) {
                    snapshot.remoteUrlTemplates.push_back(*val);
                }
                // 缓存优先的逃生口：为 true 时不读缓存、强制走镜像链。
                if (auto val = (*remote)["force_refresh"].value<bool>()) {
                    snapshot.remoteForceRefresh = *val;
                }
            }

            // [stats]
            if (auto stats = tbl["stats"].as_table()) {
                if (auto val = (*stats)["enable_api"].value<bool>()) {
                    snapshot.statsEnableApi = *val;
                }
            }

            // [presence]
            if (auto presence = tbl["presence"].as_table()) {
                if (auto val = (*presence)["display"].value<std::string>()) {
                    snapshot.presenceDisplay = *val;
                }
            }

            // [update]
            if (auto update = tbl["update"].as_table()) {
                if (auto val = (*update)["enabled"].value<bool>()) {
                    snapshot.updateEnabled = *val;
                }
            }

            // [[inject]]
            if (auto arr = tbl["inject"].as_array()) {
                std::filesystem::path steamDir = std::filesystem::path(configPath).parent_path();
                for (auto& node : *arr) {
                    auto t = node.as_table();
                    if (!t) continue;
                    auto path = (*t)["path"].value<std::string>();
                    if (!path || path->empty()) continue;

                    // Bare names resolve next to steam.exe.
                    std::filesystem::path full = *path;
                    if (full.is_relative()) full = steamDir / full;
                    if (!std::filesystem::exists(full)) {
                        LOG_WARN("inject dll not found: {}", full.string());
                        continue;
                    }

                    InjectDll dll;
                    dll.path = full.string();
                    if (auto val = (*t)["when_cmdline"].value<std::string>()) dll.whenCmdline = *val;
                    if (auto val = (*t)["all_games"].value<bool>())           dll.allGames   = *val;
                    if (auto ids = (*t)["when_appids"].as_array())
                        for (auto& id : *ids)
                            if (auto v = id.value<int64_t>()) dll.whenAppids.insert(static_cast<AppId_t>(*v));
                    snapshot.injectDlls.push_back(std::move(dll));
                }
            }

            // [cloud]
            if (auto cloud = tbl["cloud"].as_table()) {
                if (auto val = (*cloud)["enabled"].value<bool>())
                    snapshot.cloud.enabled = *val;
                if (auto val = (*cloud)["library"].value<std::string>())
                    snapshot.cloud.library = *val;
            }

            // [denuvo]
            if (auto denuvo = tbl["denuvo"].as_table()) {
                if (auto val = (*denuvo)["mode"].value<std::string>()) {
                    if (*val == "compat")          snapshot.denuvoMode = DenuvoMode::Compat;
                    else if (*val == "normal")     snapshot.denuvoMode = DenuvoMode::Normal;
                    else LOG_WARN("Unknown denuvo.mode \"{}\", keeping default (normal)", *val);
                }
            }

            // [onlinefix]
            if (auto onlinefix = tbl["onlinefix"].as_table()) {
                if (auto val = (*onlinefix)["env_session"].value<bool>())
                    snapshot.onlinefixEnvSession = *val;
            }

            // [family] experimental_concurrent — opt-in lab feature, default false.
            if (auto family = tbl["family"].as_table()) {
                if (auto val = (*family)["experimental_concurrent"].value<bool>())
                    snapshot.familyExperimentalConcurrent = *val;
            }

            ApplyManifestProvider(snapshot.manifestProvider);
            LoadResult result = ApplySnapshotLocked(snapshot);
            LOG_INFO("Config loaded: manifest.url={} log.level={} lua.paths={} stats.enable_api={} remote.url_templates={} denuvo.mode={}",
                     ManifestClient::ActiveProviderName(),
                     ToString(GetLogLevel()),
                     (uint32_t)GetLuaPaths().size(),
                     GetStatsEnableApi(),
                     (uint32_t)GetRemoteUrlTemplates().size(),
                     ToString(snapshot.denuvoMode));
            LogDenuvoMode();
            return result;

        } catch (const toml::parse_error& e) {
            LOG_WARN("Config parse error: {}", e.what());
        } catch (...) {
            LOG_WARN("Config load failed");
        }
        bool shouldApplyDefault = false;
        {
            std::lock_guard lock(g_mutex);
            shouldApplyDefault = !g_loadedOnce;
        }
        if (shouldApplyDefault) {
            ApplyManifestProvider(snapshot.manifestProvider);
            std::lock_guard lock(g_mutex);
            const bool luaChanged = luaPaths != snapshot.luaPaths;
            ApplySnapshot(snapshot);
            g_loadedOnce = true;
            return {true, luaChanged};
        }
        return {};
    }

    ManifestTimeouts GetManifestTimeouts() {
        std::lock_guard lock(g_mutex);
        return {
            manifestTimeoutResolve,
            manifestTimeoutConnect,
            manifestTimeoutSend,
            manifestTimeoutRecv,
        };
    }

    LogLevel GetLogLevel() {
        std::lock_guard lock(g_mutex);
        return logLevel;
    }

    std::string GetLogDir() {
        std::lock_guard lock(g_mutex);
        return logDir;
    }

    std::vector<std::string> GetLuaPaths() {
        std::lock_guard lock(g_mutex);
        return luaPaths;
    }

    std::vector<std::string> GetRemoteUrlTemplates() {
        std::lock_guard lock(g_mutex);
        return remoteUrlTemplates;
    }

    bool GetRemoteForceRefresh() {
        std::lock_guard lock(g_mutex);
        return remoteForceRefresh;
    }

    bool GetStatsEnableApi() {
        std::lock_guard lock(g_mutex);
        return statsEnableApi;
    }

    bool GetPresenceBroadcastEnabled() {
        std::lock_guard lock(g_mutex);
        return presenceDisplay != "none";
    }

    bool GetUpdateEnabled() {
        std::lock_guard lock(g_mutex);
        return updateEnabled;
    }

    CloudSettings GetCloudSettings() {
        std::lock_guard lock(g_mutex);
        return {
            cloudEnabled,
            cloudLibrary,
        };
    }

    bool GetOnlinefixEnvSession() {
        std::lock_guard lock(g_mutex);
        return onlinefixEnvSession;
    }

    bool GetFamilyExperimentalConcurrent() {
        std::lock_guard lock(g_mutex);
        return familyExperimentalConcurrent;
    }

    DenuvoMode GetDenuvoMode() {
        std::lock_guard lock(g_mutex);
        return denuvoMode;
    }

}
