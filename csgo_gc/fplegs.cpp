// fplegs - first-person legs for the final legacy CS:GO build (client.dll, 12 Oct 2023).
//
// Built into cs2go_gc: started from InstallGC (see main.cpp) and tuned live through
// cl_fp_legs_* console variables (see fplegs_cvar.h for how those get registered).
// Defaults can be set in the "fplegs" block of cs2go/gc/config.txt.
//
// How it works:
//   1. Hooks C_CSPlayer's IClientRenderable::ShouldDraw (vtable slot 3) so the
//      local player is drawn while alive in first person.
//   2. Hooks C_CSPlayer's IClientRenderable::SetupBones (slot 13). After the
//      game builds the bones, the head/neck/arm chains are collapsed to zero
//      scale and the whole body is pushed back along the body yaw so the
//      camera isn't inside the torso.
//
// All addresses below were taken from this exact build of client.dll and are
// checked at startup; on any mismatch the mod does nothing.

#include "stdafx.h"
#include "fplegs.h"

// 32-bit msvc only: the hooks are specific to the 32-bit client.dll and use __thiscall/SEH
#if defined(_WIN32) && !defined(_WIN64) && defined(_MSC_VER)

#include "config.h"
#include "fplegs_cs2anim.h"
#include "fplegs_wallclip.h"
#include <fstream>
#include "fplegs_cvar.h"
#include "fplegs_netvar.h"

#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX // windows.h defines min/max macros that break std::min/std::max
#endif
#include <windows.h>
#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <cstdio>
#include <cstdarg>
#include <cstdlib>
#include <intrin.h>
#include <mutex>
#include <string>
#include <vector>

namespace {

// ---------------------------------------------------------------------------
// Build-specific constants (client.dll, TimeDateStamp 0x65272025)
// ---------------------------------------------------------------------------
constexpr uint32_t kExpectedTimestamp = 0x65272025;
constexpr uint32_t kExpectedImageSize = 0x05509000;
constexpr uint32_t kTeamSlotImageSize = 0x0551A000; // same build with the per-team loadout slot patch
constexpr uint32_t kPistolReloadImageSize = 0x0551B000;

constexpr uintptr_t kRva_CSPlayer_RenderableVT = 0x00BFCA8C; // C_CSPlayer, IClientRenderable sub-vtable
constexpr uintptr_t kRva_ShouldDraw            = 0x003E7E80; // expected original of slot 3
constexpr uintptr_t kRva_SetupBones            = 0x003E8480; // expected original of slot 13
constexpr int       kSlot_GetRenderAngles      = 2;
constexpr int       kSlot_ShouldDraw           = 3;
constexpr int       kSlot_SetupBones           = 13;
constexpr int       kSlot_DrawModel            = 9;

constexpr uintptr_t kRva_LocalPlayerActive = 0x052BF6D8; // active local player
constexpr uintptr_t kRva_LocalPlayerSlots  = 0x03249DEC; // per split-screen slot array, [0] fallback

// C_BaseEntity / C_BaseAnimating field offsets (from the entity base, not the renderable)
constexpr uintptr_t kOff_LifeState  = 0x25F;  // m_lifeState, 0 = alive
constexpr uintptr_t kOff_BoneArray  = 0x26A8; // CBoneAccessor::m_pBones (matrix3x4_t*)
constexpr uintptr_t kOff_StudioHdr  = 0x2950; // CStudioHdr*
constexpr uintptr_t kOff_ViewOffsetZ = 0x110; // m_vecViewOffset[2]
constexpr uintptr_t kOff_DuckAmount  = 0x2FBC; // m_flDuckAmount (0..1)
constexpr int       kSlot_GetRenderOrigin = 1;

// C_BaseWeaponWorldModel (the third-person gun), IClientRenderable sub-vtable
constexpr uintptr_t kRva_WorldModel_RenderableVT = 0x00B90D0C;
constexpr uintptr_t kRva_WM_ShouldDraw          = 0x001A7EB0;
constexpr uintptr_t kRva_WM_DrawModel           = 0x001A7770;

// C_EconWearable (cosmetic gloves), IClientRenderable sub-vtable. Its DrawModel slot
// points at the shared C_BaseAnimating::DrawModel; patching this table only affects wearables.
constexpr uintptr_t kRva_Wearable_RenderableVT = 0x00CBAE78;
constexpr uintptr_t kRva_Wear_DrawModel        = 0x001D4120;
constexpr uintptr_t kOff_Wear_OwnerHandle      = 0x14C; // read as +0x148 from the renderable
constexpr uintptr_t kOff_Wear_OtherHandle      = 0x308; // read as +0x304 from the renderable
constexpr uintptr_t kOff_WM_WeaponHandle        = 0x2A00; // world model -> weapon (0x29FC from the renderable)
constexpr uintptr_t kOff_Weapon_OwnerHandle     = 0x3240; // weapon -> owner
constexpr uintptr_t kRva_EntityTable            = 0x04E051CC; // handle -> entity table, 16-byte entries
constexpr uintptr_t kRva_Caller_UpdateVisibility = 0x001E6A05;
// Return address inside the player's "draw my attached children" loop (func 0x3DEA10),
// right after it calls each child's ShouldDraw.
constexpr uintptr_t kRva_Caller_PlayerChildren   = 0x003DEB36;
// The gun's own DrawModel (0x1A7770) asks ShouldDraw again before drawing; this is
// the return address of that call.
constexpr uintptr_t kRva_Caller_WMDrawRecheck    = 0x001A7790;
thread_local bool t_wmShadowDraw = false;
// Draw flags of the local player's draw in progress on this thread (0 = none).
thread_local int             t_localDrawFlags = 0;

// studiohdr_t / mstudiobone_t (public Source model format, v49)
constexpr uintptr_t kHdr_NumBones   = 0x9C;
constexpr uintptr_t kHdr_BoneIndex  = 0xA0;
constexpr uintptr_t kBone_Stride    = 0xD8;
constexpr uintptr_t kBone_NameIndex = 0x00;
constexpr uintptr_t kBone_Parent    = 0x04;

constexpr int kMaxBones = 256;

struct Mat34 { float m[3][4]; };

// ---------------------------------------------------------------------------
// Config: a plain copy of the cl_fp_legs_* convars, refreshed by SyncConfig()
// ---------------------------------------------------------------------------
struct Config {
    bool        enabled   = true;
    bool        cs2Anims  = true;    // play CS2's lower-body animations instead of CS:GO's
    bool        parachute = true;    // CS2's parachute animations
    bool        wallClip  = true;    // keep the legs out of walls, like CS2
    float       back      = -4.0f;   // units to push the body back along body yaw
    float       side      = 1.0f;   // units to move the legs to the right (negative = left)
    float       crouchJumpBack = 3.0f; // extra push back in a crouched jump
    float       ladderStride = 64.0f; // height climbed per step cycle
    float       ladderCrouch = 12.0f; // how far the hips drop when crouched on a ladder
    float       actionBack = 6.0f;   // planting/defusing: legs moved back this far
    float       ladderUp = 6.0f;     // on ladders: hips raised this far
    float       mjDistance = 60.0f;  // how far you can get from your feet
    bool        mj = true;           // easter egg lean
    int         mjKey = 18;          // virtual-key code that toggles it (18 = Alt)
    float       mjAngle = 60.0f;
    float       ladderShift = 8.0f;  // on ladders: the whole legs moved back from the camera
    float       ladderBack = 10.0f; // on ladders: hips pushed this far back from the rungs
    float       turnLimit = 50.0f;  // most the legs trail behind the view, degrees (0 = off)
    float       turnStart = 25.0f;  // standing still, the feet stay put until the view is this far round
    float       turnSpeed = 300.0f; // how fast they step round, deg/s
    float       turnPivot = 0.5f;   // 0 = swing round the camera, 1 = round the hips
    float       moveBack  = 3.0f;    // extra hip push while moving
    float       crouchHipBack = 14.0f; // hip_back when fully crouched
    float       crouchHipDrop = 0.0f;  // 0..1: how much of hip_drop still applies when crouched
    float       down      = 0.0f;   // units to lower the body (negative raises)
    bool        debug3p   = false;  // also apply bone edits in third person (diagnostic)
    float       crouchAlpha = 0.35f; // leg opacity when fully crouched (1 = no fade)
    float       heightSmooth = 0.15f; // seconds; removes body bob vs camera (0 = off)
    float       crouchBack   = 4.0f;  // extra units pushed back when fully crouched
    float       hipBack      = 12.0f;  // units the hips move back while the feet stay planted (leg IK)
    bool        strict       = true;  // only the visibility update hears "yes, draw the local player"
    float       hipUp        = 8.0f;  // units the hips are raised (with HipBack)
    bool        hipDrop      = false; // also lower the hips so straight legs still reach the feet
    float       bodyFollow   = 1.0f;  // 0..1: how much the legs-view body snaps to where you look
    float       spineTilt    = 0.0f; // degrees the visible torso (spine_0 and up) is bent back
    float       pelvisTilt   = 0.0f; // degrees the pelvis is tipped back so the cut-off waist faces away
    int         shadowMode   = 3;     // 0 none, 1 legs-only, 2 full body, 3 full body minus ShadowHideRoots
    bool        shadowGun    = false;  // draw your gun in the shadow (modes 2 and 3)
    bool        shadowFollow = false;  // move the shadow body back by Back/CrouchBack too
    std::vector<std::string> shadowHideRoots{ "neck_0" };
    std::vector<std::string> hideRoots{ "spine_0" };
    std::string collapseTo   = "pelvis"; // hidden bones are squashed onto this bone
    float       collapseDown = 0.0f;     // ...and this many units below it
    bool        spectate     = true;     // also give the player you spectate in first person (in-eye) legs
} g_cfg;

std::atomic<bool>  g_enabled{ true };
std::atomic<bool>  g_fpActive{ false }; // local player is alive and in first person this frame

uintptr_t g_client = 0;
DWORD     g_mainThread = 0;

// Diagnostics (shown in a console window once per second)
std::atomic<long> c_sdAll{0}, c_sdLocal{0}, c_sdOrigTrue{0}, c_sdForced{0};
std::atomic<long> c_sbLocal{0}, c_sbApplied{0}, c_dmLocal{0}, c_dmDrew{0};
std::atomic<bool> g_bonesOn{ true };
// Diagnostics (F10 / F11): turn parts of the legs-view edit off to find what hides the muzzle flash.
std::atomic<bool> g_diagNoCollapse{ false }, g_diagNoMove{ false };
std::atomic<long> c_flagForced{0};

// Who calls ShouldDraw for the local player (return addresses as client.dll RVAs)
struct CallerTally { uintptr_t rva; long n; };
CallerTally g_callers[16];
std::mutex  g_callerMutex;
void NoteCaller(uintptr_t ret) {
    uintptr_t rva = ret - g_client;
    std::lock_guard<std::mutex> l(g_callerMutex);
    for (auto& c : g_callers) {
        if (c.rva == rva) { ++c.n; return; }
        if (c.n == 0) { c.rva = rva; c.n = 1; return; }
    }
}   // F9: bone edits on/off (diagnostic)
std::atomic<int>  d_numBones{-1}, d_anchor{-1}, d_hidden{-1}, d_rigOk{-1};
std::atomic<long> c_preSetup{0}, c_rebuiltInDraw{0};
std::atomic<float> g_lastBoneTime{0.0f};
bool BuildRig(const char* sh);

// printf-style, goes to the game console (and gc_log.txt) depending on log_output in config.txt
void Log(const char* fmt, ...) {
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof(buf), fmt, ap); va_end(ap);
    Platform::Print("{}", buf);
}

using ShouldDraw_t      = bool(__thiscall*)(void* rend);
using SetupBones_t      = bool(__thiscall*)(void* rend, Mat34* out, int maxBones, int mask, float time);
using GetRenderAngles_t = const float*(__thiscall*)(void* rend);
using GetRenderOrigin_t = const float*(__thiscall*)(void* rend);
using DrawModel_t       = int(__thiscall*)(void* rend, int flags, const uint8_t* instance); // instance[0] = alpha

ShouldDraw_t      o_ShouldDraw      = nullptr;
SetupBones_t      o_SetupBones      = nullptr;
GetRenderAngles_t o_GetRenderAngles = nullptr;
GetRenderOrigin_t o_GetRenderOrigin = nullptr;
DrawModel_t       o_DrawModel       = nullptr;
ShouldDraw_t      o_WM_ShouldDraw   = nullptr;
DrawModel_t       o_WM_DrawModel    = nullptr;
DrawModel_t       o_Wear_DrawModel  = nullptr;
using GetModelRenderable_t = void*(__thiscall*)(void* rend);
GetModelRenderable_t o_WM_GetModelRenderable = nullptr;
constexpr int       kSlot_GetClientModelRenderable = 37;
constexpr uintptr_t kRva_WM_GetModelRenderable     = 0x001A7950;
constexpr uintptr_t kRva_WM_SetupBones             = 0x001A79F0; // slot 13
constexpr uintptr_t kRva_Wear_SetupBones           = 0x001D3140; // slot 13
SetupBones_t o_WM_SetupBones = nullptr, o_Wear_SetupBones = nullptr;

// ---------------------------------------------------------------------------
// Helpers
// ---------------------------------------------------------------------------
char* LocalPlayer() {
    char* lp = *reinterpret_cast<char**>(g_client + kRva_LocalPlayerActive);
    if (!lp) lp = *reinterpret_cast<char**>(g_client + kRva_LocalPlayerSlots);
    return lp;
}

inline char* EntFromRend(void* rend) { return static_cast<char*>(rend) - 4; }

constexpr uint32_t kMaxEntityIndex = 4096; // NUM_ENT_ENTRIES in the client entity list

char* EntFromHandle(uint32_t h) {
    if (h == 0xFFFFFFFFu || (h & 0xFFFF) >= kMaxEntityIndex) return nullptr;
    char* e = reinterpret_cast<char*>(g_client + kRva_EntityTable) + (h & 0xFFFF) * 16;
    if (*reinterpret_cast<uint32_t*>(e + 4) != (h >> 16)) return nullptr;
    return *reinterpret_cast<char**>(e);
}

// ---------------------------------------------------------------------------
// The player whose body gets legs: you, or the player you are spectating in first
// person (in-eye). Everything below that used to ask "is this the local player?" asks
// "is this the player in view?" instead.
//
// m_iObserverMode / m_hObserverTarget live on the local player. Their offsets aren't
// hardcoded: they're looked up in the client's RecvTables (see ResolveSpectateOffsets) and
// stay 0 (= spectating unsupported, legs only for yourself) if that didn't work out.
// ---------------------------------------------------------------------------
constexpr int kObserverModeInEye = 4; // OBS_MODE_IN_EYE
std::atomic<uint32_t> g_offObserverMode{ 0 };
std::atomic<uint32_t> g_offObserverTarget{ 0 };

