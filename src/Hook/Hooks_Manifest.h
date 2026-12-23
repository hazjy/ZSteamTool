#pragma once

namespace Hooks_Manifest {
    void Install();
    void Uninstall();

    // Drop pending zero-depot retries. Called on the Lua watcher thread after files are reparsed.
    void OnLuaReloaded();

    // Process-exit path: secondary threads are already terminated, so only release the
    // joinable std::thread (otherwise its static destructor calls std::terminate).
    void Detach();
}
