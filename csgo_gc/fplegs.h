#pragma once

// cs2go: first-person legs for the final legacy csgo client.dll (12 Oct 2023 build).
// windows 32-bit only, does nothing anywhere else. tuned with the cl_fp_legs_* convars,
// see fplegs.cpp and the "fplegs" block in examples/config.txt
void FpLegsStart();

// Called every frame on the game's main thread (from the hooked SteamAPI_RunCallbacks,
// which also runs while the main menu is up). Registers the cl_fp_legs_* console variables
// once the menu is up. Cheap when there is nothing to do.
void FpLegsTick();
