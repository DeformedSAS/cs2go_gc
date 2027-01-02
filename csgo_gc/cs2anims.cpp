// cs2anims - CS2 player animations for CS:GO.
//
// The animsets are ordinary models built with studiomdl (see tools/cs2anim_port).
// Loose files in the mod folder override the ones in the game's VPKs, so no hooks
// are needed: we copy them in before any map loads, and take them out again when
// disabled. A dedicated server needs them too, or hitboxes won't match what clients see.

#include "stdafx.h"
#include "cs2anims.h"

#include <filesystem>
#include <fstream>
#include <iterator>
#include <string>

namespace {

namespace fs = std::filesystem;

constexpr const char *SourceDir = "cs2go/gc/cs2anims";
constexpr const char *TargetDir = "cs2go/csgo/models/player/custom_player";

bool SameContents(const fs::path &a, const fs::path &b)
{
    std::error_code ec;
    if (fs::file_size(a, ec) != fs::file_size(b, ec) || ec)
        return false;

    std::ifstream fa{ a, std::ios::binary }, fb{ b, std::ios::binary };
    return fa && fb && std::equal(std::istreambuf_iterator<char>{ fa }, std::istreambuf_iterator<char>{},
        std::istreambuf_iterator<char>{ fb });
}

} // namespace

void Cs2AnimsApply(bool enabled)
{
    std::error_code ec;
    for (const auto &entry : fs::directory_iterator{ SourceDir, ec })
    {
        // animset_ct.mdl / animset_t.mdl and their .ani blocks only
        const std::string stem = entry.path().stem().string();
        if (stem != "animset_ct" && stem != "animset_t")
            continue;

        const fs::path target = fs::path{ TargetDir } / entry.path().filename();
        if (enabled)
        {
            fs::create_directories(TargetDir, ec);
            if (fs::exists(target, ec) && !SameContents(entry.path(), target))
            {
                // keep whatever the mod shipped there, once
                fs::path backup = target;
                backup += ".orig";
                fs::copy_file(target, backup, fs::copy_options::skip_existing, ec);
            }
            fs::copy_file(entry.path(), target, fs::copy_options::overwrite_existing, ec);
        }
        else if (fs::exists(target, ec) && SameContents(entry.path(), target))
        {
            // only remove files that are byte for byte ours
            fs::remove(target, ec);
            fs::path backup = target;
            backup += ".orig";
            if (fs::exists(backup, ec))
                fs::rename(backup, target, ec);
        }
    }
}