// The player in view when spectating in-eye, or null. Only meaningful once the offsets resolved.
char* InEyeTarget(char* lp) {
    uint32_t offMode = g_offObserverMode.load(), offTarget = g_offObserverTarget.load();
    if (!lp || !offMode || !offTarget) return nullptr;
    if (*reinterpret_cast<int*>(lp + offMode) != kObserverModeInEye) return nullptr;
    char* target = EntFromHandle(*reinterpret_cast<uint32_t*>(lp + offTarget));
    return target != lp ? target : nullptr;
}

char* ViewPlayer() {
    static char* s_prev = nullptr;
    char* lp = LocalPlayer();
    char* vp = lp;
    if (lp && g_cfg.spectate) {
        if (char* target = InEyeTarget(lp)) vp = target;
    }
    if (vp != s_prev) {
        // Switched to someone else (or back to ourselves): the "legs are active" state belonged to
        // the previous player and nothing may refresh it until that player's visibility is updated.
        s_prev = vp;
        g_fpActive = false;
    }
    return vp;
}
inline bool IsSpectatedView(char* ent) { return ent != LocalPlayer(); }

// Is this weapon world model held by the player in view?
bool WorldModelIsLocal(char* wm) {
    char* weapon = EntFromHandle(*reinterpret_cast<uint32_t*>(wm + kOff_WM_WeaponHandle));
    if (!weapon) return false;
    char* owner = EntFromHandle(*reinterpret_cast<uint32_t*>(weapon + kOff_Weapon_OwnerHandle));
    return owner && owner == ViewPlayer();
}
// True if this world model belongs to the gun the local player is holding right now
// (not one of the other weapons in the inventory, which the game keeps hidden).
// MainViewForward: the current view's forward vector, written by the view renderer
// (AngleVectors at 0x1038D08C fills forward/right/up at 0x15245AD8/AE4/AF0).
constexpr uintptr_t kRva_MainViewForward = 0x05245AD8;
constexpr uintptr_t kOff_Flags = 0x104;              // m_fFlags (from the RecvTable)
uint32_t       g_offDefusing = 0, g_offProgressBar = 0, g_offGrabbing = 0; // netvars, 0 = not found
uint32_t       g_offStartedArming = 0; // CC4::m_bStartedArming, 0 = not found
uint32_t       g_offIsWalking = 0;     // m_bIsWalking, 0 = not found
uint32_t       g_offLadderNormal = 0; // m_vecLadderNormal (netvar), 0 = not found
constexpr uintptr_t kOff_ActiveWeaponHandle = 0x2F08; // m_hActiveWeapon (from the RecvTable)
bool WorldModelIsActiveLocal(char* wm) {
    char* lp = ViewPlayer();
    if (!lp) return false;
    char* weapon = EntFromHandle(*reinterpret_cast<uint32_t*>(wm + kOff_WM_WeaponHandle));
    return weapon && weapon == EntFromHandle(*reinterpret_cast<uint32_t*>(lp + kOff_ActiveWeaponHandle));
}
inline bool  IsAlive(char* ent)      { return *reinterpret_cast<uint8_t*>(ent + kOff_LifeState) == 0; }

std::vector<std::string> SplitList(const std::string& s) {
    std::vector<std::string> out; std::string cur;
    for (char c : s + ",") {
        if (c == ',') { if (!cur.empty()) out.push_back(cur); cur.clear(); }
        else if (c != ' ') cur += c;
    }
    return out;
}

// ---------------------------------------------------------------------------
// Console variables. Defaults are the values from the old fplegs.ini; the "fplegs"
// block in config.txt overrides them (key = name without the cl_fp_legs_ prefix).
// ---------------------------------------------------------------------------
using FpCvar::Var;
//                          name                            default   help                                                             min   max
Var cv_enable       { "cl_fp_legs_enable",            "1",    "1 = show your legs in first person, 0 = off (bind a key with: toggle cl_fp_legs_enable)", 0, 1 };
Var cv_cs2Anims     { "cl_fp_legs_cs2_anims",         "1",    "1 = legs play CS2's walk/run/crouch/jump/land animations, 0 = CS:GO's own", 0, 1 };
Var cv_parachute    { "cl_fp_legs_parachute",         "1",    "1 = play CS2's parachute animations while gliding", 0, 1 };
Var cv_wallClip     { "cl_fp_legs_wall_clip",         "1",    "1 = keep the legs from poking into walls, like CS2", 0, 1 };
Var cv_back         { "cl_fp_legs_back",              "-4",    "Units to push the body back so the camera isn't inside the torso (try 0-8)" };
Var cv_side         { "cl_fp_legs_side",              "1",    "Units to move the legs to the right (negative = left)" };
Var cv_crouchHipBack { "cl_fp_legs_crouch_hip_back",  "14",   "hip_back used when fully crouched (hip_back is for standing)" };
Var cv_crouchHipDrop { "cl_fp_legs_crouch_hip_drop",  "0",    "0..1: how much hip_drop still lowers the hips when crouched", 0, 1 };
Var cv_crouchJumpBack { "cl_fp_legs_crouch_jump_back", "3",  "Extra units the legs are pushed back in a crouched jump" };
Var cv_ladderStride { "cl_fp_legs_ladder_stride",     "64",  "Height climbed per step cycle on ladders (bigger = slower legs)", 16, 256 };
Var cv_ladderCrouch { "cl_fp_legs_ladder_crouch",     "12",  "How far the hips drop when you crouch on a ladder" };
Var cv_actionBack   { "cl_fp_legs_action_back",       "6",   "While planting or defusing, units the legs are moved back" };
Var cv_ladderUp     { "cl_fp_legs_ladder_up",         "6",   "On ladders, units the hips are raised" };
Var cv_mj           { "cl_fp_legs_mj",                "1",   "Easter egg: hold the key to plant your feet and lean" };
Var cv_mjDistance   { "cl_fp_legs_mj_distance",       "60",  "How far you can get from your planted feet before they let go (39 = 1 m)", 10, 120 };
Var cv_mjKey        { "cl_fp_legs_mj_key",            "18",  "Key code to hold for the lean (18 = Alt, 0 = no key)" };
Var cv_mjAngle      { "cl_fp_legs_mj_angle",          "60",  "Steepest the lean gets, degrees", 0, 60 };
Var cv_ladderShift  { "cl_fp_legs_ladder_shift",      "8",   "On ladders, units the whole legs are moved back (hides the waist)" };
Var cv_ladderBack   { "cl_fp_legs_ladder_back",       "10",  "On ladders, units the hips are pushed back from the rungs (hides the waist)" };
Var cv_turnLimit    { "cl_fp_legs_turn_limit",        "50",  "Most the legs trail behind your view when you turn, degrees (0 = locked to the view)", 0, 90 };
Var cv_turnStart    { "cl_fp_legs_turn_start",        "25",  "Standing still, the feet stay put until you have turned this many degrees", 0, 90 };
Var cv_turnSpeed    { "cl_fp_legs_turn_speed",        "300", "How fast the legs step round to catch up, degrees per second", 30, 2000 };
Var cv_turnPivot    { "cl_fp_legs_turn_pivot",        "0.5", "0 = trailing legs swing round the camera (feet stay put better), 1 = round the hips (waist stays hidden better)", 0, 1 };
Var cv_moveBack     { "cl_fp_legs_move_back",         "3",    "Extra units the hips are pushed back while you move or jump" };
Var cv_down         { "cl_fp_legs_down",              "0",    "Units to lower the body (negative raises it)" };
Var cv_crouchBack   { "cl_fp_legs_crouch_back",       "4",    "Extra units the legs are pushed back when fully crouched" };
Var cv_crouchAlpha  { "cl_fp_legs_crouch_alpha",      "0.35", "Leg opacity when fully crouched (may have no effect: player models are compiled opaque)", 0, 1 };
Var cv_heightSmooth { "cl_fp_legs_height_smoothing",  "0",    "Smooths body bob vs the camera when crouching/landing, in seconds (0 = off)", 0, 1 };
Var cv_hipBack      { "cl_fp_legs_hip_back",          "12",    "Move the hips back this many units while the feet stay planted (0 = off, try 6-14)" };
Var cv_hipUp        { "cl_fp_legs_hip_up",            "8",    "Raise the hips by this many units together with hip_back (try 0-6)" };
Var cv_hipDrop      { "cl_fp_legs_hip_drop",          "0",    "1 = also lower the hips so straight legs still reach the feet (bends the knees more)", 0, 1 };
Var cv_pelvisTilt   { "cl_fp_legs_pelvis_tilt",       "0",    "Tip the pelvis back by this many degrees (0 = off, try 20-60)" };
Var cv_spineTilt    { "cl_fp_legs_spine_tilt",        "0",   "Bend the visible torso back by this many degrees (0 = off, try 20-70)" };
Var cv_bodyFollow   { "cl_fp_legs_body_follow",       "1",    "0..1: how quickly the body turns to where you look (1 = instantly like CS2, 0 = CS:GO behaviour)", 0, 1 };
Var cv_strict       { "cl_fp_legs_strict_shoulddraw", "1",    "1 = only the visibility update is told to draw you (keeps muzzle flash in first person). Set 0 if the legs vanish", 0, 1 };
Var cv_hideRoots    { "cl_fp_legs_hide_roots",        "spine_0", "Comma separated bones to hide, with everything attached below them (spine_0 leaves only hips and legs)" };
Var cv_collapseTo   { "cl_fp_legs_collapse_to",       "pelvis", "Hidden bones are squashed onto this bone (pelvis folds the cut-off torso into the hips)" };
Var cv_collapseDown { "cl_fp_legs_collapse_down",     "0",    "...and this many units below it" };
Var cv_shadowMode   { "cl_fp_legs_shadow_mode",       "2",    "Your own shadow in first person: 0 none, 1 legs only, 2 full body + gun, 3 full body + gun minus shadow_hide_roots", 0, 3 };
Var cv_shadowHide   { "cl_fp_legs_shadow_hide_roots", "neck_0", "Bones left out of the shadow with shadow_mode 3" };
Var cv_shadowGun    { "cl_fp_legs_shadow_gun",        "1",    "EXPERIMENTAL: draw your gun in the shadow (shadow_mode 2 and 3)", 0, 1 };
Var cv_spectate     { "cl_fp_legs_spectate",          "1",    "1 = also show the legs of the player you are spectating in first person (in-eye view)", 0, 1 };
Var cv_debug3p      { "cl_fp_legs_debug_3p",         "0",    "Diagnostic: also apply the bone edits in third person", 0, 1 };
Var cv_debug        { "cl_fp_legs_debug",             "0",    "Diagnostic: print hook statistics to the console once per second", 0, 1 };
Var cv_diagBones    { "cl_fp_legs_diag_bones",        "1",    "Diagnostic: 0 = skip all bone edits (shows the full body)", 0, 1 };
Var cv_diagNoCollapse { "cl_fp_legs_diag_no_collapse", "0",   "Diagnostic: 1 = don't hide the upper body", 0, 1 };
Var cv_diagNoMove   { "cl_fp_legs_diag_no_move",      "0",    "Diagnostic: 1 = don't move the body (back/hip_back/tilts)", 0, 1 };

Var* const g_vars[] = {
    &cv_enable, &cv_cs2Anims, &cv_parachute, &cv_wallClip, &cv_back, &cv_side, &cv_ladderStride, &cv_ladderCrouch, &cv_ladderBack, &cv_ladderShift, &cv_actionBack, &cv_ladderUp, &cv_mj, &cv_mjDistance, &cv_mjKey, &cv_mjAngle, &cv_turnLimit, &cv_turnStart, &cv_turnSpeed, &cv_turnPivot, &cv_moveBack, &cv_crouchJumpBack, &cv_crouchHipBack, &cv_crouchHipDrop, &cv_down, &cv_crouchBack, &cv_crouchAlpha, &cv_heightSmooth, &cv_hipBack, &cv_hipUp,
    &cv_hipDrop, &cv_pelvisTilt, &cv_spineTilt, &cv_bodyFollow, &cv_strict, &cv_hideRoots, &cv_collapseTo,
    &cv_collapseDown, &cv_shadowMode, &cv_shadowHide, &cv_shadowGun, &cv_spectate, &cv_debug3p, &cv_debug, &cv_diagBones,
    &cv_diagNoCollapse, &cv_diagNoMove,
};

// Per-model bone plan, rebuilt when the local player's model changes.
struct BonePlan {
    const char*       hdr = nullptr;
    int               numBones = 0;
    int               anchor = 0;      // collapsed bones are squashed onto this bone
    std::vector<bool> hidden;
};
BonePlan   g_plan;        // legs view: hide upper body, squash into CollapseTo
BonePlan   g_shadowPlan;  // ShadowMode 3: hide ShadowHideRoots, squash onto their parent
BonePlan   g_fullPlan;    // ShadowMode 2 + ShadowFollowBack: hide nothing, only shift
std::mutex g_planMutex;

bool BuildPlan(const char* sh, BonePlan& plan, const std::vector<std::string>& roots, const std::string& collapseTo) {
    int num = *reinterpret_cast<const int*>(sh + kHdr_NumBones);
    int idx = *reinterpret_cast<const int*>(sh + kHdr_BoneIndex);
    if (num <= 0 || num > kMaxBones || idx <= 0) return false;

    plan.hdr = sh;
    plan.numBones = num;
    plan.anchor = 0;
    plan.hidden.assign(num, false);

    int firstRoot = -1;
    for (int i = 0; i < num; ++i) {
        const char* bone   = sh + idx + i * kBone_Stride;
        const char* name   = bone + *reinterpret_cast<const int*>(bone + kBone_NameIndex);
        int         parent = *reinterpret_cast<const int*>(bone + kBone_Parent);

        bool isRoot = false;
        for (auto& r : roots)
            if (_stricmp(name, r.c_str()) == 0) { isRoot = true; break; }

        // Studio bones are stored parent-before-child, so one pass is enough.
        if (isRoot || (parent >= 0 && parent < i && plan.hidden[parent])) plan.hidden[i] = true;
        if (isRoot && firstRoot < 0) {
            firstRoot = i;
            if (parent >= 0) plan.anchor = parent; // e.g. spine_3 for neck_0
        }
    }
    // Squash target: a named bone (default pelvis) so the cut folds down into the hips
    // instead of opening up towards the camera.
    if (!collapseTo.empty()) {
        for (int i = 0; i < num; ++i) {
            const char* bone = sh + idx + i * kBone_Stride;
            const char* name = bone + *reinterpret_cast<const int*>(bone + kBone_NameIndex);
            if (_stricmp(name, collapseTo.c_str()) == 0 && !plan.hidden[i]) { plan.anchor = i; break; }
        }
    }
    return firstRoot >= 0;
}

