#include "stdafx.h"
#include "cs2hud.h"

// the hooks are specific to the 32-bit client and use __thiscall and SEH
#if defined(_WIN32) && !defined(_WIN64) && defined(_MSC_VER)

#include "config.h"

#include <mutex>

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>

// cs2's hud layout drives itself from c++ and js. here the csgo CSGOHudHealthArmor panel
// loads that layout instead, and we do the c++ half: root classes, dialog variables and the
// kill cards. the js half lives in the layout's own scripts.
// addresses are vas from client.dll, they're checked before anything gets hooked, on a different build we only log and skadoodle..

namespace
{

constexpr uint32_t kPrefBase = 0x10000000;

constexpr uint32_t kVaHudVtable2 = 0x10c57480; // CCSGOHudElement vtable, object + 0x14
constexpr uint32_t kVaUpdateThunk = 0x10523ed0; // slot 0x28, "add ecx, -0x14; jmp update"
constexpr uint32_t kVaSetDialogVar = 0x108b11f0; // CPanel2D::SetDialogVariable, thiscall
constexpr uint32_t kVaGetHudPlayer = 0x103e6340; // local or observed C_CSPlayer, cdecl
constexpr uint32_t kVaUiEngine = 0x1534d810; // global, panorama ui engine
constexpr uint32_t kVaGameEvents = 0x15334790; // global, IGameEventManager2 *
constexpr uint32_t kVaEngineClient = 0x1533478c; // global, IVEngineClient *

// the last CCSUsrMsg_EndOfMatchAllPlayersData the client got. the game server sends it when a match ends, and
// GetAllPlayersMatchDataJSO (the versus intro's data source) turns this very object into js
constexpr uint32_t kVaAllPlayersMsg = 0x10dfdad0; // static object, vtable at +0
constexpr uint32_t kVaAllPlayersVtable = 0x10b7e598;
constexpr uint32_t kVaParseFromArray = 0x10a60fd0; // cdecl (data, size, message), clears the message first
constexpr int kOffAllPlayersCount = 0xc; // allplayerdata, the repeated field's size
constexpr int kOffAllPlayersScene = 0x18; // scene, 0 unless a game server sent it

// C_CSPlayer
constexpr int kOffHealth = 0x100;
constexpr int kOffTeam = 0xf4; // 2 = t, 3 = ct
constexpr int kOffArmor = 0x117cc;
constexpr int kOffHelmet = 0x117c0;
constexpr int kOffHeavySuit = 0x117c1;
constexpr int kOffRoundKills = 0x99a0;
constexpr int kOffRoundHeadshots = 0x99a4;

constexpr int kPanelSetHasClass = 0x240 / 4; // vtable slots
constexpr int kEngineMakeSymbol = 0x268 / 4;

constexpr int kMaxClasses = 96;
constexpr int kMaxKills = 256;
constexpr int kMaxFaults = 50;

struct Alias
{
    const char *from;
    const char *to;
};

const Alias kAliases[] = {
    { "file://{resources}/layout/hud/hudhealtharmor.xml", "file://{resources}/layout/hud/hudhealthammocenter.xml" }, // note: in the xml you are still required to use 'CSGOHudHealthArmor. otherwise the game will shit itself with a invalid panel name. too bad
    { "hud-HA--active", "HUD--HA--active" },
};

using MakeSymbol_t = uint16_t(__thiscall *)(void *engine, const char *name);
using SetHasClass_t = void(__thiscall *)(void *panel, uint32_t symbol, bool on);
using SetDialogVar_t = void(__thiscall *)(void *panel, const char *name, const char *value);
using GetHudPlayer_t = void *(__cdecl *)();
using Update_t = void(__thiscall *)(void *self);
using ParseFromArray_t = bool(__cdecl *)(const void *data, int size, void *message);

BYTE *s_client;
Update_t s_origUpdate;
bool s_allPlayersWorks; // the addresses above checked out
int s_faults;
bool s_enabled = true;

BYTE *At(uint32_t va)
{
    return s_client + (va - kPrefBase);
}

// the hud stays quiet: its debug messages are thrown away here
template<typename... Args>
void Cs2HudPrint(const Args &...)
{
}

void Fault(const char *where)
{
    if (++s_faults == 1)
    {
        Cs2HudPrint("[cs2hud] exception in {}\n", where);
    }

    if (s_faults >= kMaxFaults)
    {
        s_enabled = false;
        Cs2HudPrint("[cs2hud] too many exceptions, turning off\n");
    }
}

// ---- pe helpers ----

bool FindSection(const char *name, BYTE *&start, DWORD &size)
{
    auto dos = (PIMAGE_DOS_HEADER)s_client;
    auto nt = (PIMAGE_NT_HEADERS)(s_client + dos->e_lfanew);
    auto section = IMAGE_FIRST_SECTION(nt);

    for (int i = 0; i < nt->FileHeader.NumberOfSections; i++, section++)
    {
        if (!strncmp((const char *)section->Name, name, 8))
        {
            start = s_client + section->VirtualAddress;
            size = section->Misc.VirtualSize;
            return true;
        }
    }

    return false;
}

// the string has to start right after a null so we don't match the tail of a longer one
BYTE *FindString(BYTE *data, DWORD size, const char *str)
{
    size_t len = strlen(str) + 1;

    for (DWORD i = 1; i + len <= size; i++)
    {
        if (data[i - 1] == 0 && !memcmp(data + i, str, len))
        {
            return data + i;
        }
    }

    return nullptr;
}

void Write32(void *where, DWORD value)
{
    DWORD old;
    VirtualProtect(where, 4, PAGE_EXECUTE_READWRITE, &old);
    memcpy(where, &value, 4);
    VirtualProtect(where, 4, old, &old);
    FlushInstructionCache(GetCurrentProcess(), where, 4);
}

// swaps every "push imm32" / "mov reg, imm32" that loads oldAddr
int RedirectImmediates(BYTE *text, DWORD size, DWORD oldAddr, DWORD newAddr)
{
    int count = 0;

    for (DWORD i = 1; i + 4 <= size; i++)
    {
        if (*(DWORD *)(text + i) != oldAddr)
        {
            continue;
        }

        BYTE op = text[i - 1];
        if (op == 0x68 || (op >= 0xb8 && op <= 0xbf))
        {
            Write32(text + i, newAddr);
            count++;
        }
    }

    return count;
}

// panel access 

uint16_t MakeSymbol(const char *name)
{
    void *engine = *(void **)At(kVaUiEngine);
    void **vtable = *(void ***)engine;
    return ((MakeSymbol_t)vtable[kEngineMakeSymbol])(engine, name);
}

// panel classes we've touched, so we only call into the panel when a state actually changes
struct ClassState
{
    char name[48];
    uint16_t symbol;
    int on; // -1 = never set
};

ClassState s_classes[kMaxClasses];
int s_numClasses;

void SetClass(void *panel, const char *name, bool on)
{
    ClassState *cls = nullptr;

    for (int i = 0; i < s_numClasses; i++)
    {
        if (!strcmp(s_classes[i].name, name))
        {
            cls = &s_classes[i];
            break;
        }
    }

    if (!cls)
    {
        if (s_numClasses >= kMaxClasses)
        {
            return;
        }

        cls = &s_classes[s_numClasses++];
        strncpy_s(cls->name, name, _TRUNCATE);
        cls->symbol = MakeSymbol(name);
        cls->on = -1;
    }

    if (cls->on == (on ? 1 : 0))
    {
        return;
    }

    void **vtable = *(void ***)panel;
    ((SetHasClass_t)vtable[kPanelSetHasClass])(panel, cls->symbol, on);
    cls->on = on ? 1 : 0;
}

int s_lastKillCount;

void SetKillCountVar(void *base, int kills)
{
    if (s_lastKillCount == kills)
    {
        return;
    }

    char text[16];
    _snprintf_s(text, _TRUNCATE, "%d", kills);
    ((SetDialogVar_t)At(kVaSetDialogVar))(base, "hud-HA-kill-count", text);
    s_lastKillCount = kills;
}

//  player_death -> kill card type
//
// from the client's own death notice handler (0x10518c50):
//   IGameEvent          [1] GetName  [6] GetInt  [9] GetString
//   IGameEventManager2  [3] AddListener(listener, name, serverside)
//   IVEngineClient      [9] GetPlayerForUserID

enum Pip
{
    PipDefault,
    PipHeadshot,
    PipBlast,
    PipBurn,
    PipSlash,
    PipShock,
    PipCount
};

const char *const kPipNames[PipCount] = { "default", "headshot", "blast", "burn", "slash", "shock" };

using EventGetName_t = const char *(__thiscall *)(void *ev);
using EventGetInt_t = int(__thiscall *)(void *ev, const char *key, int def);
using EventGetString_t = const char *(__thiscall *)(void *ev, const char *key, const char *def);
using AddListener_t = bool(__thiscall *)(void *mgr, void *listener, const char *name, bool serverside);
using UserIdToIndex_t = int(__thiscall *)(void *engine, int userId);

int PipForWeapon(const char *weapon, bool headshot)
{
    if (strstr(weapon, "knife") || strstr(weapon, "bayonet") || !strcmp(weapon, "axe")
        || !strcmp(weapon, "hammer") || !strcmp(weapon, "spanner") || !strcmp(weapon, "melee"))
    {
        return PipSlash;
    }

    if (!strcmp(weapon, "taser"))
    {
        return PipShock;
    }

    if (!strcmp(weapon, "hegrenade"))
    {
        return PipBlast;
    }

    if (!strcmp(weapon, "inferno") || !strcmp(weapon, "molotov") || !strcmp(weapon, "incgrenade")) // FOR some unknown reason, without 'inferno' the game would crash.. not sure why but yeah don't remove weapon inferno.
    {
        return PipBurn;
    }

    return headshot ? PipHeadshot : PipDefault;
}

struct DeathEvent
{
    DWORD time;
    int attacker; // entity index
    int victim;
    int pip;
    bool used;
};

DeathEvent s_events[16];
unsigned s_numEvents;

void PushEvent(int attacker, int victim, int pip)
{
    DWORD now = GetTickCount();

    // we can end up registered twice, drop the duplicate
    for (const DeathEvent &e : s_events)
    {
        if (!e.used && e.attacker == attacker && e.victim == victim && now - e.time < 200)
        {
            return;
        }
    }

    DeathEvent &e = s_events[s_numEvents++ % 16];
    e = { now, attacker, victim, pip, false };
}

struct DeathInfo
{
    int attacker;
    int victim;
    bool headshot;
    char weapon[64];
};

// no logging or objects with destructors in here, it's all inside __try
bool ReadDeathEvent(void *ev, DeathInfo &info)
{
    __try
    {
        void **vtable = *(void ***)ev;

        const char *name = ((EventGetName_t)vtable[1])(ev);
        if (!name || strcmp(name, "player_death"))
        {
            return false;
        }

        auto getInt = (EventGetInt_t)vtable[6];
        auto getString = (EventGetString_t)vtable[9];

        void *engine = *(void **)At(kVaEngineClient);
        if (!engine)
        {
            return false;
        }

        auto userIdToIndex = (UserIdToIndex_t)(*(void ***)engine)[9];

        info.attacker = userIdToIndex(engine, getInt(ev, "attacker", 0));
        info.victim = userIdToIndex(engine, getInt(ev, "userid", 0));
        info.headshot = getInt(ev, "headshot", 0) > 0;

        const char *weapon = getString(ev, "weapon", "");
        strncpy_s(info.weapon, weapon ? weapon : "", _TRUNCATE);
        return true;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Fault("player_death handler");
        return false;
    }
}

void OnGameEvent(void *ev)
{
    DeathInfo info;
    if (!ReadDeathEvent(ev, info))
    {
        return;
    }

    // world kill or suicide
    if (info.attacker <= 0 || info.attacker == info.victim)
    {
        return;
    }

    int pip = PipForWeapon(info.weapon, info.headshot);
    PushEvent(info.attacker, info.victim, pip);

    Cs2HudPrint("[cs2hud] kill {} -> {} with {} (headshot {}), card '{}'\n",
        info.attacker, info.victim, info.weapon, info.headshot, kPipNames[pip]);
}

struct DeathListener
{
    virtual ~DeathListener() {}
    virtual void FireGameEvent(void *ev) { OnGameEvent(ev); }
    virtual int GetEventDebugID() { return 42; }
};

DeathListener s_listener;
bool s_listenerAdded;
DWORD s_lastListenerTry;

// the event manager isn't always up when this starts, so yeah lets insure it is.. 
void EnsureListener()
{
    if (s_listenerAdded)
    {
        return;
    }

    DWORD now = GetTickCount();
    if (now - s_lastListenerTry < 3000)
    {
        return;
    }

    s_lastListenerTry = now;

    void *mgr = *(void **)At(kVaGameEvents);
    if (!mgr)
    {
        return;
    }

    void **vtable = *(void ***)mgr;
    s_listenerAdded = ((AddListener_t)vtable[3])(mgr, &s_listener, "player_death", false);
    Cs2HudPrint("[cs2hud] AddListener(player_death) -> {}\n", s_listenerAdded);
}

int EntityIndex(void *ent)
{
    void *networkable = (char *)ent + 8;
    void **vtable = *(void ***)networkable;
    return ((int(__thiscall *)(void *))vtable[10])(networkable);
}

//  kill cards

int s_prevKills;
int s_prevHeadshots;
BYTE s_killPip[kMaxKills]; // card type of every kill during the round you killed someone..
bool s_killConfirmed[kMaxKills]; // false = guessed from the headshot counter, true = matched to a player_death event....
DWORD s_killTime[kMaxKills];

enum FxState
{
    FxIdle,
    FxRestart, // class goes off this frame, back on the next
    FxRunning,
    FxStart // class goes on now
};

FxState s_fx;
DWORD s_fxStart;

void ResetKills()
{
    s_prevKills = 0;
    s_prevHeadshots = 0;
    memset(s_killPip, 0, sizeof(s_killPip));
    memset(s_killConfirmed, 0, sizeof(s_killConfirmed));
}

// the kill counter and the event can show up in either order, so pair them up here
void MatchEvents(int playerIndex, int kills)
{
    DWORD now = GetTickCount();
    int limit = kills < kMaxKills ? kills : kMaxKills;

    for (DeathEvent &e : s_events)
    {
        if (e.used)
        {
            continue;
        }

        if (now - e.time > 3000)
        {
            e.used = true;
            continue;
        }

        if (e.attacker != playerIndex)
        {
            continue;
        }

        for (int k = 0; k < limit; k++)
        {
            if (!s_killConfirmed[k] && now - s_killTime[k] <= 3000)
            {
                s_killPip[k] = (BYTE)e.pip;
                s_killConfirmed[k] = true;
                e.used = true;
                break;
            }
        }
    }
}

void DriveKills(void *base, void *panel, int kills, int headshots, int playerIndex)
{
    DWORD now = GetTickCount();

    // reset kill cards when the next round starts.
    if (kills < s_prevKills || headshots < s_prevHeadshots)
    {
        ResetKills();
    }

    if (kills > s_prevKills)
    {
        int added = kills - s_prevKills;
        int addedHeadshots = headshots - s_prevHeadshots;

        for (int i = 0; i < added && s_prevKills + i < kMaxKills; i++)
        {
            int k = s_prevKills + i;

            // best guess until the player_death event shows up and overrides it
            s_killPip[k] = (i >= added - addedHeadshots) ? PipHeadshot : PipDefault;
            s_killConfirmed[k] = false;
            s_killTime[k] = now;
        }

        s_fx = (s_fx == FxRunning) ? FxRestart : FxStart;
    }

    s_prevKills = kills;
    s_prevHeadshots = headshots;
    MatchEvents(playerIndex, kills);

    int shown = kills > 5 ? 5 : kills;

    for (int n = 1; n <= 5; n++)
    {
        char name[32];
        _snprintf_s(name, _TRUNCATE, "HUD--NumKills--%d", n);
        SetClass(panel, name, kills == n);
    }

    SetClass(panel, "HUD--NumKills--extra", kills > 5); // once you go above 5 kills, the extra panel moves above the other killcards and starts displaying the amount of kills you got after.

    for (int card = 1; card <= 5; card++)
    {
        bool visible = card <= shown;
        int pip = visible ? s_killPip[card - 1] : 0;

        for (int p = 0; p < PipCount; p++)
        {
            char name[40];
            _snprintf_s(name, _TRUNCATE, "HUD--Kill%d--%s", card, kPipNames[p]);
            SetClass(panel, name, visible && pip == p);
        }
    }

    SetKillCountVar(base, kills);

    if (s_fx == FxRestart)
    {
        SetClass(panel, "HUD--kill-fx", false);
        s_fx = FxStart;
    }
    else if (s_fx == FxStart)
    {
        SetClass(panel, "HUD--kill-fx", true);
        s_fx = FxRunning;
        s_fxStart = now;
    }
    else if (s_fx == FxRunning && now - s_fxStart > 750)
    {
        SetClass(panel, "HUD--kill-fx", false);
        s_fx = FxIdle;
    }
}

//  everyone's equipped items, for the versus intro
//
// the client only knows its own inventory, a game server only sends everyone's items once the match is over. the
// server gc shares them early instead (see ServerGC::BroadcastLoadouts), and here they go into the client's copy
// of the end of match message. the real one overwrites this when it arrives, and it is left alone if it is there
// already: the real message has a scene, ours leaves it at 0

std::mutex s_allPlayersMutex;
std::vector<uint8_t> s_allPlayersPending;
bool s_allPlayersHavePending;

std::vector<uint8_t> s_allPlayers; // what's currently supposed to be in the game's copy
bool s_allPlayersDirty;

bool ParseAllPlayers(void *message, const void *data, int size)
{
    __try
    {
        return ((ParseFromArray_t)At(kVaParseFromArray))(data, size, message);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

void InjectAllPlayers()
{
    {
        std::lock_guard lock{ s_allPlayersMutex };
        if (s_allPlayersHavePending)
        {
            s_allPlayers = std::move(s_allPlayersPending);
            s_allPlayersHavePending = false;
            s_allPlayersDirty = true;
        }
    }

    char *message = (char *)At(kVaAllPlayersMsg);
    int count = *(int *)(message + kOffAllPlayersCount);
    int scene = *(int *)(message + kOffAllPlayersScene);

    if (scene != 0)
    {
        // a game server sent the real thing
        s_allPlayersDirty = false;
        return;
    }

    if (s_allPlayers.empty())
    {
        if (s_allPlayersDirty)
        {
            // taken back: clear what we put there
            s_allPlayersDirty = false;
            if (count > 0)
            {
                ParseAllPlayers(message, "", 0);
                Cs2HudPrint("[cs2hud] cleared the players' loadouts\n");
            }
        }

        return;
    }

    // the game clears it on its own, when a level starts. put it back
    if (!s_allPlayersDirty && count > 0)
    {
        return;
    }

    s_allPlayersDirty = false;

    bool ok = ParseAllPlayers(message, s_allPlayers.data(), (int)s_allPlayers.size());
    Cs2HudPrint("[cs2hud] put {} bytes of loadouts into the client: {} ({} players)\n",
        s_allPlayers.size(), ok ? "ok" : "failed", *(int *)(message + kOffAllPlayersCount));

    if (!ok)
    {
        // don't retry every frame
        s_allPlayers.clear();
    }
}

//  per frame

void *s_lastBase;
void *s_prevPlayer;
int s_prevHealth;
int s_damageCount;

void OnNewPanel(char *base, void *panel)
{
    s_lastBase = base;
    s_numClasses = 0;
    s_lastKillCount = -99999;
    s_fx = FxIdle;
    ResetKills();

    // new level = redo the event manager.
    memset(s_events, 0, sizeof(s_events));
    s_numEvents = 0;
    s_listenerAdded = false;

    s_prevPlayer = nullptr;
    s_prevHealth = 0;
    s_damageCount = 0;

    Cs2HudPrint("[cs2hud] panel {}, inner panel {}\n", (void *)base, panel);
}

void Drive(char *base)
{
    void *panel = *(void **)(base + 4);
    if (!panel)
    {
        return;
    }

    // MakeSymbol needs it
    if (!*(void **)At(kVaUiEngine))
    {
        return;
    }

    if (base != s_lastBase)
    {
        OnNewPanel(base, panel);
    }

    EnsureListener();

    char *player = (char *)((GetHudPlayer_t)At(kVaGetHudPlayer))();
    int health = player ? *(int *)(player + kOffHealth) : 0;
    bool alive = player && health > 0;

    SetClass(panel, "HUD--HA--active", alive);
    SetClass(panel, "HUD--no-player", !alive);

    // every health drop moves the root to the next of HUD--evt-dmg-0..3, so back to back damage (molotov, multiple hits) still counts as a new event each time. the layout's script watches for the change and restarts the on-damage animations
    if (player != s_prevPlayer)
    {
        // switched to someone else (spectating), that isn't damage
        s_prevPlayer = player;
        s_prevHealth = health;
    }
    else
    {
        if (s_prevHealth > 0 && health < s_prevHealth)
        {
            s_damageCount++;
        }

        s_prevHealth = health;
    }

    for (int i = 0; i < 4; i++)
    {
        char name[24];
        _snprintf_s(name, _TRUNCATE, "HUD--evt-dmg-%d", i);
        SetClass(panel, name, (s_damageCount & 3) == i);
    }

    if (!alive)
    {
        return;
    }

    int team = *(int *)(player + kOffTeam);
    int armor = *(int *)(player + kOffArmor);

    SetClass(panel, "HUD--team--ct", team == 3);
    SetClass(panel, "HUD--team--terrorist", team == 2);
    SetClass(panel, "HUD--has-armor", armor > 0);
    SetClass(panel, "HUD--has-helmet", *(BYTE *)(player + kOffHelmet) != 0);
    SetClass(panel, "HUD--has-heavyassaultsuit", *(BYTE *)(player + kOffHeavySuit) != 0);

    // not HUD--health--low: its css paints a red glow on whichever element has the class. the layout script copies this one over to #hud-HA-main where the glow belongs
    SetClass(panel, "HUD--evt-health-low", health <= 20);

    DriveKills(base, panel, *(int *)(player + kOffRoundKills), *(int *)(player + kOffRoundHeadshots), EntityIndex(player));
}

void __fastcall Hk_Update(void *self, void *)
{
    // let the game's own update run first (health, armor, health bar)
    s_origUpdate(self);

    if (!s_enabled)
    {
        return;
    }

    static bool first = true;
    if (first)
    {
        first = false;
        Cs2HudPrint("[cs2hud] update hook is running\n");
    }

    __try
    {
        Drive((char *)self - 0x14);
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        Fault("update hook");
    }

    // its own guard, so a problem here can't take the hud down with it
    if (s_allPlayersWorks)
    {
        __try
        {
            InjectAllPlayers();
        }
        __except (EXCEPTION_EXECUTE_HANDLER)
        {
            s_allPlayersWorks = false;
            Cs2HudPrint("[cs2hud] exception putting the loadouts in, turning that off\n");
        }
    }
}

// ---- install ----

const BYTE kThunkBytes[4] = { 0x83, 0xc1, 0xec, 0xe9 }; // add ecx, -0x14; jmp rel32

bool FindClient()
{
    for (int i = 0; i < 600 && !s_client; i++)
    {
        s_client = (BYTE *)GetModuleHandleA("client.dll");

        if (!s_client)
        {
            s_client = (BYTE *)GetModuleHandleA("client.dll");
        }

        if (!s_client)
        {
            Sleep(100);
        }
    }

    return s_client != nullptr;
}

// the end of match message: static object, so its vtable is already there. the parse function starts with a frame
bool AllPlayersMatches()
{
    __try
    {
        return *(DWORD *)At(kVaAllPlayersMsg) == (DWORD)At(kVaAllPlayersVtable)
            && At(kVaParseFromArray)[0] == 0x55;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

// only static data in here, the ui engine global doesn't exist yet this early in startup
bool BuildMatches()
{
    __try
    {
        return *(DWORD *)(At(kVaHudVtable2) + 0x28) == (DWORD)At(kVaUpdateThunk)
            && !memcmp(At(kVaUpdateThunk), kThunkBytes, sizeof(kThunkBytes))
            && At(kVaSetDialogVar)[0] == 0x55
            && At(kVaGetHudPlayer)[0] == 0x55;
    }
    __except (EXCEPTION_EXECUTE_HANDLER)
    {
        return false;
    }
}

DWORD WINAPI InitThread(LPVOID)
{
    if (!FindClient())
    {
        Cs2HudPrint("[cs2hud] client module not found, or is incompatible, make sure you are using 1.38.8.1 so this works properly.\n");
        return 0;
    }

    Cs2HudPrint("[cs2hud] client module at {}\n", (void *)s_client);

    // we can find the module while the loader is still busy with it (relocations and such),
    // so give the checks a few seconds to pass before calling it an unknown build
    bool known = false;
    for (int i = 0; i < 100 && !(known = BuildMatches()); i++)
    {
        Sleep(100);
    }

    BYTE *text, *rdata;
    DWORD textSize, rdataSize;
    if (!FindSection(".text", text, textSize) || !FindSection(".rdata", rdata, rdataSize))
    {
        Cs2HudPrint("[cs2hud] couldn't find .text/.rdata\n");
        return 0;
    }

    for (const Alias &alias : kAliases)
    {
        BYTE *original = FindString(rdata, rdataSize, alias.from);
        if (!original)
        {
            Cs2HudPrint("[cs2hud] string not found: {}\n", alias.from);
            continue;
        }

        int patched = RedirectImmediates(text, textSize, (DWORD)original, (DWORD)alias.to);
        Cs2HudPrint("[cs2hud] {} -> {}: {} reference(s)\n", alias.from, alias.to, patched);
    }

    if (!known)
    {
        Cs2HudPrint("[cs2hud] unknown client build, not hooking (the layout redirect above stays)\n");
        return 0;
    }

    s_allPlayersWorks = AllPlayersMatches();
    if (!s_allPlayersWorks)
    {
        Cs2HudPrint("[cs2hud] end of match message not found, the versus intro won't get other players' loadouts\n");
    }

    BYTE *slot = At(kVaHudVtable2) + 0x28;
    s_origUpdate = (Update_t)At(kVaUpdateThunk);

    DWORD old;
    VirtualProtect(slot, 4, PAGE_READWRITE, &old);
    *(DWORD *)slot = (DWORD)&Hk_Update;
    VirtualProtect(slot, 4, old, &old);

    Cs2HudPrint("[cs2hud] hooked update (vtable slot at {})\n", (void *)slot);
    return 0;
}

}

void Cs2HudSetAllPlayersData(const void *data, uint32_t size)
{
    std::lock_guard lock{ s_allPlayersMutex };
    s_allPlayersPending.assign((const uint8_t *)data, (const uint8_t *)data + (data ? size : 0));
    s_allPlayersHavePending = true;
}

void Cs2HudStart()
{
    if (!GetConfig().m_cs2hudEnabled)
    {
        return;
    }

    if (HANDLE thread = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr))
    {
        CloseHandle(thread);
    }
}

#else // not 32-bit msvc

void Cs2HudStart()
{
}

void Cs2HudSetAllPlayersData(const void *, uint32_t)
{
}

#endif
