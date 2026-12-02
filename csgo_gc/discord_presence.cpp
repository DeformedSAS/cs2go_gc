#include "stdafx.h"
#include "discord_presence.h"
#include "config.h"
#include "discord_ipc.h"
#include "gsi_server.h"
#include "json_mini.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <sstream>

// gsi cfg is written to the game's cfg directory, the engine picks up every gamestate_integration_*.cfg
constexpr const char *GsiConfigPath = "cs2go/csgo/cfg/gamestate_integration_cs2go_discord.cfg";

// discord allows 5 presence updates per 20 seconds, stay under that
constexpr auto MinUpdateInterval = std::chrono::seconds(5);
constexpr auto ReconnectInterval = std::chrono::seconds(5);

// the text shown while not in a match, edit to taste
constexpr const char *MenuDetails = "In Lobby";

namespace
{

struct MatchState
{
    bool inMap{};
    bool spectating{};
    std::string map; // raw map name, e.g. de_dust2
    std::string mode; // raw gsi mode, e.g. competitive
    std::string phase; // warmup, live, intermission, gameover
    std::string team; // CT, T or empty
    int ctScore{};
    int tScore{};
};

struct PresenceState
{
    std::mutex mutex;
    MatchState match;
    std::string sceneKey{ "menu" };
    int64_t sceneStart{};
};

// leaked on purpose, the worker threads outlive static destruction
PresenceState *s_state;

int64_t UnixNow()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
}

std::string TitleCase(std::string_view in)
{
    std::string out;
    bool upper = true;
    for (char c : in)
    {
        if (c == '_' || c == ' ')
        {
            out += ' ';
            upper = true;
        }
        else if (upper && c >= 'a' && c <= 'z')
        {
            out += static_cast<char>(c - 'a' + 'A');
            upper = false;
        }
        else
        {
            out += c;
            upper = false;
        }
    }

    return out;
}

std::string ModeName(const std::string &mode)
{
    static const std::pair<const char *, const char *> names[] = {
        { "competitive", "Competitive" },
        { "casual", "Casual" },
        { "scrimcomp2v2", "Wingman" },
        { "scrimcomp5v5", "Competitive (Scrim)" },
        { "deathmatch", "Deathmatch" },
        { "gungameprogressive", "Arms Race" },
        { "gungametrbomb", "Demolition" },
        { "survival", "Danger Zone" },
        { "cooperative", "Co-op Strike" },
        { "coopmission", "Co-op Strike" },
        { "training", "Training" },
        { "custom", "Custom" },
    };

    for (const auto &[key, name] : names)
    {
        if (mode == key)
        {
            return name;
        }
    }

    return mode.empty() ? "Match" : TitleCase(mode);
}

// modes where the ct/t round score actually means something
bool IsRoundBased(const std::string &mode)
{
    return mode == "competitive" || mode == "casual" || mode == "scrimcomp2v2" || mode == "scrimcomp5v5" || mode == "gungametrbomb";
}

