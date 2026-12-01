#pragma once

// discord rich presence for the game client. reads the game state through
// game state integration (the gc writes the cfg file for it automatically)
// and publishes it to the local discord client. does nothing if disabled
// or no app id is configured. client only, never call this for dedicated servers

void DiscordPresenceStart();
