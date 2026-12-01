#pragma once

// cs2go: lets the mod ship its own copies of engine dlls (custom shaders, panorama)
// in <game>/cs2go/bin without overwriting or renaming anything in <game>/bin.
//
// When the engine asks for <game>/bin/foo.dll (or just "foo.dll"), and
// <game>/cs2go/bin/foo.dll exists, that file is loaded instead.
//
// windows only, does nothing if <game>/cs2go/bin doesn't exist
void InstallDllRedirects();
