#include "stdafx.h"
#include "config.h"
#include "keyvalue.h"

constexpr const char *ConfigFilePath = "cs2go/gc/config.txt";

static GCConfig s_config;

void LoadConfig()
{
    s_config.Load();
}

const GCConfig &GetConfig()
{
    return s_config;
}

void GCConfig::Load()
{
    KeyValueRead configRead{ ConfigFilePath };
    if (!configRead.Good())
    {
        return;
    }

    const KeyValue &config = configRead.Root();

    m_logOutput = config.GetNumber("log_output", m_logOutput);

    m_appIdOverride = config.GetNumber("appid_override", m_appIdOverride);
    m_showCsgoGCServersOnly = config.GetNumber("show_csgo_gc_servers_only", m_showCsgoGCServersOnly);

    m_itemSchemaPath = config.GetString("item_schema_path", m_itemSchemaPath);

    m_inventoryEditorOrigin = config.GetString("inventory_editor_origin", m_inventoryEditorOrigin);

    const KeyValue *ranks = config.GetSubkey("ranks");
    if (ranks)
    {
        m_competitiveRank = ranks->GetNumber("competitive_rank", m_competitiveRank);
        m_competitiveWins = ranks->GetNumber("competitive_wins", m_competitiveWins);

        m_wingmanRank = ranks->GetNumber("wingman_rank", m_wingmanRank);
        m_wingmanWins = ranks->GetNumber("wingman_wins", m_wingmanWins);

        m_dangerZoneRank = ranks->GetNumber("dangerzone_rank", m_dangerZoneRank);
        m_dangerZoneWins = ranks->GetNumber("dangerzone_wins", m_dangerZoneWins);
    }

    m_destroyUsedItems = config.GetNumber("destroy_used_items", m_destroyUsedItems);

    const KeyValue *rarityWeights = config.GetSubkey("rarity_weights");
    if (rarityWeights)
    {
        m_rarityWeights.clear();
        m_rarityWeights.reserve(rarityWeights->Subkeys().size());

        for (const KeyValue &subkey : rarityWeights->Subkeys())
        {
            RarityWeight weight;
            weight.rarity = ToEnum<Rarity>(FromString<uint32_t>(subkey.Name()));
            weight.weight = FromString<float>(subkey.String());
            m_rarityWeights.push_back(weight);
        }
    }

    m_vacBanned = config.GetNumber("vac_banned", m_vacBanned);
    m_commendedFriendly = config.GetNumber("cmd_friendly", m_commendedFriendly);
    m_commendedTeaching = config.GetNumber("cmd_teaching", m_commendedTeaching);
    m_commendedLeader = config.GetNumber("cmd_leader", m_commendedLeader);
    m_level = config.GetNumber("player_level", m_level);
    m_xp = config.GetNumber("player_cur_xp", m_xp);

    m_country = config.GetString("country", m_country);
    m_currency = config.GetNumber("currency", m_currency);

    const KeyValue *fplegs = config.GetSubkey("fplegs");
    if (fplegs)
    {
        m_fpLegsEnabled = fplegs->GetNumber("enabled", m_fpLegsEnabled);
        m_fpLegsConvars = fplegs->GetNumber("register_convars", m_fpLegsConvars);

        m_fpLegsOverrides.clear();
        for (const KeyValue &subkey : fplegs->Subkeys())
        {
            if (subkey.Name() != "enabled" && subkey.Name() != "register_convars")
            {
                m_fpLegsOverrides.emplace_back(std::string{ subkey.Name() }, std::string{ subkey.String() });
            }
        }
    }

    const KeyValue *cs2hud = config.GetSubkey("cs2hud");
    if (cs2hud)
    {
        m_cs2hudEnabled = cs2hud->GetNumber("enabled", m_cs2hudEnabled);
    }

    const KeyValue *cs2anims = config.GetSubkey("cs2anims");
    if (cs2anims)
    {
        m_cs2AnimsEnabled = cs2anims->GetNumber("enabled", m_cs2AnimsEnabled);
    }

    const KeyValue *discord = config.GetSubkey("discord_rpc");
    if (discord)
    {
        m_discordEnabled = discord->GetNumber("enabled", m_discordEnabled);
        m_discordAppId = discord->GetString("app_id", m_discordAppId);
        m_discordGsiPort = discord->GetNumber("gsi_port", m_discordGsiPort);
        m_discordMapImages = discord->GetNumber("map_images", m_discordMapImages);
        m_discordActivityName = discord->GetString("activity_name", m_discordActivityName);
        m_discordDefaultImage = discord->GetString("default_image", m_discordDefaultImage);
    }
}

float GCConfig::GetRarityWeight(Rarity rarity) const
{
    for (const RarityWeight &weight : m_rarityWeights)
    {
        if (weight.rarity == rarity)
        {
            return weight.weight;
        }
    }

    return 0;
}
