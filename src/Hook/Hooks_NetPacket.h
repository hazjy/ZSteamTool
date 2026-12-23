#pragma once

namespace Hooks_NetPacket {
    enum class LoginState { Unknown, LoggedOut, LoggedIn };

    void Install();
    void Uninstall();

    // Last logon/logoff response observed on the client's receive path.
    LoginState GetLoginState();
}