std::string MapName(const std::string &map)
{
    static const std::pair<const char *, const char *> names[] = {
        { "de_dust2", "Dust II" },
        { "de_dust", "Dust" },
        { "de_mirage", "Mirage" },
        { "de_inferno", "Inferno" },
        { "de_nuke", "Nuke" },
        { "de_overpass", "Overpass" },
        { "de_ancient", "Ancient" },
        { "de_anubis", "Anubis" },
        { "de_vertigo", "Vertigo" },
        { "de_train", "Train" },
        { "de_cache", "Cache" },
        { "de_cbble", "Cobblestone" },
        { "de_aztec", "Aztec" },
        { "de_shortdust", "Shortdust" },
        { "cs_office", "Office" },
        { "cs_italy", "Italy" },
        { "cs_agency", "Agency" },
        { "cs_militia", "Militia" },
        { "cs_assault", "Assault" },
        { "de_mirage_scrimmagemap", "Mirage" },
        { "de_shorttrain", "Shorttrain" },
        { "de_shortnuke", "Nuke" },
        { "de_balkan", "Balkan" },
        { "random", "Random" },
        { "ar_baggage", "Baggage" },
        { "ar_monastery", "Monastery" },
        { "ar_shoots", "Shoots" },
        { "ar_dizzy", "Dizzy" },
        { "ar_lunacy", "Lunacy" },
        { "de_embassy", "Embassy" },
        { "de_bank", "Bank" },
        { "de_lake", "Lake" },
        { "de_depot", "Depot" },
        { "de_safehouse", "Safehouse" },
        { "de_sugarcane", "Sugarcane" },
        { "de_stmarc", "St. Marc" },
        { "training1", "Weapons Course" },
        { "cs_museum", "Museum" },
        { "cs_thunder", "Thunder" },
        { "de_favela", "Favela" },
        { "cs_downtown", "Downtown" },
        { "de_seaside", "Seaside" },
        { "de_library", "Library" },
        { "cs_motel", "Motel" },
        { "de_cache_scrimmagemap", "Cache" },
        { "de_ali", "Ali" },
        { "de_ruins", "Ruins" },
        { "de_ruby", "Ruby" },
        { "de_chinatown", "Chinatown" },
        { "de_gwalior", "Gwalior" },
        { "cs_siege", "Siege" },
        { "de_castle", "Castle" },
        { "de_overgrown", "Overgrown" },
        { "de_blackgold", "Black Gold" },
        { "cs_rush", "Rush" },
        { "de_mist", "Mist" },
        { "cs_insertion", "Insertion" },
        { "cs_workout", "Workout" },
        { "cs_backalley", "Back Alley" },
        { "de_marquis", "Marquis" },
        { "de_facade", "Facade" },
        { "de_season", "Season" },
        { "de_bazaar", "Bazaar" },
        { "de_rails", "Rails" },
        { "de_zoo", "Zoo" },
        { "de_log", "Log" },
        { "de_resort", "Resort" },
        { "gd_rialto", "Rialto" },
        { "gd_bank", "Bank" },
        { "gd_lake", "Lake" },
        { "gd_cbble", "Cobblestone" },
        { "gd_crashsite", "Crashsite" },
        { "gd_sugarcane", "Sugarcane" },
        { "gd_dizzy", "Dizzy" },
        { "gd_lunacy", "Lunacy" },
        { "coop_cementplant", "Phoenix Compound" },
        { "coop_kasbah", "Phoenix Compound" },
        { "coop_autumn", "Autumn Harvest" },
        { "coop_fall", "Cultivating Trouble" },
        { "cs_cruise", "Cruise" },
        { "de_coast", "Coast" },
        { "de_empire", "Empire" },
        { "de_royal", "Royal" },
        { "de_mikla", "Mikla" },
        { "de_santorini", "Santorini" },
        { "de_tulip", "Tulip" },
        { "de_subzero", "Subzero" },
        { "de_biome", "Biome" },
        { "de_abbey", "Abbey" },
        { "de_breach", "Breach" },
        { "de_austria", "Austria" },
        { "de_lite", "Lite" },
        { "de_thrill", "Thrill" },
        { "de_shipped", "Shipped" },
        { "de_canals", "Canals" },
        { "de_studio", "Studio" },
        { "dz_blacksite", "Blacksite" },
        { "dz_sirocco", "Sirocco" },
        { "dz_junglety", "Jungle" },
        { "dz_frostbite", "Frostbite" },
        { "dz_county", "County" },
        { "de_prime", "Cascade" },
        { "de_blagai", "Blagai" },
        { "de_tuscan", "Tuscan" },
        { "de_boyard", "Boyard" },
        { "de_chalice", "Chalice" },
        { "de_mutiny", "Mutiny" },
        { "de_swamp", "Swamp" },
        { "de_chlorine", "Chlorine" },
        { "lobby_mapveto", "Premier Competitive" },
        { "de_engage", "Engage" },
        { "de_elysion", "Elysion" },
        { "de_guard", "Guard" },
        { "cs_apollo", "Apollo" },
        { "de_grind", "Grind" },
        { "de_mocha", "Mocha" },
        { "de_calavera", "Calavera" },
        { "de_pitstop", "Pitstop" },
        { "de_basalt", "Basalt" },
        { "cs_insertion2", "Insertion II" },
        { "de_ravine", "Ravine" },
        { "de_extraction", "Extraction" },
        { "de_iris", "Iris" },
        { "cs_climb", "Climb" },
        { "de_crete", "Crete" },
        { "de_hive", "Hive" },
        { "dz_vineyard", "Vineyard" },
        { "dz_ember", "Ember" },
    };

    for (const auto &[key, name] : names)
    {
        if (map == key)
        {
            return name;
        }
    }

    // strip the standard prefixes and prettify the rest
    for (std::string_view prefix : { "de_", "cs_", "ar_", "dz_", "gd_", "coop_" })
    {
        if (map.starts_with(prefix))
        {
            return TitleCase(std::string_view{ map }.substr(prefix.size()));
        }
    }

    return TitleCase(map);
}

// discord limits these to 128 bytes, cut on a utf-8 boundary
std::string Clamp(std::string s, size_t limit = 128)
{
    if (s.size() <= limit)
    {
        return s;
    }

    size_t cut = limit;
    while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0) == 0x80)
    {
        cut--;
    }

    s.resize(cut);
    return s;
}

