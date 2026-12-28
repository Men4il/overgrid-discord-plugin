#pragma once

#include "discord/discord_hub.hpp"
#include <windows.h>

namespace ogd {

// Clean native dark-mode Win32 dialog to enter Discord Developer Portal
// Client ID / Client Secret and trigger 1-click OAuth2 authorization.
class RpcSetupDialog {
public:
    static void show(DiscordHub& hub);
    static void close_if_open();
};

} // namespace ogd