// Copy the convars into g_cfg. Cheap, runs at most every 50 ms from the render hooks.
std::mutex g_cfgMutex;
void SyncConfig(bool force = false) {
    static std::atomic<DWORD> last{ 0 };
    DWORD now = GetTickCount();
    if (!force && now - last.load() < 50) return;
    std::unique_lock<std::mutex> lock(g_cfgMutex, std::try_to_lock);
    if (!lock.owns_lock()) return;
    last = now;

    g_cfg.enabled      = cv_enable.Bool();
    g_enabled          = g_cfg.enabled;
    g_cfg.cs2Anims     = cv_cs2Anims.Bool();
    g_cfg.parachute    = cv_parachute.Bool();
    g_cfg.wallClip     = cv_wallClip.Bool();
    g_cfg.back         = cv_back.Float();
    g_cfg.side         = cv_side.Float();
    g_cfg.crouchHipBack = cv_crouchHipBack.Float();
    g_cfg.crouchHipDrop = cv_crouchHipDrop.Float();
    g_cfg.ladderStride = cv_ladderStride.Float();
    g_cfg.ladderCrouch = cv_ladderCrouch.Float();
    g_cfg.ladderBack   = cv_ladderBack.Float();
    g_cfg.ladderShift  = cv_ladderShift.Float();
    g_cfg.ladderUp     = cv_ladderUp.Float();
    g_cfg.actionBack   = cv_actionBack.Float();
    g_cfg.mj           = cv_mj.Bool();
    g_cfg.mjDistance   = cv_mjDistance.Float();
    g_cfg.mjKey        = cv_mjKey.Int();
    g_cfg.mjAngle      = cv_mjAngle.Float();
    g_cfg.turnLimit    = cv_turnLimit.Float();
    g_cfg.turnStart    = cv_turnStart.Float();
    g_cfg.turnSpeed    = cv_turnSpeed.Float();
    g_cfg.turnPivot    = cv_turnPivot.Float();
    g_cfg.moveBack     = cv_moveBack.Float();
    g_cfg.crouchJumpBack = cv_crouchJumpBack.Float();
    g_cfg.down         = cv_down.Float();
    g_cfg.crouchBack   = cv_crouchBack.Float();
    g_cfg.crouchAlpha  = cv_crouchAlpha.Float();
    g_cfg.heightSmooth = cv_heightSmooth.Float();
    g_cfg.hipBack      = cv_hipBack.Float();
    g_cfg.hipUp        = cv_hipUp.Float();
    g_cfg.hipDrop      = cv_hipDrop.Bool();
    g_cfg.pelvisTilt   = cv_pelvisTilt.Float();
    g_cfg.spineTilt    = cv_spineTilt.Float();
    g_cfg.bodyFollow   = cv_bodyFollow.Float();
    g_cfg.strict       = cv_strict.Bool();
    g_cfg.collapseDown = cv_collapseDown.Float();
    g_cfg.shadowMode   = cv_shadowMode.Int();
    g_cfg.shadowGun    = cv_shadowGun.Bool();
    g_cfg.spectate     = cv_spectate.Bool();
    g_cfg.debug3p      = cv_debug3p.Bool();
    g_bonesOn          = cv_diagBones.Bool();
    g_diagNoCollapse   = cv_diagNoCollapse.Bool();
    g_diagNoMove       = cv_diagNoMove.Bool();

    // Bone lists decide the bone plan, so a change means the plan is rebuilt on the next draw.
    std::string hide = cv_hideRoots.String(), collapse = cv_collapseTo.String(), shadow = cv_shadowHide.String();
    static std::string curHide, curCollapse, curShadow;
    static bool first = true;
    if (first || hide != curHide || collapse != curCollapse || shadow != curShadow) {
        std::lock_guard<std::mutex> planLock(g_planMutex);
        curHide = hide; curCollapse = collapse; curShadow = shadow; first = false;
        g_cfg.hideRoots = SplitList(hide);
        g_cfg.collapseTo = collapse;
        g_cfg.shadowHideRoots = SplitList(shadow);
        g_plan.hdr = nullptr; g_shadowPlan.hdr = nullptr; g_fullPlan.hdr = nullptr;
    }
}

// Console variable registration. It has to run on the game's main thread and only once the
// game has booted, so it is driven from FpLegsTick() (called every frame from the hooked
// SteamAPI_RunCallbacks, which is also ticking while the main menu is up). Registering from
// the startup thread raced with the engine's own convar registration.
std::atomic<bool>  g_convarsWanted{ false };
std::atomic<bool>  g_convarsDone{ false };
std::atomic<bool>  g_hooksReady{ false };
std::atomic<DWORD> g_hooksReadyAt{ 0 };
std::atomic<DWORD> g_nextConvarTry{ 0 };
std::atomic<int>   g_convarTries{ 0 };
constexpr DWORD kConvarSettleMs = 3000;  // give the menu a moment after the hooks went in
constexpr DWORD kConvarRetryMs  = 500;
constexpr int   kConvarMaxTries = 240;   // ~2 minutes, then give up

// The convars are created after the game has already run config.cfg, so FCVAR_ARCHIVE can't
// restore them. Changed values are kept in our own file instead.
constexpr const char* kSavedSettingsPath = "cs2go/gc/fplegs_settings.txt";
constexpr int kNumSettings = static_cast<int>(sizeof(g_vars) / sizeof(g_vars[0]));
std::string g_savedValues[kNumSettings]; // backs Var::savedValue
std::string g_savedText;                 // what the file currently holds

bool IsPersisted(const Var& v) { // diagnostics shouldn't stick between sessions
    return !std::strstr(v.name, "_diag") && !std::strstr(v.name, "_debug");
}