std::string BuildScoreText(const MatchState &match)
{
    // our own team goes first, like the scoreboard does
    if (match.team == "T")
    {
        return std::format("T {} - {} CT", match.tScore, match.ctScore);
    }

    return std::format("CT {} - {} T", match.ctScore, match.tScore);
}

std::string BuildActivityJson(const MatchState &match, int64_t start)
{
    const GCConfig &config = GetConfig();

    std::string details;
    std::string state;
    std::string largeImage = config.m_discordDefaultImage;
    std::string largeText = "cs2go";
    std::string smallImage;
    std::string smallText;

    if (!match.inMap)
    {
        details = MenuDetails;
    }
    else
    {
        std::string modeName = ModeName(match.mode);
        std::string mapName = MapName(match.map);

        details = std::format("{} - {}", modeName, mapName);
        largeText = mapName;

        if (config.m_discordMapImages)
        {
            // asset keys have to be lowercase, [a-z0-9_]
            largeImage = match.map;
            smallImage = match.mode;
            smallText = modeName;
        }

        if (match.spectating)
        {
            state = "Spectating";
        }
        else if (match.phase == "warmup")
        {
            state = "Warmup";
        }
        else if (!IsRoundBased(match.mode))
        {
            state = "In match";
        }
        else if (match.phase == "gameover")
        {
            int ours = match.team == "T" ? match.tScore : match.ctScore;
            int theirs = match.team == "T" ? match.ctScore : match.tScore;

            state = "Final: " + BuildScoreText(match);
            if (!match.team.empty())
            {
                state += ours > theirs ? " (Victory)" : (ours < theirs ? " (Defeat)" : " (Draw)");
            }
        }
        else
        {
            state = BuildScoreText(match);
        }
    }

    std::string json = "{";
    if (!config.m_discordActivityName.empty())
    {
        json += std::format("\"name\":\"{}\",", JsonEscape(Clamp(config.m_discordActivityName)));
    }

    json += std::format("\"details\":\"{}\"", JsonEscape(Clamp(details)));

    if (!state.empty())
    {
        json += std::format(",\"state\":\"{}\"", JsonEscape(Clamp(state)));
    }

    json += std::format(",\"timestamps\":{{\"start\":{}}}", start);

    if (!largeImage.empty())
    {
        json += std::format(",\"assets\":{{\"large_image\":\"{}\",\"large_text\":\"{}\"", JsonEscape(Clamp(largeImage, 256)), JsonEscape(Clamp(largeText)));

        if (!smallImage.empty())
        {
            json += std::format(",\"small_image\":\"{}\",\"small_text\":\"{}\"", JsonEscape(Clamp(smallImage, 256)), JsonEscape(Clamp(smallText)));
        }

        json += "}";
    }

    json += ",\"instance\":false}";
    return json;
}

void OnGsiPayload(std::string_view body)
{
    JsonValue root;
    if (!JsonParser::Parse(body, root) || !root.IsObject())
    {
        return;
    }

    MatchState match;

    // the map object is only present while connected to a game, no matter what the menu is doing
    const JsonValue *map = root.Get("map");
    if (map && map->IsObject())
    {
        match.inMap = true;

        match.map = map->Get("name") ? map->Get("name")->AsString() : std::string{};

        // workshop maps are reported as workshop/<id>/<name>
        size_t slash = match.map.find_last_of('/');
        if (slash != std::string::npos)
        {
            match.map.erase(0, slash + 1);
        }

        for (char &c : match.map)
        {
            if (c >= 'A' && c <= 'Z')
            {
                c = static_cast<char>(c - 'A' + 'a');
            }
        }

        match.mode = map->Get("mode") ? map->Get("mode")->AsString() : std::string{};
        match.phase = map->Get("phase") ? map->Get("phase")->AsString() : std::string{};

        if (const JsonValue *ct = map->Path({ "team_ct", "score" }))
        {
            match.ctScore = ct->AsInt();
        }

        if (const JsonValue *t = map->Path({ "team_t", "score" }))
        {
            match.tScore = t->AsInt();
        }
    }

    if (const JsonValue *player = root.Get("player"))
    {
        if (const JsonValue *team = player->Get("team"))
        {
            match.team = team->AsString();
        }

        // when spectating, the player object describes whoever we're watching
        const JsonValue *providerId = root.Path({ "provider", "steamid" });
        const JsonValue *playerId = player->Get("steamid");
        if (providerId && playerId && providerId->AsString() != playerId->AsString())
        {
            match.spectating = true;
        }
    }

    // a new "scene" restarts the elapsed timer: entering a map, switching maps/modes or going back to the menu
    std::string sceneKey = match.inMap ? (match.map + "|" + match.mode) : "menu";

    std::lock_guard lock{ s_state->mutex };

    if (sceneKey != s_state->sceneKey)
    {
        s_state->sceneKey = sceneKey;
        s_state->sceneStart = UnixNow();
    }

    s_state->match = std::move(match);
}

