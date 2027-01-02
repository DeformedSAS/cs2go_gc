#pragma once

#include "gc_const_csgo.h"
#include "item_schema_const.h" // rarity constants

struct RarityWeight
{
    Rarity rarity;
    float weight;
};

// for Platform::Print calls
enum LogOutput
{
    LogOutputNone, // don't output anything
    LogOutputConsole, // game console
    LogOutputFile // game console and gc_log.txt
};

class GCConfig
{
public:
    void Load();

    float GetRarityWeight(Rarity rarity) const;

    LogOutput m_logOutput{ LogOutputConsole };

    // actually default to 4465480 instead of 730, people are going to use old configs
    // and then wonder why the game doesn't work and open an issue on github otherwise
    uint32_t m_appIdOverride{ 4465480 };
    bool m_showCsgoGCServersOnly{ true };

    std::string m_itemSchemaPath{ "cs2go/csgo/scripts/items/items_game.txt" };

    std::string m_inventoryEditorOrigin;

    RankId m_competitiveRank{ RankNone };
    int m_competitiveWins{ 0 };
    RankId m_wingmanRank{ RankNone };
    int m_wingmanWins{ 0 };
    DangerZoneRankId m_dangerZoneRank{ DangerZoneRankNone };
    int m_dangerZoneWins{ 0 };

    bool m_destroyUsedItems{ true };

    bool m_vacBanned{ false };
    int m_commendedFriendly{ 0 };
    int m_commendedTeaching{ 0 };
    int m_commendedLeader{ 0 };
    int m_level{ 0 };
    int m_xp{ 0 };

    std::string m_country{ "FI" };
    int m_currency{ 2 };

    // discord rich presence (client only)
    bool m_discordEnabled{ true };
    std::string m_discordAppId; // empty = disabled, create one at discord.com/developers
    uint16_t m_discordGsiPort{ 13002 }; // loopback port for the game state integration posts
    bool m_discordMapImages{ true }; // use map/mode names as asset keys
    std::string m_discordActivityName; // empty = use the discord application name
    std::string m_discordDefaultImage{ "logo" }; // asset key used in the menu or when map images are off

    // first person legs (windows client only), see fplegs.cpp
    bool m_fpLegsEnabled{ true };
    bool m_fpLegsConvars{ true }; // register the cl_fp_legs_* console variables
    // initial values for the cl_fp_legs_* convars, key is the name without the prefix
    std::vector<std::pair<std::string, std::string>> m_fpLegsOverrides;

    // cs2 style health/ammo hud (windows client only), see cs2hud.cpp
    bool m_cs2hudEnabled{ true };

public:
    bool Cs2AnimsEnabled() const { return m_cs2AnimsEnabled; }

private:
    // CS2 player animsets, see cs2anims.cpp
    bool m_cs2AnimsEnabled{ true };

private:
    // default to valve weights
    std::vector<RarityWeight> m_rarityWeights{
        { Rarity::Common, 10000000 },
        { Rarity::Uncommon, 2000000 },
        { Rarity::Rare, 400000 },
        { Rarity::Mythical, 80000 },
        { Rarity::Legendary, 16000 },
        { Rarity::Ancient, 3200 },
        { Rarity::Unusual, 1280 },
    };
};

void LoadConfig();
const GCConfig &GetConfig();
