#include "stdafx.h"
#include "platform.h"
#include "config.h"
#include "cs2hud.h"
#include "discord_presence.h"
#include "fplegs.h"
#include "steam_hook.h"

#if defined(_WIN32)
#include "dll_redirect.h"
#endif

void InstallGC(bool dedicated)
{
    Platform::Initialize();
    LoadConfig();

#if defined(_WIN32)
    // cs2go: load dlls from cs2go/bin instead of replacing the game's own
    InstallDllRedirects();
#endif

    SteamHookInstall(dedicated);

    if (!dedicated)
    {
        DiscordPresenceStart();
        FpLegsStart();
        Cs2HudStart();
    }
}