void WorkerThread(std::string appId)
{
    DiscordIpc ipc;

    auto now = std::chrono::steady_clock::now();
    auto lastConnectAttempt = now - ReconnectInterval;
    auto lastSend = now - MinUpdateInterval;
    std::string lastSent;
    bool reportedWaiting = false;

    for (;;)
    {
        std::this_thread::sleep_for(std::chrono::milliseconds(250));
        now = std::chrono::steady_clock::now();

        if (!ipc.IsConnected())
        {
            if (now - lastConnectAttempt < ReconnectInterval)
            {
                continue;
            }

            lastConnectAttempt = now;

            if (!ipc.Connect(appId))
            {
                if (!reportedWaiting)
                {
                    Platform::Print("Discord RPC: Discord isn't running or doesn't accept connections, will keep retrying\n");
                    reportedWaiting = true;
                }

                continue;
            }

            Platform::Print("Discord RPC: connected\n");
            reportedWaiting = false;

            // presence is gone on discord's side after a reconnect, so resend everything
            lastSent.clear();
            lastSend = now - MinUpdateInterval;
        }

        ipc.Poll();
        if (!ipc.IsConnected())
        {
            Platform::Print("Discord RPC: disconnected\n");
            continue;
        }

        if (now - lastSend < MinUpdateInterval)
        {
            continue;
        }

        std::string activity;
        {
            std::lock_guard lock{ s_state->mutex };
            activity = BuildActivityJson(s_state->match, s_state->sceneStart);
        }

        if (activity == lastSent)
        {
            continue;
        }

        if (ipc.SetActivity(activity))
        {
            lastSent = std::move(activity);
            lastSend = now;
        }
    }
}

std::string BuildGsiConfig(uint16_t port)
{
    // data blocks: we only need the map (name, mode, phase, scores), and player_id for the team and spectator check
    return std::format(
        "\"cs2go discord rpc\"\n"
        "{{\n"
        "\t\"uri\"\t\t\"http://127.0.0.1:{}\"\n"
        "\t\"timeout\"\t\"5.0\"\n"
        "\t\"buffer\"\t\"0.1\"\n"
        "\t\"throttle\"\t\"0.5\"\n"
        "\t\"heartbeat\"\t\"10.0\"\n"
        "\t\"data\"\n"
        "\t{{\n"
        "\t\t\"provider\"\t\"1\"\n"
        "\t\t\"map\"\t\"1\"\n"
        "\t\t\"player_id\"\t\"1\"\n"
        "\t}}\n"
        "}}\n",
        port);
}

// (re)writes the gsi cfg if it's missing or outdated. the engine reads it on startup, which hasn't happened yet
void EnsureGsiConfig(uint16_t port)
{
    std::string wanted = BuildGsiConfig(port);

    {
        std::ifstream in{ GsiConfigPath, std::ios::binary };
        if (in)
        {
            std::stringstream existing;
            existing << in.rdbuf();
            if (existing.str() == wanted)
            {
                return;
            }
        }
    }

    std::error_code ec;
    std::filesystem::create_directories(std::filesystem::path{ GsiConfigPath }.parent_path(), ec);

    std::ofstream out{ GsiConfigPath, std::ios::binary | std::ios::trunc };
    if (!out)
    {
        Platform::Print("Discord RPC: could not write {}, game state integration won't work\n", GsiConfigPath);
        return;
    }

    out << wanted;
}

} // namespace

void DiscordPresenceStart()
{
    const GCConfig &config = GetConfig();

    if (!config.m_discordEnabled)
    {
        return;
    }

    if (config.m_discordAppId.empty())
    {
        Platform::Print("Discord RPC: no app_id set in the discord_rpc section of config.txt, not starting\n");
        return;
    }

    s_state = new PresenceState;
    s_state->sceneStart = UnixNow();

    EnsureGsiConfig(config.m_discordGsiPort);

    if (!GsiServer::Start(config.m_discordGsiPort, OnGsiPayload))
    {
        Platform::Print("Discord RPC: could not listen on 127.0.0.1:{} (already in use?), not starting\n", config.m_discordGsiPort);
        return;
    }

    std::thread{ WorkerThread, config.m_discordAppId }.detach();
}