void LoadSettings() {
    std::ifstream file(kSavedSettingsPath);
    std::string line;
    while (std::getline(file, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t space = line.find(' ');
        if (space == std::string::npos) continue;
        std::string name = line.substr(0, space);
        for (int i = 0; i < kNumSettings; ++i) {
            if (name != g_vars[i]->name || !IsPersisted(*g_vars[i])) continue;
            g_savedValues[i] = line.substr(space + 1);
            g_vars[i]->savedValue = g_savedValues[i].c_str();
        }
    }
}

// Only values that differ from the default are written, so new defaults still reach
// every setting you never touched.
std::string SettingsText() {
    std::string text;
    for (const Var* v : g_vars)
        if (IsPersisted(*v) && std::strcmp(v->String(), v->defaultValue) != 0)
            text += std::string(v->name) + " " + v->String() + "\n";
    return text;
}

void SaveSettingsIfChanged() {
    static DWORD last = 0;
    DWORD now = GetTickCount();
    if (!g_convarsDone.load() || !g_vars[0]->object || now - last < 1000) return;
    last = now;
    std::string text = SettingsText();
    if (text == g_savedText) return;
    std::ofstream file(kSavedSettingsPath, std::ios::trunc);
    if (file << text) g_savedText = text;
}

void TryRegisterConvars() {
    if (g_convarsDone.load() || !g_convarsWanted.load() || !g_hooksReady.load()) return;

    DWORD now = GetTickCount();
    if (now - g_hooksReadyAt.load() < kConvarSettleMs) return;
    if (static_cast<int>(now - g_nextConvarTry.load()) < 0) return;

    constexpr int kNumVars = static_cast<int>(sizeof(g_vars) / sizeof(g_vars[0]));
    switch (FpCvar::Register(g_vars, kNumVars)) {
    case FpCvar::Result::Ok:
        g_convarsDone = true;
        Log("[fplegs] registered %d console variables, see cl_fp_legs_enable and friends.\n", kNumVars);
        SyncConfig(true);
        break;
    case FpCvar::Result::NotReady:
        g_nextConvarTry = now + kConvarRetryMs;
        if (++g_convarTries >= kConvarMaxTries) {
            g_convarsDone = true;
            Log("[fplegs] the client's convars never showed up, running on the defaults from config.txt.\n");
        }
        break;
    default:
        g_convarsDone = true;
        Log("[fplegs] console variables unavailable, running on the defaults from config.txt.\n");
        break;
    }
}

// ---------------------------------------------------------------------------
// Spectating support: find m_iObserverMode / m_hObserverTarget in the client's RecvTables
// ---------------------------------------------------------------------------
// Memory reads that survive a bad pointer (no C++ objects in the __try functions).
uint32_t SafeU32(uint32_t addr) {
    __try { return *reinterpret_cast<const uint32_t*>(static_cast<uintptr_t>(addr)); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
bool SafeCStr(uint32_t addr, char* buf, size_t cap) {
    __try {
        const char* p = reinterpret_cast<const char*>(static_cast<uintptr_t>(addr));
        size_t i = 0;
        for (; i + 1 < cap && p[i]; ++i) buf[i] = p[i];
        buf[i] = 0;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { buf[0] = 0; return false; }
}
uint32_t SafeGetAllClasses(void* vclient) {
    __try {
        auto vt = *reinterpret_cast<uintptr_t**>(vclient);
        return reinterpret_cast<uint32_t(__thiscall*)(void*)>(vt[8])(vclient); // IBaseClientDLL::GetAllClasses
    } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
}
struct SafeReader {
    uint32_t U32(uint32_t addr) const { return addr ? SafeU32(addr) : 0; }
    std::string Str(uint32_t addr) const {
        char buf[96];
        if (!addr || !SafeCStr(addr, buf, sizeof(buf))) return std::string();
        return buf;
    }
};

std::atomic<bool>  g_spectateResolved{ false }; // finished (successfully or not), stop trying
std::atomic<int>   g_spectateTries{ 0 };
std::atomic<DWORD> g_nextSpectateTry{ 0 };

void TryResolveSpectateOffsets() {
    if (g_spectateResolved.load() || !g_hooksReady.load()) return;
    DWORD now = GetTickCount();
    if (now - g_hooksReadyAt.load() < kConvarSettleMs) return;
    if (static_cast<int>(now - g_nextSpectateTry.load()) < 0) return;
    g_nextSpectateTry = now + kConvarRetryMs;

    auto giveUp = [](const char* why) {
        g_spectateResolved = true;
        Log("[fplegs] spectating support unavailable (%s), legs are only shown for yourself.\n", why);
    };

    using CreateInterface_t = void*(*)(const char*, int*);
    auto createInterface = reinterpret_cast<CreateInterface_t>(GetProcAddress(reinterpret_cast<HMODULE>(g_client), "CreateInterface"));
    void* vclient = createInterface ? createInterface("VClient018", nullptr) : nullptr;
    if (!vclient) { giveUp("client interface not found"); return; }

    SafeReader rd;
    uint32_t table = FpNetvar::FindClassTable(rd, SafeGetAllClasses(vclient), "CCSPlayer");
    if (!table) {
        // class list not up yet, try again in a moment
        if (++g_spectateTries >= 20) giveUp("CCSPlayer class not found");
        return;
    }

    uint32_t lifeState = 0, activeWeapon = 0, obsMode = 0, obsTarget = 0;
    bool ok = FpNetvar::FindProp(rd, table, "m_lifeState", 0, 0, lifeState) &&
              FpNetvar::FindProp(rd, table, "m_hActiveWeapon", 0, 0, activeWeapon) &&
              FpNetvar::FindProp(rd, table, "m_iObserverMode", 0, 0, obsMode) &&
              FpNetvar::FindProp(rd, table, "m_hObserverTarget", 0, 0, obsTarget);
    uint32_t ladderNormal = 0; // optional: without it, ladder legs face where you look
    if (FpNetvar::FindProp(rd, table, "m_vecLadderNormal", 0, 0, ladderNormal)) g_offLadderNormal = ladderNormal;
    uint32_t found = 0; // optional: the plant and defuse animations
    if (FpNetvar::FindProp(rd, table, "m_bIsDefusing", 0, 0, found)) g_offDefusing = found;
    if (FpNetvar::FindProp(rd, table, "m_bIsWalking", 0, 0, found)) g_offIsWalking = found;
    if (FpNetvar::FindProp(rd, table, "m_iProgressBarDuration", 0, 0, found)) g_offProgressBar = found;
    if (FpNetvar::FindProp(rd, table, "m_bIsGrabbingHostage", 0, 0, found)) g_offGrabbing = found;
    uint32_t c4Table = FpNetvar::FindClassTable(rd, SafeGetAllClasses(vclient), "CC4");
    if (c4Table && FpNetvar::FindProp(rd, c4Table, "m_bStartedArming", 0, 0, found)) g_offStartedArming = found;
    if (!ok) { giveUp("netvars not found"); return; }

    // The offsets this build already uses must come out of the same lookup, otherwise the
    // table layout isn't what we assumed and the observer offsets can't be trusted.
    if (lifeState != kOff_LifeState || activeWeapon != kOff_ActiveWeaponHandle) {
        Log("[fplegs] netvar self-check failed: m_lifeState=0x%X (expected 0x%X), m_hActiveWeapon=0x%X (expected 0x%X)\n",
            lifeState, static_cast<uint32_t>(kOff_LifeState), activeWeapon, static_cast<uint32_t>(kOff_ActiveWeaponHandle));
        giveUp("netvar self-check failed");
        return;
    }
    if (obsMode < 0x100 || obsMode > 0x8000 || obsTarget < 0x100 || obsTarget > 0x8000 || obsMode == obsTarget) {
        Log("[fplegs] implausible observer offsets: mode=0x%X target=0x%X\n", obsMode, obsTarget);
        giveUp("implausible observer offsets");
        return;
    }

    g_offObserverMode = obsMode;
    g_offObserverTarget = obsTarget;
    g_spectateResolved = true;
    Log("[fplegs] spectating support ready (m_iObserverMode=0x%X, m_hObserverTarget=0x%X, verified against known netvars).\n", obsMode, obsTarget);
}

// ---------------------------------------------------------------------------
// Hooks
// ---------------------------------------------------------------------------
// Return address (RVA) of the weapon code that asks "is my owner drawn?" to pick the
// world-model vs viewmodel muzzle. It gets the game's original answer so tracers and
// muzzle flashes keep coming from the viewmodel.
constexpr uintptr_t kRva_Caller_WeaponOwnerCheck = 0x1A7F5F;
constexpr uintptr_t kRva_Caller_GloveOwnerCheckA = 0x723483; // C_EconWearable::ShouldDraw
constexpr uintptr_t kRva_Caller_GloveOwnerCheckB = 0x7234C7;
constexpr uint32_t  kStudio_ShadowDepth = 0x40000000;

bool __fastcall hk_ShouldDraw(void* rend, void* /*edx*/) {
    bool result = o_ShouldDraw(rend);
    ++c_sdAll;

    SyncConfig(); // rate limited; done for every caller so cl_fp_legs_spectate is noticed while someone else is in view
    char* ent = EntFromRend(rend);
    if (ent != ViewPlayer()) return result;
    ++c_sdLocal;
    if (result) ++c_sdOrigTrue;
    if (!g_mainThread && reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_client == kRva_Caller_UpdateVisibility)
        g_mainThread = GetCurrentThreadId();
    uintptr_t ret = reinterpret_cast<uintptr_t>(_ReturnAddress());
    NoteCaller(ret);

    // The game already wants to draw us (third person, death cam...) -> leave it alone.
    bool active = g_enabled && IsAlive(ent) && (!result || g_cfg.debug3p);
    g_fpActive = active;
    if (!active || result) return result;
    // Attached items that ask "is my owner drawn?" get the game's normal answer, so they
    // stay hidden in first person: the world-model gun, and cosmetic gloves
    // (C_EconWearable::ShouldDraw asks in two places).
    switch (ret - g_client) {
    case kRva_Caller_WeaponOwnerCheck:
    case kRva_Caller_GloveOwnerCheckA:
    case kRva_Caller_GloveOwnerCheckB:
        return result;
    }
    // Strict: only the visibility update (which puts us in the draw list) and code
    // running inside our own draw get "yes". Everything else, like the code that picks
    // first- vs third-person muzzle flash, keeps the game's first-person answer.
    if (g_cfg.strict && ret - g_client != kRva_Caller_UpdateVisibility && !t_localDrawFlags)
        return result;
    ++c_sdForced;
    return true;
}

// Bone plan for the local player's current model; returns bone count or 0.
int EnsurePlan(char* ent) {
    char* hdr = *reinterpret_cast<char**>(ent + kOff_StudioHdr);
    if (!hdr) return 0;
    const char* sh = *reinterpret_cast<char**>(hdr); // CStudioHdr::m_pStudioHdr
    if (!sh) return 0;
    std::lock_guard<std::mutex> lock(g_planMutex);
    if (g_plan.hdr != sh) {
        if (!BuildPlan(sh, g_plan, g_cfg.hideRoots, g_cfg.collapseTo)) { g_plan.hdr = sh; g_plan.numBones = 0; }
        if (!BuildPlan(sh, g_shadowPlan, g_cfg.shadowHideRoots, std::string())) { g_shadowPlan.hdr = sh; g_shadowPlan.numBones = 0; }
        BuildPlan(sh, g_fullPlan, std::vector<std::string>(), std::string()); // no roots: hides nothing
        d_rigOk = BuildRig(sh);
        int h = 0; for (bool b : g_plan.hidden) h += b;
        d_numBones = g_plan.numBones; d_anchor = g_plan.anchor; d_hidden = h;
    }
    return g_plan.numBones;
}

// Push the body back along body yaw and squash the hidden chains onto the anchor.
float g_drawZFix = 0.0f; // vertical correction for this draw (jitter smoothing)
float g_drawDuck = 0.0f; // crouch amount for this draw
float g_drawOrg[3] = {};  // render origin (feet) for this draw
float g_followYaw = 0.0f; // degrees the legs-view body is turned to face the camera
float g_hipBlend = 1.0f; // HipBack/HipUp strength: fades to 0 while you're in the air

// ---- HipBack: move the hips back but keep the feet planted (two-bone leg IK) ----
// Tags per bone: which leg segment it moves with. Built per model from bone names.
enum { kTagBody = 0, kTagThigh = 1, kTagCalf = 2, kTagFoot = 3 };
struct LegRig {
    const char* hdr = nullptr;
    int thigh[2] = { -1, -1 }, calf[2] = { -1, -1 }, foot[2] = { -1, -1 };
    int pelvis = -1, spine0 = -1;
    std::vector<uint8_t> inSpine;   // spine_0 and everything attached above it
    std::vector<uint8_t> tag, side;
    std::vector<int> parent;
    int drive[Cs2Anim::kNumDriven];
    std::vector<int> upper; // kUpperNames index per bone, or -1
    bool ok = false;
} g_rig;

Cs2Anim::State g_animState;
Cs2Anim::Pose  g_animPose;
bool           g_animReady = false;
float          g_turnLag = 0.0f; // degrees the view is ahead of the legs
bool           g_onLadder = false;
float          g_mjOffset[2] = {};   // easter egg: from the player to the planted feet
float          g_ladderYaw = 0.0f;   // facing the ladder
constexpr uintptr_t kOff_MoveType = 0x25C; // m_MoveType; 9 = MOVETYPE_LADDER

bool BuildRig(const char* sh) {
    int num = *reinterpret_cast<const int*>(sh + kHdr_NumBones);
    int idx = *reinterpret_cast<const int*>(sh + kHdr_BoneIndex);
    g_rig = LegRig{};
    g_rig.hdr = sh;
    if (num <= 0 || num > kMaxBones || idx <= 0) return false;
    g_rig.tag.assign(num, kTagBody); g_rig.side.assign(num, 0); g_rig.inSpine.assign(num, 0);
    g_rig.parent.assign(num, -1);
    g_rig.upper.assign(num, -1);
    for (int &d : g_rig.drive) d = -1;
    static const char* names[3][2] = { { "leg_upper_L", "leg_upper_R" }, { "leg_lower_L", "leg_lower_R" }, { "ankle_L", "ankle_R" } };
    for (int i = 0; i < num; ++i) {
        const char* bone = sh + idx + i * kBone_Stride;
        const char* name = bone + *reinterpret_cast<const int*>(bone + kBone_NameIndex);
        int parent = *reinterpret_cast<const int*>(bone + kBone_Parent);
        g_rig.parent[i] = parent;
        for (int d = 0; d < Cs2Anim::kNumDriven; ++d)
            if (_stricmp(name, Cs2Anim::kBoneNames[d]) == 0) g_rig.drive[d] = i;
        for (int u = 0; u < Cs2Anim::kNumUpper; ++u)
            if (_stricmp(name, Cs2Anim::kUpperNames[u]) == 0) g_rig.upper[i] = u;
        if (parent >= 0 && parent < i) { g_rig.tag[i] = g_rig.tag[parent]; g_rig.side[i] = g_rig.side[parent]; }
        if (_stricmp(name, "pelvis") == 0) g_rig.pelvis = i;
        if (parent >= 0 && parent < i) g_rig.inSpine[i] = g_rig.inSpine[parent];
        if (_stricmp(name, "spine_0") == 0) { g_rig.spine0 = i; g_rig.inSpine[i] = 1; }
        for (int seg = 0; seg < 3; ++seg)
            for (int sd = 0; sd < 2; ++sd)
                if (_stricmp(name, names[seg][sd]) == 0) {
                    g_rig.tag[i] = static_cast<uint8_t>(kTagThigh + seg); g_rig.side[i] = static_cast<uint8_t>(sd);
                    (seg == 0 ? g_rig.thigh : seg == 1 ? g_rig.calf : g_rig.foot)[sd] = i;
                }
    }
    g_rig.ok = true;
    for (int sd = 0; sd < 2; ++sd)
        if (g_rig.thigh[sd] < 0 || g_rig.calf[sd] < 0 || g_rig.foot[sd] < 0) g_rig.ok = false;
    return g_rig.ok;
}

struct V3 { float x, y, z; };
static V3 Sub(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
static V3 Add(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
static V3 Mul(V3 a, float k) { return { a.x * k, a.y * k, a.z * k }; }
static float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
static float Len(V3 a) { return std::sqrt(Dot(a, a)); }
static V3 Norm(V3 a) { float l = Len(a); return l > 1e-6f ? Mul(a, 1.0f / l) : V3{ 0, 0, 1 }; }
static V3 Pos(const Mat34& m) { return { m.m[0][3], m.m[1][3], m.m[2][3] }; }

// Smallest rotation turning unit vector a into unit vector b.
static void RotBetween(V3 a, V3 b, float R[3][3]) {
    V3 v = Cross(a, b); float c = Dot(a, b);
    float k = c > -0.9999f ? 1.0f / (1.0f + c) : 0.0f;
    float vx[3][3] = { { 0, -v.z, v.y }, { v.z, 0, -v.x }, { -v.y, v.x, 0 } };
    for (int i = 0; i < 3; ++i)
        for (int j = 0; j < 3; ++j) {
            float vv = 0; for (int t = 0; t < 3; ++t) vv += vx[i][t] * vx[t][j];
            R[i][j] = (i == j ? 1.0f : 0.0f) + vx[i][j] + vv * k;
        }
}
// m = R * (m - pivotOld) + pivotNew, for rotation and translation.
static void RotateBone(Mat34& m, const float R[3][3], V3 pivotOld, V3 pivotNew) {
    Mat34 s = m;
    float t[3] = { s.m[0][3] - pivotOld.x, s.m[1][3] - pivotOld.y, s.m[2][3] - pivotOld.z };
    float pn[3] = { pivotNew.x, pivotNew.y, pivotNew.z };
    for (int a = 0; a < 3; ++a) {
        for (int b = 0; b < 3; ++b) m.m[a][b] = R[a][0] * s.m[0][b] + R[a][1] * s.m[1][b] + R[a][2] * s.m[2][b];
        m.m[a][3] = pn[a] + R[a][0] * t[0] + R[a][1] * t[1] + R[a][2] * t[2];
    }
}

// How far forward of the idle pose the current animation carries the hips. Walking, running and
// especially crouch-walking bring the open waist into view unless this is taken back out.
float MovingHipOffset() {
    if (!g_cfg.cs2Anims || !g_animReady) return 0.0f;
    float stand = Cs2Anim::kFrames[Cs2Anim::kClips[Cs2Anim::kIdle].first][0];
    float crouch = Cs2Anim::kFrames[Cs2Anim::kClips[Cs2Anim::kCrouchIdle].first][0];
    float idle = stand + (crouch - stand) * g_drawDuck;
    float speed = std::sqrt(g_animState.forward * g_animState.forward + g_animState.left * g_animState.left);
    float moving = Cs2Anim::Saturate((speed - 5.0f) / 60.0f);
    return (std::max(0.0f, g_animPose.v[0] - idle) + g_cfg.moveBack * moving) * g_animState.weight;
}

void ApplyHipBack(Mat34* m, int n, float yawDeg, float ladderBack = -1.0f) {
    if (!g_rig.ok || static_cast<int>(g_rig.tag.size()) < n) return;
    float yaw = yawDeg * 3.14159265f / 180.0f;
    bool ladder = ladderBack >= 0.0f;
    float w = ladder ? 1.0f : g_hipBlend * (1.0f - g_animState.actionBlend); // 0 in the air or planting
    if (w <= 0.001f) return;
    V3 fwd = { std::cos(yaw), std::sin(yaw), 0.0f };
    float hipBack = g_cfg.hipBack + (g_cfg.crouchHipBack - g_cfg.hipBack) * g_drawDuck;
    hipBack += MovingHipOffset() * g_drawDuck; // crouched: move only the hips, so the feet stay in view
    if (ladder) hipBack = ladderBack;
    V3 d = { -fwd.x * hipBack * w, -fwd.y * hipBack * w, 0.0f };
    static Mat34 orig[kMaxBones];
    std::memcpy(orig, m, sizeof(Mat34) * n);
    // Standing legs are almost straight, so moving the hips back alone would pull the
    // feet off their spot. Lower the hips just enough that each foot stays as far from
    // its hip as before (the knees bend a little instead).
    float drop = 0.0f;
    for (int sd = 0; g_cfg.hipDrop && !ladder && sd < 2; ++sd) {
        int ti = g_rig.thigh[sd], fi = g_rig.foot[sd];
        if (ti >= n || fi >= n) continue;
        V3 hip = Pos(orig[ti]), foot = Pos(orig[fi]);
        float dist0 = Len(Sub(foot, hip));
        V3 p = Sub(foot, Add(hip, d));
        float horiz2 = p.x * p.x + p.y * p.y;
        if (horiz2 < dist0 * dist0) drop = std::max(drop, -std::sqrt(dist0 * dist0 - horiz2) - p.z);
    }
    d.z = (g_cfg.hipUp * (1.0f - g_drawDuck) - std::min(drop, 12.0f) * (1.0f + (g_cfg.crouchHipDrop - 1.0f) * g_drawDuck)) * w;
    if (ladder) d.z = g_cfg.ladderUp - g_cfg.ladderCrouch * g_drawDuck; // crouched: knees bend, feet stay on the rungs
    // Body (and hips) move back.
    for (int i = 0; i < n; ++i)
        if (g_rig.tag[i] == kTagBody) { m[i].m[0][3] += d.x; m[i].m[1][3] += d.y; m[i].m[2][3] += d.z; }
    for (int sd = 0; sd < 2; ++sd) {
        int ti = g_rig.thigh[sd], ci = g_rig.calf[sd], fi = g_rig.foot[sd];
        if (ti >= n || ci >= n || fi >= n) continue;
        V3 H = Pos(orig[ti]), K = Pos(orig[ci]), A = Pos(orig[fi]);
        V3 H2 = Add(H, d);
        float L1 = Len(Sub(K, H)), L2 = Len(Sub(A, K));
        V3 toA = Sub(A, H2); float dist = Len(toA);
        V3 u = Norm(toA);
        float maxd = (L1 + L2) * 0.999f;
        V3 A2 = A;
        // Hips raised further than the leg is long: stretch the thigh and calf (up to 25%)
        // so the foot stays on the ground.
        if (dist > maxd && (g_cfg.hipUp > 0.0f || ladder)) {
            float stretch = std::min(dist / maxd, 1.25f);
            L1 *= stretch; L2 *= stretch; maxd *= stretch;
        }
        if (dist > maxd) { dist = maxd; A2 = Add(H2, Mul(u, dist)); } // can't reach: foot follows a bit
        float a = (L1 * L1 - L2 * L2 + dist * dist) / (2.0f * dist);
        float h = std::sqrt(std::max(L1 * L1 - a * a, 0.0f));
        // Knee direction: where the knee pointed relative to the original hip-foot line
        // (forward), re-squared against the new line, so it keeps bending the same way.
        // Use the animation's knee direction only while it clearly points forward;
        // otherwise (nearly straight leg, where it flips from frame to frame) always
        // bend forward. That flip is what made the legs kick around.
        V3 u0 = Norm(Sub(A, H));
        V3 bend = Sub(K, H);
        bend = Sub(bend, Mul(u0, Dot(bend, u0)));
        if (Len(bend) < 1.0f || Dot(bend, fwd) <= 0.0f) bend = fwd;
        bend = Sub(bend, Mul(u, Dot(bend, u)));
        if (Len(bend) < 1e-3f) bend = Cross(u, Cross(fwd, u));
        bend = Norm(bend);
        V3 K2 = Add(H2, Add(Mul(u, a), Mul(bend, h)));
        float R1[3][3], R2[3][3];
        RotBetween(Norm(Sub(K, H)), Norm(Sub(K2, H2)), R1);
        RotBetween(Norm(Sub(A, K)), Norm(Sub(A2, K2)), R2);
        V3 footMove = Sub(A2, A);
        for (int i = 0; i < n; ++i) {
            if (g_rig.side[i] != sd) continue;
            switch (g_rig.tag[i]) {
            case kTagThigh: m[i] = orig[i]; RotateBone(m[i], R1, H, H2); break;
            case kTagCalf:  m[i] = orig[i]; RotateBone(m[i], R2, K, K2); break;
            case kTagFoot:  m[i] = orig[i];                              // planted, not tilted
                            m[i].m[0][3] += footMove.x; m[i].m[1][3] += footMove.y; m[i].m[2][3] += footMove.z; break;
            }
        }
    }
}
// The visible feet of the last main-view draw, relative to the player's origin.
Mat34 g_visFoot[2];
bool  g_visFootValid = false;

void SaveVisibleFeet(const Mat34* m, int n) {
    g_visFootValid = false;
    if (!g_rig.ok || g_rig.foot[0] >= n || g_rig.foot[1] >= n) return;
    for (int sd = 0; sd < 2; ++sd) {
        g_visFoot[sd] = m[g_rig.foot[sd]];
        for (int r = 0; r < 3; ++r) g_visFoot[sd].m[r][3] -= g_drawOrg[r];
    }
    g_visFootValid = true;
}

// Leave the hips where they are and bend the legs so both feet land on 'feet'
// (matrices relative to the player's origin).
void SolveFeet(Mat34* m, int n, const Mat34* feet) {
    if (!g_rig.ok || static_cast<int>(g_rig.tag.size()) < n) return;
    static Mat34 orig[kMaxBones];
    std::memcpy(orig, m, sizeof(Mat34) * n);
    for (int sd = 0; sd < 2; ++sd) {
        int ti = g_rig.thigh[sd], ci = g_rig.calf[sd], fi = g_rig.foot[sd];
        if (ti >= n || ci >= n || fi >= n) continue;
        Mat34 target = feet[sd];
        for (int r = 0; r < 3; ++r) target.m[r][3] += g_drawOrg[r];
        V3 H = Pos(orig[ti]), K = Pos(orig[ci]), A = Pos(orig[fi]), T = Pos(target);
        float L1 = Len(Sub(K, H)), L2 = Len(Sub(A, K));
        float dist = Len(Sub(T, H));
        V3 u = Norm(Sub(T, H));
        float stretch = std::max(1.0f, std::min(dist / ((L1 + L2) * 0.999f), 1.25f));
        L1 *= stretch; L2 *= stretch;
        dist = std::max(1.0f, std::min(dist, (L1 + L2) * 0.999f));
        V3 A2 = Add(H, Mul(u, dist));
        float a = (L1 * L1 - L2 * L2 + dist * dist) / (2.0f * dist);
        float h = std::sqrt(std::max(L1 * L1 - a * a, 0.0f));
        V3 bend = Sub(K, H); // keep the knee on the side the animation has it
        bend = Sub(bend, Mul(u, Dot(bend, u)));
        if (Len(bend) < 1e-3f) bend = Cross(u, Cross(V3{ 1, 0, 0 }, u));
        V3 K2 = Add(H, Add(Mul(u, a), Mul(Norm(bend), h)));
        float R1[3][3], R2[3][3];
        RotBetween(Norm(Sub(K, H)), Norm(Sub(K2, H)), R1);
        RotBetween(Norm(Sub(A, K)), Norm(Sub(A2, K2)), R2);
        for (int i = 0; i < n; ++i) {
            if (g_rig.side[i] != sd) continue;
            if (g_rig.tag[i] == kTagThigh) { m[i] = orig[i]; RotateBone(m[i], R1, H, H); }
            else if (g_rig.tag[i] == kTagCalf) { m[i] = orig[i]; RotateBone(m[i], R2, K, K2); }
            else if (g_rig.tag[i] == kTagFoot) { // foot and toes take the visible foot's pose
                Mat34 d = Cs2Anim::Delta(target, orig[fi]);
                m[i] = Cs2Anim::Concat(d, orig[i]);
                m[i].m[0][3] += A2.x - T.x; m[i].m[1][3] += A2.y - T.y; m[i].m[2][3] += A2.z - T.z;
            }
        }
    }
}

// Shadow: keep its hips and torso, but put its feet where the visible ones are (they carry
// the camera offsets and the trailing turn).
void MatchShadowFeet(Mat34* m, int n) {
    if (g_visFootValid) SolveFeet(m, n, g_visFoot);
}

// Easter egg: the feet stay where the key was pressed and the body tips stiffly from the
// ankles after the player, like CS2's leaning bug.
void ApplySmoothCriminal(Mat34* m, int n) {
    float d = std::sqrt(g_mjOffset[0] * g_mjOffset[0] + g_mjOffset[1] * g_mjOffset[1]);
    if (d < 0.5f || !g_rig.ok || static_cast<int>(g_rig.tag.size()) < n
        || g_rig.foot[0] >= n || g_rig.foot[1] >= n) return;
    Mat34 feet[2];
    for (int i = 0; i < n; ++i) { // move everything back to the planted spot
        m[i].m[0][3] += g_mjOffset[0];
        m[i].m[1][3] += g_mjOffset[1];
    }
    for (int sd = 0; sd < 2; ++sd) {
        feet[sd] = m[g_rig.foot[sd]];
        for (int r = 0; r < 3; ++r) feet[sd].m[r][3] -= g_drawOrg[r];
    }
    V3 pivot = Mul(Add(Pos(m[g_rig.foot[0]]), Pos(m[g_rig.foot[1]])), 0.5f);
    // far enough to keep the head over the player, up to the angle limit
    float t = std::min(std::asin(std::min(d / 64.0f, 0.99f)), g_cfg.mjAngle * 3.14159265f / 180.0f);
    float x = g_mjOffset[1] / d, y = -g_mjOffset[0] / d; // axis: across the direction of travel
    float c = std::cos(t), sn = std::sin(t), k = 1.0f - c;
    float R[3][3] = { { c + x * x * k, x * y * k, y * sn }, { x * y * k, c + y * y * k, -x * sn }, { -y * sn, x * sn, c } };
    for (int i = 0; i < n; ++i)
        if (g_rig.tag[i] != kTagFoot) RotateBone(m[i], R, pivot, pivot);
    SolveFeet(m, n, feet);
}

// shift: 0 = none, 1 = legs (back + down + jitter fix), 2 = shadow (back only)
enum { kShiftNone = 0, kShiftLegs = 1, kShiftShadow = 2, kShiftAnim = 3 }; // Anim: CS2 pose only, for the shadow
float g_viewFollowYaw = 0.0f; // g_followYaw of the last main-view draw, reused by the shadow
// Is the player arming the C4? A normal plant sets no progress bar, only this weapon flag.
// The class is checked first: on any other weapon the offset means something else.
bool IsArmingC4(char* ent) {
    if (!g_offStartedArming) return false;
    char* weapon = EntFromHandle(*reinterpret_cast<uint32_t*>(ent + kOff_ActiveWeaponHandle));
    if (!weapon) return false;
    void* net = weapon + 8; // IClientNetworkable, slot 2 = GetClientClass
    auto getClass = reinterpret_cast<char*(__thiscall*)(void*)>((*reinterpret_cast<uintptr_t**>(net))[2]);
    char* cc = getClass(net);
    if (!cc) return false;
    const char* name = *reinterpret_cast<const char**>(cc + 8); // ClientClass::m_pNetworkName
    return name && std::strcmp(name, "CC4") == 0 && *reinterpret_cast<uint8_t*>(weapon + g_offStartedArming) != 0;
}

// Advance the CS2 animation from how the player moved since the last frame. Velocity comes
// from the (interpolated) render origin, so it also works for spectated players.
void UpdateCs2Anim(char* ent, float yawDeg, float duck) {
    static LARGE_INTEGER freq{}, last{};
    static float lastOrg[3] = {};
    static char* lastEnt = nullptr;
    if (!g_cfg.cs2Anims) { g_animReady = false; g_animState.init = false; g_turnLag = 0.0f; g_onLadder = false; return; }
    static float legYaw = 0.0f;  // world yaw the legs face
    static bool stepping = false;
    if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    float dt = last.QuadPart ? float(now.QuadPart - last.QuadPart) / float(freq.QuadPart) : 1.0f;
    if (dt <= 0.0005f && ent == lastEnt) return; // extra render pass in the same frame

    float v[3] = {};
    for (int i = 0; i < 3; ++i) v[i] = (g_drawOrg[i] - lastOrg[i]) / dt;
    // new player, long pause or teleport: start over
    if (ent != lastEnt || dt > 0.5f || v[0] * v[0] + v[1] * v[1] > 1500.0f * 1500.0f) {
        g_animState.init = false;
        v[0] = v[1] = v[2] = 0.0f;
    }
    last = now; lastEnt = ent;
    std::memcpy(lastOrg, g_drawOrg, sizeof(lastOrg));

    float yaw = yawDeg * 3.14159265f / 180.0f, c = std::cos(yaw), s = std::sin(yaw);
    Cs2Anim::Input in;
    in.forward = v[0] * c + v[1] * s;
    in.left = -v[0] * s + v[1] * c;
    in.up = v[2];
    in.duck = duck;
    if (g_offIsWalking) in.walking = *reinterpret_cast<uint8_t*>(ent + g_offIsWalking) != 0;
    in.parachute = g_cfg.parachute && *reinterpret_cast<uint8_t*>(ent + kOff_MoveType) == 2; // MOVETYPE_WALK
    in.onGround = (*reinterpret_cast<uint32_t*>(ent + kOff_Flags) & 1) != 0; // FL_ONGROUND
    in.dt = dt;
    // the progress bar runs while planting, defusing or picking up a hostage
    if (g_offDefusing && *reinterpret_cast<uint8_t*>(ent + g_offDefusing) != 0)
        in.action = 2;
    else if (in.onGround && IsArmingC4(ent))
        in.action = 1;
    else if (g_offProgressBar && in.onGround && *reinterpret_cast<int*>(ent + g_offProgressBar) > 0
        && !(g_offGrabbing && *reinterpret_cast<uint8_t*>(ent + g_offGrabbing) != 0))
        in.action = 1;
    g_onLadder = !in.onGround && *reinterpret_cast<uint8_t*>(ent + kOff_MoveType) == 9;
    // noclip can keep FL_ONGROUND set; flying always uses the airborne pose
    if (*reinterpret_cast<uint8_t*>(ent + kOff_MoveType) == 8) in.onGround = false;
    in.ladder = g_onLadder;
    g_ladderYaw = yawDeg;
    if (g_onLadder && g_offLadderNormal) { // the normal points from the ladder towards you
        const float* normal = reinterpret_cast<const float*>(ent + g_offLadderNormal);
        if (normal[0] * normal[0] + normal[1] * normal[1] > 0.25f)
            g_ladderYaw = std::atan2(-normal[1], -normal[0]) * 180.0f / 3.14159265f;
    }
    in.ladderAngle = std::remainder(g_ladderYaw - yawDeg, 360.0f) * 3.14159265f / 180.0f;
    in.ladderStride = g_cfg.ladderStride;
    // Legs trail the view like CS2's: standing, they stay put for small turns and step round
    // for large ones; moving or in the air they catch up straight away.
    float lag = std::remainder(yawDeg - legYaw, 360.0f);
    if (!g_animState.init || g_cfg.turnLimit <= 0.0f) { lag = 0.0f; stepping = false; }
    // planting/defusing counts as busy too: the legs follow the view, so the waist stays hidden
    bool busy = in.action != 0 || !in.onGround || in.forward * in.forward + in.left * in.left > 20.0f * 20.0f;
    if (std::fabs(lag) > g_cfg.turnStart) stepping = true;
    in.turn = 0.0f;
    float frame = std::min(dt, 0.1f);
    if (busy) {
        lag *= std::exp(-frame / 0.08f);
        stepping = false;
    } else if (stepping && frame > 0.0f) {
        float step = std::max(-g_cfg.turnSpeed * frame, std::min(g_cfg.turnSpeed * frame, lag));
        lag -= step;
        in.turn = step / frame;
        if (std::fabs(lag) < 0.5f) stepping = false;
    }
    lag = std::max(-g_cfg.turnLimit, std::min(g_cfg.turnLimit, lag));
    legYaw = yawDeg - lag;
    g_turnLag = lag;

    // Easter egg: while the key is held the feet stay put, until you get too far from them.
    static float anchor[2] = {};
    static bool planted = false, spent = false;
    DWORD foreground = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &foreground);
    bool held = g_cfg.mj && g_cfg.mjKey > 0 && foreground == GetCurrentProcessId()
        && (GetAsyncKeyState(g_cfg.mjKey) & 0x8000) != 0;
    if (!held) { planted = false; spent = false; }
    else if (!planted && !spent && in.onGround) {
        planted = true; anchor[0] = g_drawOrg[0]; anchor[1] = g_drawOrg[1];
    }
    if (planted) {
        float dx = anchor[0] - g_drawOrg[0], dy = anchor[1] - g_drawOrg[1];
        if (!in.onGround || dx * dx + dy * dy > g_cfg.mjDistance * g_cfg.mjDistance) {
            planted = false; spent = true; // let go; release the key to use it again
        } else {
            g_mjOffset[0] = dx; g_mjOffset[1] = dy;
            in.forward = in.left = 0.0f; // planted feet don't walk
        }
    }
    if (!planted) { // ease back upright
        float keep = std::exp(-frame / 0.1f);
        g_mjOffset[0] *= keep; g_mjOffset[1] *= keep;
    }
    if (!g_animState.init) g_mjOffset[0] = g_mjOffset[1] = 0.0f;

    g_animPose = Cs2Anim::Update(g_animState, in);

    g_animReady = true;
}

// ---------------------------------------------------------------------------
// Wall probes (engine trace). Main thread only.
// ---------------------------------------------------------------------------
WallClip::Plane g_wallPlanes[WallClip::kMaxPlanes];
int             g_wallCount = 0;

// Layouts of the engine's Ray_t and trace filter.
struct alignas(16) TraceRay_t {
    float       start[4], delta[4], startOffset[4], extents[4];
    const void* worldAxis;
    bool        isRay, isSwept;
};
// Players are not walls (that includes you).
class NoPlayersFilter {
public:
    virtual bool ShouldHitEntity(void* ent, int) {
        for (int i = 1; i <= 64; ++i) // entity 0 is the world
            if (*reinterpret_cast<void**>(g_client + kRva_EntityTable + i * 16) == ent) return false;
        return true;
    }
    virtual int GetTraceType() const { return 0; } // TRACE_EVERYTHING
};

// EngineTraceClient004, TraceRay is slot 5. No C++ objects in here (__try).
bool SafeTrace(void* trace, const TraceRay_t* ray, unsigned mask, NoPlayersFilter* filter, uint8_t* result) {
    __try {
        using Fn = void(__thiscall*)(void*, const TraceRay_t*, unsigned, NoPlayersFilter*, void*);
        reinterpret_cast<Fn>((*reinterpret_cast<void***>(trace))[5])(trace, ray, mask, filter, result);
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

void* EngineTrace() {
    static void* s_trace = nullptr;
    static bool  s_tried = false;
    if (!s_tried) {
        s_tried = true;
        using CreateInterface_t = void*(*)(const char*, int*);
        HMODULE engine = GetModuleHandleA("engine.dll");
        auto create = engine ? reinterpret_cast<CreateInterface_t>(GetProcAddress(engine, "CreateInterface")) : nullptr;
        s_trace = create ? create("EngineTraceClient004", nullptr) : nullptr;
        if (!s_trace) Log("[fplegs] engine trace not found, wall clipping is off.\n");
    }
    return s_trace;
}

// Find the walls in front of the player. yawDeg is the way the legs face.
void UpdateWalls(char* ent, float yawDeg) {
    g_wallCount = 0;
    uint8_t moveType = *reinterpret_cast<uint8_t*>(ent + kOff_MoveType);
    if (!g_cfg.wallClip || moveType == 8 || g_onLadder) return; // noclip, ladder
    void* trace = EngineTrace();
    if (!trace) return;

    constexpr unsigned kMaskSolidBrushOnly = 0x400B; // world, doors, glass, grates; no players
    constexpr float    kProbeHeight = 20.0f;         // above the 18 unit step height, so stairs don't count
    static const float kAngles[WallClip::kMaxPlanes] = { 0.0f, -50.0f, 50.0f };
    static NoPlayersFilter filter;

    for (int i = 0; i < WallClip::kMaxPlanes; ++i) {
        float a = (yawDeg + kAngles[i]) * 3.14159265f / 180.0f;
        float dx = std::cos(a), dy = std::sin(a);
        TraceRay_t ray{};
        ray.start[0] = g_drawOrg[0]; ray.start[1] = g_drawOrg[1]; ray.start[2] = g_drawOrg[2] + kProbeHeight;
        ray.delta[0] = dx * WallClip::kReach; ray.delta[1] = dy * WallClip::kReach;
        ray.isRay = true; ray.isSwept = true;
        alignas(16) uint8_t result[256] = {};          // trace_t is under 100 bytes
        if (!SafeTrace(trace, &ray, kMaskSolidBrushOnly, &filter, result)) return;
        float normal[3], fraction;
        std::memcpy(normal, result + 24, sizeof(normal));   // plane.normal
        std::memcpy(&fraction, result + 44, sizeof(fraction));
        if (result[54] || result[55]) continue;             // allsolid / startsolid
        WallClip::Plane plane;
        if (WallClip::FromHit(g_drawOrg[0], g_drawOrg[1], dx, dy, fraction, normal, plane))
            g_wallPlanes[g_wallCount++] = plane;
    }
}

void ApplyEdits(Mat34* m, int n, float yawDeg, const BonePlan& plan, int shift) {
    if (plan.numBones == 0) return;
    if (n > plan.numBones) n = plan.numBones;
    bool legs = shift == kShiftLegs;
    if (legs && g_diagNoMove) shift = kShiftNone;
    // Turn the whole body around the feet to face where the camera looks. CS:GO's body
    // only catches up with the view after you turn ~60 degrees; CS2's legs follow at once.
    if (legs && g_followYaw != 0.0f) {
        float a = g_followYaw * 3.14159265f / 180.0f, c = std::cos(a), sn = std::sin(a);
        float R[3][3] = { { c, -sn, 0 }, { sn, c, 0 }, { 0, 0, 1 } };
        V3 o = { g_drawOrg[0], g_drawOrg[1], g_drawOrg[2] };
        for (int i = 0; i < n; ++i) RotateBone(m[i], R, o, o);
        yawDeg += g_followYaw;
    }
    // Replace CS:GO's lower body with the CS2 pose; the camera offsets below go on top.
    if ((shift == kShiftLegs || shift == kShiftAnim) && g_cfg.cs2Anims && g_animReady && g_rig.ok && static_cast<int>(g_rig.parent.size()) >= n) {
        static Mat34 scratch[kMaxBones];
        Cs2Anim::Apply(m, scratch, n, g_rig.drive, g_rig.parent.data(), g_rig.inSpine.data(), g_drawOrg,
            shift == kShiftAnim ? yawDeg + g_viewFollowYaw : yawDeg, // only the legs turn, so the gun stays in the hands
            g_animPose, g_animState.weight);
        Cs2Anim::ApplyChuteUpper(m, scratch, n, g_rig.upper.data(), g_rig.parent.data(),
            shift == kShiftAnim ? yawDeg + g_viewFollowYaw : yawDeg, g_animState);
    }
    // On a ladder only this applies: CS2's ladder pose for this view angle, hips pushed back.
    bool ladder = g_onLadder && g_cfg.cs2Anims && g_animReady && (shift == kShiftLegs || shift == kShiftAnim);
    if (ladder && shift == kShiftLegs) {
        ApplyHipBack(m, n, yawDeg, g_cfg.ladderBack);
        float a = yawDeg * 3.14159265f / 180.0f;
        for (int i = 0; i < n; ++i) {
            m[i].m[0][3] -= std::cos(a) * g_cfg.ladderShift;
            m[i].m[1][3] -= std::sin(a) * g_cfg.ladderShift;
        }
    }
    if (!ladder && shift == kShiftLegs && (g_cfg.hipBack != 0.0f || g_cfg.crouchHipBack != 0.0f || g_cfg.hipUp != 0.0f)) ApplyHipBack(m, n, yawDeg);
    // Bend the torso back from the bottom of the spine, so the part you can see (the
    // belly, with HideRoots set higher up) leans away from the camera like in CS2.
    if (shift == kShiftLegs && g_cfg.spineTilt != 0.0f && g_rig.ok && g_rig.spine0 >= 0 && g_rig.spine0 < n &&
        static_cast<int>(g_rig.inSpine.size()) >= n) {
        float yaw = yawDeg * 3.14159265f / 180.0f, th = g_cfg.spineTilt * 3.14159265f / 180.0f;
        float f[3] = { std::cos(yaw), std::sin(yaw), 0.0f }, z[3] = { 0, 0, 1 };
        float c = std::cos(th) - 1.0f, sn = std::sin(th);
        float R[3][3];
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b)
                R[a][b] = (a == b ? 1.0f : 0.0f) + c * (f[a] * f[b] + z[a] * z[b]) + sn * (z[a] * f[b] - f[a] * z[b]);
        V3 at = Pos(m[g_rig.spine0]);
        for (int i = 0; i < n; ++i)
            if (g_rig.inSpine[i]) RotateBone(m[i], R, at, at);
    }
    // Tip the pelvis back around its own joint. The waist ring is skinned to it, so the
    // cut-off opening turns away from the camera instead of facing straight up.
    if (shift == kShiftLegs && g_cfg.pelvisTilt != 0.0f && g_rig.ok && g_rig.pelvis >= 0 && g_rig.pelvis < n) {
        float yaw = yawDeg * 3.14159265f / 180.0f, th = g_cfg.pelvisTilt * 3.14159265f / 180.0f;
        float f[3] = { std::cos(yaw), std::sin(yaw), 0.0f }, z[3] = { 0, 0, 1 };
        float c = std::cos(th) - 1.0f, sn = std::sin(th);
        float R[3][3];
        for (int a = 0; a < 3; ++a)
            for (int b = 0; b < 3; ++b)
                R[a][b] = (a == b ? 1.0f : 0.0f) + c * (f[a] * f[b] + z[a] * z[b]) + sn * (z[a] * f[b] - f[a] * z[b]);
        Mat34& p = m[g_rig.pelvis];
        V3 at = Pos(p);
        RotateBone(p, R, at, at);
    }
    if (!ladder && (shift == kShiftLegs || shift == kShiftShadow)) {
    float yaw = yawDeg * 3.14159265f / 180.0f;
    float back = g_cfg.back + (shift == kShiftLegs ? g_cfg.crouchBack * g_drawDuck + MovingHipOffset() * (1.0f - g_drawDuck) : 0.0f);
    // planting/defusing: swap the standing offsets for a small push back of their own
    float act = shift == kShiftLegs && g_cfg.cs2Anims && g_animReady ? g_animState.actionBlend : 0.0f;
    back += (g_cfg.actionBack - back) * act;
    float dx = -std::cos(yaw) * back;
    float dy = -std::sin(yaw) * back;
    if (shift == kShiftLegs) { // right of yaw is (sin, -cos)
        dx += std::sin(yaw) * g_cfg.side * (1.0f - act);
        dy -= std::cos(yaw) * g_cfg.side * (1.0f - act);
    }
    float dz = shift == kShiftLegs ? -g_cfg.down + g_drawZFix : 0.0f;
    // Jumping/falling: ApplyHipBack fades out (no ground to plant the feet on), so carry the
    // same offsets as a rigid move, and cancel the hip rise in CS2's jump poses.
    if (shift == kShiftLegs && g_cfg.cs2Anims && g_animReady) {
        float air = (1.0f - g_hipBlend) * g_animState.weight;
        float hipBack = g_cfg.hipBack + (g_cfg.crouchHipBack - g_cfg.hipBack) * g_drawDuck;
        // crouched, ApplyHipBack normally carries MovingHipOffset; in the air it has to happen here
        float airBack = hipBack * air
            + (MovingHipOffset() + g_cfg.crouchJumpBack * g_animState.weight) * g_drawDuck * (1.0f - g_hipBlend);
        dx -= std::cos(yaw) * airBack;
        dy -= std::sin(yaw) * airBack;
        float idleZ = Cs2Anim::kFrames[Cs2Anim::kClips[Cs2Anim::kIdle].first][2];
        float crouchZ = Cs2Anim::kFrames[Cs2Anim::kClips[Cs2Anim::kCrouchIdle].first][2];
        float rise = std::max(0.0f, g_animPose.v[2] - (idleZ + (crouchZ - idleZ) * g_drawDuck));
        dz += g_cfg.hipUp * (1.0f - g_drawDuck) * air - rise * (1.0f - g_animState.ground) * g_animState.weight;
    }
    for (int i = 0; i < n; ++i) {
        m[i].m[0][3] += dx; m[i].m[1][3] += dy; m[i].m[2][3] += dz;
    }
    }
    // Swing the trailing legs round, after all the camera offsets (which are relative to the view).
    if (!ladder && shift == kShiftLegs && g_turnLag != 0.0f && g_rig.pelvis >= 0 && g_rig.pelvis < n) {
        float a = -g_turnLag * 3.14159265f / 180.0f, c = std::cos(a), sn = std::sin(a);
        float R[3][3] = { { c, -sn, 0 }, { sn, c, 0 }, { 0, 0, 1 } };
        V3 hips = Pos(m[g_rig.pelvis]);
        V3 o = { g_drawOrg[0] + (hips.x - g_drawOrg[0]) * g_cfg.turnPivot,
                 g_drawOrg[1] + (hips.y - g_drawOrg[1]) * g_cfg.turnPivot, g_drawOrg[2] };
        for (int i = 0; i < n; ++i) RotateBone(m[i], R, o, o);
    }
    if (shift == kShiftLegs && g_wallCount > 0)
        for (int i = 0; i < n; ++i) WallClip::Clip(g_wallPlanes, g_wallCount, m[i].m[0][3], m[i].m[1][3]);
    if (shift == kShiftLegs) SaveVisibleFeet(m, n);
    if (shift == kShiftAnim && g_cfg.cs2Anims) MatchShadowFeet(m, n);
    if (shift != kShiftNone && g_cfg.cs2Anims) ApplySmoothCriminal(m, n);
    if (legs && g_diagNoCollapse) return;
    int anchor = plan.anchor < n ? plan.anchor : 0;
    float ax = m[anchor].m[0][3], ay = m[anchor].m[1][3], az = m[anchor].m[2][3] - (&plan == &g_plan ? g_cfg.collapseDown : 0.0f);
    for (int i = 0; i < n; ++i) {
        if (!plan.hidden[i]) continue;
        // Shrink to 1/1000 instead of zeroing: a zero matrix can't be inverted, and
        // NaNs from it (eyes, lighting, decals) may break other rendering like tracers.
        for (int r = 0; r < 3; ++r)
            for (int c = 0; c < 3; ++c) m[i].m[r][c] *= 0.001f;
        m[i].m[0][3] = ax; m[i].m[1][3] = ay; m[i].m[2][3] = az;
    }
}

// A hidden bone with a tiny 3x3 means this array was already edited.
bool AlreadyEdited(const Mat34* m, int n, const BonePlan& plan) {
    if (n > plan.numBones) n = plan.numBones;
    for (int i = 0; i < n; ++i) {
        if (!plan.hidden[i]) continue;
        const Mat34& b = m[i];
        float s = 0.0f;
        for (int r = 0; r < 3; ++r) for (int c = 0; c < 3; ++c) s += std::fabs(b.m[r][c]);
        return s < 0.05f; // a real bone is ~3 here, a shrunk one ~0.005
    }
    return true;
}

// Set only while the local player is drawn with edited bones.
thread_local const BonePlan* t_drawPlan = nullptr;
thread_local int             t_drawShift = kShiftNone;
// The player's cache while it holds edited bones (for child bone-merge guards).
thread_local Mat34*          t_editCache = nullptr;
thread_local const Mat34*    t_editSaved = nullptr;
thread_local const Mat34*    t_editEdited = nullptr;
thread_local int             t_editN = 0;
float g_drawYaw = 0.0f;

// The game's own bone cache is never modified permanently: hitboxes, attachments,
// shadows and effects keep the real skeleton. Only arrays handed out during the
// main-view draw get edited.
bool __fastcall hk_SetupBones(void* rend, void* /*edx*/, Mat34* out, int maxBones, int mask, float time) {
    bool ok = o_SetupBones(rend, out, maxBones, mask, time);
    char* ent = EntFromRend(rend);
    if (ent != ViewPlayer()) return ok;
    if (time > g_lastBoneTime.load()) g_lastBoneTime = time;
    if (!ok || !t_drawPlan || !out) return ok;
    ++c_sbLocal;
    int n = EnsurePlan(ent);
    if (n > maxBones) n = maxBones;
    if (n <= 0 || AlreadyEdited(out, n, *t_drawPlan)) return ok;
    ApplyEdits(out, n, g_drawYaw, *t_drawPlan, t_drawShift);
    ++c_sbApplied;
    return ok;
}

std::atomic<long> c_dmMain{0}, c_dmShadow{0};
std::atomic<float> d_duck{0}, d_zfix{0};
std::atomic<int>   d_alpha{255};
std::atomic<uint32_t> d_mainFlags{0}, d_shadowFlags{0};

int __fastcall hk_DrawModel(void* rend, void* /*edx*/, int flags, const uint8_t* instance) {
    char* ent = EntFromRend(rend);
    if (ent != ViewPlayer()) return o_DrawModel(rend, flags, instance);
    ++c_dmLocal;
    SyncConfig();
    if (!g_mainThread) g_mainThread = GetCurrentThreadId(); // view rendering runs on the main thread

    // ShouldDraw may not have run yet since you died, so don't trust the flag it left.
    if (!IsAlive(ent)) g_fpActive = false;

    // C_CSPlayer::DrawModel only draws if bit 0 of entity+0x274 is set (set by the
    // game's visibility update). Force it for the local player while legs are active.
    uint32_t* visFlags = reinterpret_cast<uint32_t*>(ent + 0x274);
    uint32_t savedVis = *visFlags;
    bool forceVis = g_fpActive && !(savedVis & 1);
    if (forceVis) { *visFlags = savedVis | 1; ++c_flagForced; }

    // Main view: temporarily swap in an edited copy of the bone cache, then put the
    // real bones back. Shadow-depth passes see the untouched body.
    static Mat34 saved[kMaxBones], edited[kMaxBones];
    bool shadow = (flags & kStudio_ShadowDepth) != 0;
    if (shadow) { ++c_dmShadow; d_shadowFlags |= flags; } else { ++c_dmMain; d_mainFlags |= flags; }

    Mat34* cache = *reinterpret_cast<Mat34**>(ent + kOff_BoneArray);
    int n = 0;
    // Own shadow in first person: skip it, use the legs-only body, or the full body.
    // (A full-body shadow also shades the viewmodel, since the head sits at the camera.)
    if (shadow && g_fpActive && g_cfg.shadowMode == 0) {
        if (forceVis) *visFlags = (*visFlags & ~1u) | (savedVis & 1);
        return 0;
    }
    // Which edit this pass gets: main view = legs; shadow = by ShadowMode.
    const BonePlan* plan = nullptr; int shift = kShiftNone;
    int shadowShift = kShiftNone;
    if (!shadow)                      { plan = &g_plan; shift = kShiftLegs; }
    else if (g_cfg.shadowMode == 1)   { plan = &g_plan; shift = kShiftLegs; }
    else if (g_cfg.shadowMode == 3)   { plan = &g_shadowPlan; shift = shadowShift; }
    else if (g_cfg.shadowMode == 2 && shadowShift) { plan = &g_fullPlan; shift = shadowShift; }
    // Full-body shadow (modes 2 and 3): same lower-body pose as the legs you see.
    if (shadow && shift == kShiftNone && (g_cfg.shadowMode == 2 || g_cfg.shadowMode == 3) && g_cfg.cs2Anims && g_animReady) {
        if (g_cfg.shadowMode == 2) plan = &g_fullPlan;
        shift = kShiftAnim;
    }
    bool edit = g_fpActive && g_bonesOn && plan && cache && (n = EnsurePlan(ent)) > 0 && plan->numBones > 0;
    uint8_t fadedInst[16] = {};   // our copy of RenderableInstance_t with a lower alpha
    const uint8_t* drawInst = instance;
    if (edit) {
        if (const float* ang = o_GetRenderAngles(rend)) g_drawYaw = ang[1];
        g_followYaw = 0.0f;
        if (const float* o = o_GetRenderOrigin(rend)) {
            g_drawOrg[0] = o[0]; g_drawOrg[1] = o[1]; g_drawOrg[2] = o[2];
            if (!shadow && g_cfg.bodyFollow > 0.0f) {
                const float* fw = reinterpret_cast<const float*>(g_client + kRva_MainViewForward);
                if (fw[0] * fw[0] + fw[1] * fw[1] > 1e-4f) {
                    float viewYaw = std::atan2(fw[1], fw[0]) * 180.0f / 3.14159265f;
                    float dy = std::fmod(viewYaw - g_drawYaw + 540.0f, 360.0f) - 180.0f;
                    g_followYaw = dy * std::min(g_cfg.bodyFollow, 1.0f);
                }
            }
        }

        // Jitter smoothing: the camera height moves every frame, the body animation only
        // on ticks. Track (eye - anchor) with a low-pass filter and cancel the fast part.
        g_drawZFix = 0.0f;
        const float* org = o_GetRenderOrigin(rend);
        int anchor = g_plan.anchor < n ? g_plan.anchor : 0;
        // (not for a spectated player: their m_vecViewOffset isn't necessarily networked to us)
        if (org && g_cfg.heightSmooth > 0.0f && !IsSpectatedView(ent)) {
            static LARGE_INTEGER freq{}, lastT{};
            static float smoothGap = 0.0f;
            static bool  haveGap = false;
            if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            float dt = lastT.QuadPart ? float(now.QuadPart - lastT.QuadPart) / float(freq.QuadPart) : 0.0f;
            float eyeZ = org[2] + *reinterpret_cast<float*>(ent + kOff_ViewOffsetZ);
            float gap  = eyeZ - cache[anchor].m[2][3];
            if (!haveGap || dt > 0.5f) { smoothGap = gap; haveGap = true; }
            else if (dt > 0.0005f) {   // once per frame, not per extra render pass
                float k = 1.0f - std::exp(-dt / g_cfg.heightSmooth);
                smoothGap += (gap - smoothGap) * k;
            }
            if (dt > 0.0005f || !lastT.QuadPart) lastT = now;
            g_drawZFix = gap - smoothGap;
            if (g_drawZFix >  12.0f) g_drawZFix =  12.0f;
            if (g_drawZFix < -12.0f) g_drawZFix = -12.0f;
        }

        // Crouch fade, like CS2: the further down you are, the more see-through the legs.
        float duck = *reinterpret_cast<float*>(ent + kOff_DuckAmount);
        // Other players' duck amount may not be sent to us; FL_DUCKING (m_fFlags) always is.
        if (IsSpectatedView(ent) && (*reinterpret_cast<uint32_t*>(ent + kOff_Flags) & 2) != 0) duck = 1.0f;
        if (duck < 0.0f) duck = 0.0f; if (duck > 1.0f) duck = 1.0f;
        g_drawDuck = duck;
        if (!shadow) {
            g_viewFollowYaw = g_followYaw;
            UpdateCs2Anim(ent, g_drawYaw + g_followYaw, duck);
            g_viewFollowYaw -= g_turnLag; // the shadow's legs trail too
            UpdateWalls(ent, g_drawYaw + g_followYaw);
        }
        // this does not work, as csgo player models are compiled fully opaque, would need to set mostlyopaque in the qc files for agents for this to work.


        // Fade the hip offset out in the air (jumping/falling poses fight the leg solve)
        // and back in on landing.
        if (!shadow) {
            static LARGE_INTEGER bf{}, bt{};
            if (!bf.QuadPart) QueryPerformanceFrequency(&bf);
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            float dt = bt.QuadPart ? float(now.QuadPart - bt.QuadPart) / float(bf.QuadPart) : 1.0f;
            bt = now;
            bool onGround = (*reinterpret_cast<uint32_t*>(ent + kOff_Flags) & 1) != 0; // FL_ONGROUND
            if (*reinterpret_cast<uint8_t*>(ent + kOff_MoveType) == 8) onGround = false; // noclip
            float k = std::min(1.0f, dt / 0.12f);
            g_hipBlend += ((onGround ? 1.0f : 0.0f) - g_hipBlend) * k;
        }
        float a = 1.0f + (g_cfg.crouchAlpha - 1.0f) * duck;
        if (instance && a < 0.999f) {
            fadedInst[0] = static_cast<uint8_t>(instance[0] * a);
            drawInst = fadedInst;
        }
        d_duck = duck; d_zfix = g_drawZFix; d_alpha = drawInst ? drawInst[0] : -1;

        // Build every bone now, with the real skeleton. Otherwise the draw may build the
        // missing ones from our edited parents, and those (plus attachments like the gun
        // muzzle, which tracers start from) would stay wrong for the rest of the frame.
        if (g_lastBoneTime.load() > 0.0f) { o_SetupBones(rend, nullptr, kMaxBones, 0x0007FF00, g_lastBoneTime.load()); ++c_preSetup; }
        if (Mat34* c2 = *reinterpret_cast<Mat34**>(ent + kOff_BoneArray)) cache = c2;

        std::memcpy(saved, cache, sizeof(Mat34) * n);
        ApplyEdits(cache, n, g_drawYaw, *plan, shift);
        std::memcpy(edited, cache, sizeof(Mat34) * n);
        t_drawPlan = plan; t_drawShift = shift;
        t_editCache = cache; t_editSaved = saved; t_editEdited = edited; t_editN = n;
    }

    int prevFlags = t_localDrawFlags;
    t_localDrawFlags = flags | 1;
    int r = o_DrawModel(rend, flags, drawInst);
    t_localDrawFlags = prevFlags;

    if (edit) {
        t_drawPlan = nullptr;
        t_editCache = nullptr;
        // Always put the real bones back. If the game rebuilt some during the draw, it
        // built them from our edited ones, so they can't be trusted.
        if (std::memcmp(cache, edited, sizeof(Mat34) * n) != 0) ++c_rebuiltInDraw;
        // if the draw replaced the bone array, the old pointer may be freed memory
        if (*reinterpret_cast<Mat34**>(ent + kOff_BoneArray) == cache)
            std::memcpy(cache, saved, sizeof(Mat34) * n);
    }
    if (forceVis) *visFlags = (*visFlags & ~1u) | (savedVis & 1);
    if (r) ++c_dmDrew;
    return r;
}

// The third-person gun: hidden in the main view (the viewmodel is there instead), but
// drawn in shadow passes so the shadow holds the weapon.
std::atomic<long> c_wmShadowDrew{0}, c_wmMainSkipped{0}, c_wmVisForced{0}, c_wmChildForced{0}, c_wmRecheckForced{0}, c_wmNoDrawCleared{0};
std::atomic<long> c_wmSdAll{0}, c_wmSdLocal{0}, c_wmDmAll{0}, c_wmDmLocal{0};
CallerTally g_wmCallers[8];

bool __fastcall hk_WM_ShouldDraw(void* rend, void* /*edx*/) {
    bool result = o_WM_ShouldDraw(rend);
    if (!g_cfg.shadowGun) return result;
    ++c_wmSdAll;
    char* wm = EntFromRend(rend);
    if (!WorldModelIsLocal(wm)) return result;
    ++c_wmSdLocal;
    uintptr_t rva = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_client;
    {
        std::lock_guard<std::mutex> l(g_callerMutex);
        for (auto& c : g_wmCallers) {
            if (c.rva == rva) { ++c.n; break; }
            if (c.n == 0) { c.rva = rva; c.n = 1; break; }
        }
    }
    if (result || !g_fpActive) return result;

    // Only the visibility update gets "yes", so effects code (tracers, muzzle flash)
    // still sees the gun as hidden and keeps using the viewmodel.
    if (rva == kRva_Caller_UpdateVisibility && !g_cfg.strict) { ++c_wmVisForced; return true; }

    // C_CSPlayer draws its attached children (gun, gloves) itself, from its own draw
    // function, and drops any child whose ShouldDraw says no. During our shadow pass,
    // say yes so the gun goes into the shadow; the main view keeps the normal "no".
    if (rva == kRva_Caller_PlayerChildren && (t_localDrawFlags & kStudio_ShadowDepth) && WorldModelIsActiveLocal(wm) &&
        (g_cfg.shadowMode == 2 || g_cfg.shadowMode == 3)) {
        ++c_wmChildForced;
        return true;
    }
    if (rva == kRva_Caller_WMDrawRecheck && t_wmShadowDraw) { ++c_wmRecheckForced; return true; }
    return result;
}

// The player draws its attached items (gun, gloves...) from inside its own DrawModel,
// while its cache holds the edited legs-only bones. Their bone-merge would copy the
// collapsed hands, and the gun's muzzle (tracers) would end up broken. So while an
// attached item sets up its bones, put the player's real bones back for the duration.
std::atomic<long> c_childGuard{0};
bool ChildSetupBones(SetupBones_t orig, void* rend, Mat34* out, int maxBones, int mask, float time) {
    Mat34* cache = t_editCache;
    if (!cache) return orig(rend, out, maxBones, mask, time);
    ++c_childGuard;
    int n = t_editN;
    const BonePlan* plan = t_drawPlan;
    std::memcpy(cache, t_editSaved, sizeof(Mat34) * n);
    t_drawPlan = nullptr; t_editCache = nullptr;
    bool ok = orig(rend, out, maxBones, mask, time);
    t_drawPlan = plan; t_editCache = cache;
    if (std::memcmp(cache, t_editSaved, sizeof(Mat34) * n) == 0)
        std::memcpy(cache, t_editEdited, sizeof(Mat34) * n);
    return ok;
}
bool __fastcall hk_WM_SetupBones(void* rend, void*, Mat34* out, int maxBones, int mask, float time) {
    return ChildSetupBones(o_WM_SetupBones, rend, out, maxBones, mask, time);
}
bool __fastcall hk_Wear_SetupBones(void* rend, void*, Mat34* out, int maxBones, int mask, float time) {
    return ChildSetupBones(o_Wear_SetupBones, rend, out, maxBones, mask, time);
}

// Cosmetic gloves are drawn along with the player and copy its real (unedited) hand
// bones, so they'd float where the hidden hands are. Skip them in first person.
std::atomic<long> c_wearLocal{0}, c_wearSkipped{0};

int __fastcall hk_Wear_DrawModel(void* rend, void* /*edx*/, int flags, const uint8_t* instance) {
    if (g_fpActive) {
        char* ent = EntFromRend(rend);
        char* lp  = ViewPlayer();
        if (lp && (EntFromHandle(*reinterpret_cast<uint32_t*>(ent + kOff_Wear_OwnerHandle)) == lp ||
                   EntFromHandle(*reinterpret_cast<uint32_t*>(ent + kOff_Wear_OtherHandle)) == lp)) {
            ++c_wearLocal;
            bool shadow = (flags & kStudio_ShadowDepth) != 0;
            // Keep them in a full-body shadow; everywhere else they'd float.
            if (!(shadow && g_cfg.shadowMode == 2)) { ++c_wearSkipped; return 0; }
        }
    }
    return o_Wear_DrawModel(rend, flags, instance);
}

// CS:GO draws world-model guns through the fast model path, which never calls DrawModel.
// Returning null here sends the local player's gun down the normal path instead.
std::atomic<long> c_wmSlowPath{0};
void* __fastcall hk_WM_GetModelRenderable(void* rend, void* /*edx*/) {
    if (g_cfg.shadowGun && g_fpActive && WorldModelIsLocal(EntFromRend(rend))) { ++c_wmSlowPath; return nullptr; }
    return o_WM_GetModelRenderable(rend);
}

int __fastcall hk_WM_DrawModel(void* rend, void* /*edx*/, int flags, const uint8_t* instance) {
    char* wm = EntFromRend(rend);
    if (!g_cfg.shadowGun) return o_WM_DrawModel(rend, flags, instance);
    ++c_wmDmAll;
    if (!WorldModelIsLocal(wm)) return o_WM_DrawModel(rend, flags, instance);
    ++c_wmDmLocal;
    if (!g_fpActive) return o_WM_DrawModel(rend, flags, instance);
    if (!(flags & kStudio_ShadowDepth)) { ++c_wmMainSkipped; return 0; }
    if (g_cfg.shadowMode != 2 && g_cfg.shadowMode != 3) return 0; // shadow has no arms to hold it
    if (!WorldModelIsActiveLocal(wm)) return 0;                     // only the gun in your hands
    if (g_cfg.cs2Anims && g_animState.chute > 0.5f) return 0;       // both hands are on the parachute
    uint32_t* visFlags = reinterpret_cast<uint32_t*>(wm + 0x274);
    uint32_t saved = *visFlags;
    *visFlags = saved | 1;
    // The gun's DrawModel bails out if EF_NODRAW (0x20 in m_fEffects, entity+0xF0) is
    // set, then asks ShouldDraw again. Clear the one and answer yes to the other, only
    // for this shadow draw.
    uint32_t* effects = reinterpret_cast<uint32_t*>(wm + 0xF0);
    uint32_t savedFx = *effects;
    if (savedFx & 0x20) { *effects = savedFx & ~0x20u; ++c_wmNoDrawCleared; }
    t_wmShadowDraw = true;
    int r = o_WM_DrawModel(rend, flags, instance);
    t_wmShadowDraw = false;
    *effects = (*effects & ~0x20u) | (savedFx & 0x20);
    *visFlags = (*visFlags & ~1u) | (saved & 1);
    if (r) ++c_wmShadowDrew;
    return r;
}

// Once-per-second status line, only while cl_fp_legs_debug is 1.
DWORD WINAPI DebugThread(LPVOID) {
    DWORD last = GetTickCount();
    for (;;) {
        Sleep(250);
        if (GetTickCount() - last < 1000) continue;
        last = GetTickCount();
        if (!cv_debug.Bool()) continue;
        char* lp = LocalPlayer();
        Log("[fplegs] %s | local=%p alive=%d | ShouldDraw all=%ld local=%ld origTrue=%ld forced=%ld | "
            "SetupBones local=%ld applied=%ld | DrawModel local=%ld drew=%ld | bones=%d anchor=%d hidden=%d | "
            "fx=%08x a28=%08x b68=%d b69=%d | rh=%04x vis=%08x flagForced=%ld | draws main=%ld shadow=%ld mainFlags=%08x shadowFlags=%08x | duck=%.2f zfix=%.2f alpha=%d\n",
            g_enabled ? "ON " : "OFF", lp, lp ? IsAlive(lp) : -1,
            c_sdAll.exchange(0), c_sdLocal.exchange(0), c_sdOrigTrue.exchange(0), c_sdForced.exchange(0),
            c_sbLocal.exchange(0), c_sbApplied.exchange(0), c_dmLocal.exchange(0), c_dmDrew.exchange(0),
            d_numBones.load(), d_anchor.load(), d_hidden.load(),
            lp ? *reinterpret_cast<uint32_t*>(lp + 0xF0) : 0, lp ? *reinterpret_cast<uint32_t*>(lp + 0xA28) : 0,
            lp ? lp[0x9968] : -1, lp ? lp[0x9969] : -1,
            lp ? *reinterpret_cast<uint16_t*>(lp + 0x272) : 0, lp ? *reinterpret_cast<uint32_t*>(lp + 0x274) : 0,
            c_flagForced.exchange(0), c_dmMain.exchange(0), c_dmShadow.exchange(0),
            d_mainFlags.exchange(0), d_shadowFlags.exchange(0),
            d_duck.load(), d_zfix.load(), d_alpha.load());
        {
            std::lock_guard<std::mutex> l(g_callerMutex);
            Log("         ShouldDraw callers:");
            for (auto& c : g_callers) if (c.n) Log(" %06x x%ld", static_cast<unsigned>(c.rva), c.n);
            Log("\n");
            for (auto& c : g_callers) c = CallerTally{};
        }
        {
            Log("         bones: preSetup=%ld rebuiltDuringDraw=%ld legIK=%s\n", c_preSetup.exchange(0), c_rebuiltInDraw.exchange(0),
                d_rigOk.load() == 1 ? "ok" : d_rigOk.load() == 0 ? "bones not found" : "-");
            Log("         gloves: local draws=%ld skipped=%ld | child bone guard=%ld\n", c_wearLocal.exchange(0), c_wearSkipped.exchange(0), c_childGuard.exchange(0));
            Log("         gun: ShouldDraw all=%ld local=%ld | DrawModel all=%ld local=%ld | visForced=%ld childForced=%ld recheck=%ld nodrawCleared=%ld slowPath=%ld shadowDrew=%ld mainSkipped=%ld | callers:",
                c_wmSdAll.exchange(0), c_wmSdLocal.exchange(0), c_wmDmAll.exchange(0), c_wmDmLocal.exchange(0),
                c_wmVisForced.exchange(0), c_wmChildForced.exchange(0), c_wmRecheckForced.exchange(0), c_wmNoDrawCleared.exchange(0), c_wmSlowPath.exchange(0), c_wmShadowDrew.exchange(0), c_wmMainSkipped.exchange(0));
            std::lock_guard<std::mutex> l(g_callerMutex);
            for (auto& c : g_wmCallers) if (c.n) Log(" %06x x%ld", static_cast<unsigned>(c.rva), c.n);
            for (auto& c : g_wmCallers) c = CallerTally{};
            Log("\n");
        }
    }
}
// hook into the game
void Fail(const char* msg) {
    Log("[fplegs] STOPPED: %s\n", msg);
}

bool PatchSlot(uintptr_t* vt, int slot, void* hook) {
    DWORD old;
    if (!VirtualProtect(&vt[slot], sizeof(uintptr_t), PAGE_READWRITE, &old)) return false;
    vt[slot] = reinterpret_cast<uintptr_t>(hook);
    VirtualProtect(&vt[slot], sizeof(uintptr_t), old, &old);
    return true;
}

// Fills the convars' defaults from the "fplegs" block of config.txt.
void ApplyConfigDefaults() {
    const GCConfig& gc = GetConfig();
    for (Var* v : g_vars) {
        std::string_view key = v->name;
        key.remove_prefix(sizeof("cl_fp_legs_") - 1);
        for (const auto& kv : gc.m_fpLegsOverrides)
            if (kv.first == key) { v->defaultValue = kv.second.c_str(); break; }
    }
}

DWORD WINAPI InitThread(LPVOID) {
    Log("[fplegs] build 26 (convars) starting, waiting for client.dll...\n");

    for (int i = 0; i < 3000 && !(g_client = reinterpret_cast<uintptr_t>(GetModuleHandleA("client.dll"))); ++i)
        Sleep(100);
    if (!g_client) { Fail("client.dll not loaded."); return 0; }

    auto dos = reinterpret_cast<IMAGE_DOS_HEADER*>(g_client);
    auto nt  = reinterpret_cast<IMAGE_NT_HEADERS32*>(g_client + dos->e_lfanew);
    if (nt->FileHeader.TimeDateStamp != kExpectedTimestamp || (nt->OptionalHeader.SizeOfImage != kExpectedImageSize &&
         nt->OptionalHeader.SizeOfImage != kTeamSlotImageSize &&
         nt->OptionalHeader.SizeOfImage != kPistolReloadImageSize)) {
        Fail("This client.dll is a different build than the one fplegs was made for. Nothing was changed.");
        return 0;
    }

    auto vt = reinterpret_cast<uintptr_t*>(g_client + kRva_CSPlayer_RenderableVT);
    if (vt[kSlot_ShouldDraw] != g_client + kRva_ShouldDraw || vt[kSlot_SetupBones] != g_client + kRva_SetupBones) {
        Fail("Unexpected C_CSPlayer vtable contents (already hooked by something else?). Nothing was changed.");
        return 0;
    }

    auto wvt = reinterpret_cast<uintptr_t*>(g_client + kRva_WorldModel_RenderableVT);
    bool wmOk = wvt[kSlot_ShouldDraw] == g_client + kRva_WM_ShouldDraw &&
                wvt[kSlot_DrawModel]  == g_client + kRva_WM_DrawModel &&
                wvt[kSlot_GetClientModelRenderable] == g_client + kRva_WM_GetModelRenderable;

    // Until the convars exist (or if registering them fails) the hooks run on the
    // defaults from config.txt.
    ApplyConfigDefaults();
    LoadSettings();
    g_savedText = SettingsText();
    SyncConfig(true);

    o_GetRenderAngles = reinterpret_cast<GetRenderAngles_t>(vt[kSlot_GetRenderAngles]);
    o_GetRenderOrigin = reinterpret_cast<GetRenderOrigin_t>(vt[kSlot_GetRenderOrigin]);
    o_ShouldDraw      = reinterpret_cast<ShouldDraw_t>(vt[kSlot_ShouldDraw]);
    o_SetupBones      = reinterpret_cast<SetupBones_t>(vt[kSlot_SetupBones]);
    o_DrawModel       = reinterpret_cast<DrawModel_t>(vt[kSlot_DrawModel]);

    if (!PatchSlot(vt, kSlot_SetupBones, reinterpret_cast<void*>(&hk_SetupBones)) ||
        !PatchSlot(vt, kSlot_DrawModel, reinterpret_cast<void*>(&hk_DrawModel)) ||
        !PatchSlot(vt, kSlot_ShouldDraw, reinterpret_cast<void*>(&hk_ShouldDraw))) {
        Fail("Failed to patch the vtable.");
        return 0;
    }

    auto wearVt = reinterpret_cast<uintptr_t*>(g_client + kRva_Wearable_RenderableVT);
    if (wearVt[kSlot_DrawModel] == g_client + kRva_Wear_DrawModel) {
        o_Wear_DrawModel = reinterpret_cast<DrawModel_t>(wearVt[kSlot_DrawModel]);
        PatchSlot(wearVt, kSlot_DrawModel, reinterpret_cast<void*>(&hk_Wear_DrawModel));
        Log("[fplegs] glove (C_EconWearable) hook installed.\n");
    } else {
        Log("[fplegs] C_EconWearable vtable unexpected; gloves not handled.\n");
    }

    if (wvt[kSlot_SetupBones] == g_client + kRva_WM_SetupBones) {
        o_WM_SetupBones = reinterpret_cast<SetupBones_t>(wvt[kSlot_SetupBones]);
        PatchSlot(wvt, kSlot_SetupBones, reinterpret_cast<void*>(&hk_WM_SetupBones));
        Log("[fplegs] gun bone-merge guard installed.\n");
    }
    if (wearVt[kSlot_SetupBones] == g_client + kRva_Wear_SetupBones) {
        o_Wear_SetupBones = reinterpret_cast<SetupBones_t>(wearVt[kSlot_SetupBones]);
        PatchSlot(wearVt, kSlot_SetupBones, reinterpret_cast<void*>(&hk_Wear_SetupBones));
        Log("[fplegs] glove bone-merge guard installed.\n");
    }

    // The gun hooks are always installed when the vtable matches; they only act while
    // cl_fp_legs_shadow_gun is 1.
    if (wmOk) {
        o_WM_ShouldDraw = reinterpret_cast<ShouldDraw_t>(wvt[kSlot_ShouldDraw]);
        o_WM_DrawModel  = reinterpret_cast<DrawModel_t>(wvt[kSlot_DrawModel]);
        o_WM_GetModelRenderable = reinterpret_cast<GetModelRenderable_t>(wvt[kSlot_GetClientModelRenderable]);
        PatchSlot(wvt, kSlot_GetClientModelRenderable, reinterpret_cast<void*>(&hk_WM_GetModelRenderable));
        PatchSlot(wvt, kSlot_DrawModel,  reinterpret_cast<void*>(&hk_WM_DrawModel));
        PatchSlot(wvt, kSlot_ShouldDraw, reinterpret_cast<void*>(&hk_WM_ShouldDraw));
        Log("[fplegs] weapon world model hooks installed.\n");
    } else {
        Log("[fplegs] unexpected weapon world model vtable; shadow gun unavailable.\n");
    }

    Log("[fplegs] hooks installed. client.dll at %p.\n", reinterpret_cast<void*>(g_client));

    // Console variables are registered later, on the main thread, from FpLegsTick() once the
    // main menu is up. Touching the engine's cvar system from this startup thread crashed the
    // game during boot.
    // (also what the spectating offset lookup waits for, so it runs even with convars off)
    g_hooksReadyAt = GetTickCount();
    g_hooksReady = true;
    if (!GetConfig().m_fpLegsConvars) {
        Log("[fplegs] console variables disabled in config.txt, running on its fplegs block.\n");
    } else {
        g_convarsWanted = true;
        Log("[fplegs] console variables will be registered when the main menu is up.\n");
    }
    DebugThread(nullptr); // this thread has nothing else to do
    return 0;
}

}

void FpLegsTick() {
    TryRegisterConvars();
    SaveSettingsIfChanged();
    TryResolveSpectateOffsets();
}

void FpLegsStart() {
    if (!GetConfig().m_fpLegsEnabled) return;
    if (HANDLE t = CreateThread(nullptr, 0, InitThread, nullptr, 0, nullptr)) CloseHandle(t);
}

#elif !(defined(__linux__) && defined(__x86_64__)) // 64-bit linux: fplegs_linux.cpp

void FpLegsStart() {}
void FpLegsTick() {}

#endif
