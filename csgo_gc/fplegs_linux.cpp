// First-person legs for the 64-bit Linux client of the final legacy CS:GO build.
// A basic port of fplegs.cpp: local player only, the game's own animations,
// settings read once from the "fplegs" block of config.txt.
//
// All addresses are for client_panorama_client.so with build id
// 57e1552d2c1080639e1dcf537b55ecd41ffb9349 and are checked before anything is changed.

#include "stdafx.h"
#include "fplegs.h"

#if defined(__linux__) && defined(__x86_64__)

#include "config.h"
#include "platform.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <link.h>
#include <string>
#include <strings.h>
#include <sys/mman.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace
{

// vtables (offsets from the module base)
constexpr uintptr_t kPlayerVT     = 0x1fed890; // C_CSPlayer, primary (this = entity)
constexpr uintptr_t kRenderableVT = 0x1fee738; // IClientRenderable part (this = entity + 8)
struct SlotInfo { uintptr_t vt; int index; uintptr_t expected; };
constexpr SlotInfo kShouldDraw{ kPlayerVT, 0x4a8 / 8, 0xe49950 };
constexpr SlotInfo kSetupBones{ kPlayerVT, 0x340 / 8, 0xe35480 };
constexpr SlotInfo kDrawModel{ kPlayerVT, 0x200 / 8, 0xe454d0 };
constexpr SlotInfo kRendShouldDraw{ kRenderableVT, 3, 0xe49af0 };
constexpr SlotInfo kRendSetupBones{ kRenderableVT, 13, 0xe354d0 };
constexpr SlotInfo kRendDrawModel{ kRenderableVT, 9, 0xe45690 };
constexpr int kRendGetRenderAngles = 2;

constexpr uintptr_t kLocalPlayer      = 0x21dc3b0;
constexpr uintptr_t kVisibilityCall   = 0x7f4caf; // call *0x4a8(%rax) in UpdateVisibility
constexpr uintptr_t kVisibilityReturn = 0x7f4cb5;

// entity fields
constexpr uintptr_t kOffFlags      = 0x13c;
constexpr uintptr_t kOffLifeState  = 0x297;
constexpr uintptr_t kOffVisFlags   = 0x2ac;
constexpr uintptr_t kOffBoneCache  = 0x2f70; // matrix3x4_t*
constexpr uintptr_t kOffBoneCount  = 0x2f80;
constexpr uintptr_t kOffStudioHdr  = 0x2fd0; // CStudioHdr*
constexpr uintptr_t kOffDuckAmount = 0x36f0;

// studiohdr_t / mstudiobone_t (the .mdl format, same as on Windows)
constexpr int kHdrNumBones = 0x9C, kHdrBoneIndex = 0xA0, kBoneStride = 0xD8;
constexpr int kMaxBones = 256;
constexpr int kStudioShadowDepth = 0x40000000;

struct Mat34 { float m[3][4]; };
struct V3 { float x, y, z; };

using ShouldDrawFn = bool (*)(void *ent);
using SetupBonesFn = bool (*)(void *ent, Mat34 *out, int maxBones, int mask, float time);
using DrawModelFn = int (*)(void *ent, int flags, const void *instance);
using GetAnglesFn = const float *(*)(void *rend);

struct Settings
{
    bool enabled = true, strict = true, debug = true;
    float back = -4.0f, side = 1.0f, hipBack = 12.0f, crouchHipBack = 14.0f, hipUp = 8.0f;
} g_cfg;

char *g_client = nullptr;
ShouldDrawFn o_ShouldDraw, o_RendShouldDraw;
SetupBonesFn o_SetupBones, o_RendSetupBones;
DrawModelFn o_DrawModel, o_RendDrawModel;

std::atomic<bool> g_fpActive{ false };
std::atomic<float> g_lastBoneTime{ 0.0f };
std::atomic<long> c_shouldDraw{ 0 }, c_forced{ 0 }, c_draw{ 0 }, c_edited{ 0 };

void Log(const std::string &text) { Platform::Print("[fplegs] {}\n", text); }

template<typename T> T &Field(void *base, uintptr_t offset) { return *reinterpret_cast<T *>(static_cast<char *>(base) + offset); }
char *LocalPlayer() { return Field<char *>(g_client, kLocalPlayer); }

// ---- skeleton ---------------------------------------------------------------

enum Tag : uint8_t { kBody, kThigh, kCalf, kFoot };

struct Rig
{
    const char *hdr = nullptr;
    int num = 0, legsAnchor = 0, shadowAnchor = 0;
    int thigh[2]{ -1, -1 }, calf[2]{ -1, -1 }, foot[2]{ -1, -1 };
    bool legs = false;
    std::vector<uint8_t> tag, side, hideLegsView, hideShadow;
};

bool BuildRig(const char *sh, Rig &rig)
{
    int num = *reinterpret_cast<const int *>(sh + kHdrNumBones);
    int idx = *reinterpret_cast<const int *>(sh + kHdrBoneIndex);
    rig = Rig{};
    rig.hdr = sh;
    if (num <= 0 || num > kMaxBones || idx <= 0)
        return false;

    rig.num = num;
    rig.tag.assign(num, kBody);
    rig.side.assign(num, 0);
    rig.hideLegsView.assign(num, 0);
    rig.hideShadow.assign(num, 0);
    static const char *const names[3][2]{ { "leg_upper_L", "leg_upper_R" }, { "leg_lower_L", "leg_lower_R" }, { "ankle_L", "ankle_R" } };
    int pelvis = -1;

    for (int i = 0; i < num; i++) // parents are stored before their children
    {
        const char *bone = sh + idx + i * kBoneStride;
        const char *name = bone + *reinterpret_cast<const int *>(bone);
        int parent = *reinterpret_cast<const int *>(bone + 4);
        if (parent >= 0 && parent < i)
        {
            rig.tag[i] = rig.tag[parent];
            rig.side[i] = rig.side[parent];
            rig.hideLegsView[i] = rig.hideLegsView[parent];
            rig.hideShadow[i] = rig.hideShadow[parent];
        }
        if (!strcasecmp(name, "pelvis"))
            pelvis = i;
        if (!strcasecmp(name, "spine_0"))
            rig.hideLegsView[i] = 1;
        if (!strcasecmp(name, "neck_0"))
        {
            rig.hideShadow[i] = 1;
            rig.shadowAnchor = std::max(parent, 0);
        }
        for (int seg = 0; seg < 3; seg++)
        {
            for (int sd = 0; sd < 2; sd++)
            {
                if (!strcasecmp(name, names[seg][sd]))
                {
                    rig.tag[i] = static_cast<uint8_t>(kThigh + seg);
                    rig.side[i] = static_cast<uint8_t>(sd);
                    (seg == 0 ? rig.thigh : seg == 1 ? rig.calf : rig.foot)[sd] = i;
                }
            }
        }
    }

    rig.legsAnchor = std::max(pelvis, 0);
    rig.legs = true;
    for (int sd = 0; sd < 2; sd++)
        if (rig.thigh[sd] < 0 || rig.calf[sd] < 0 || rig.foot[sd] < 0)
            rig.legs = false;
    return pelvis >= 0;
}

// ---- bone math (as in fplegs.cpp) -------------------------------------------

V3 Sub(V3 a, V3 b) { return { a.x - b.x, a.y - b.y, a.z - b.z }; }
V3 Add(V3 a, V3 b) { return { a.x + b.x, a.y + b.y, a.z + b.z }; }
V3 Mul(V3 a, float k) { return { a.x * k, a.y * k, a.z * k }; }
float Dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 Cross(V3 a, V3 b) { return { a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x }; }
float Len(V3 a) { return std::sqrt(Dot(a, a)); }
V3 Norm(V3 a) { float l = Len(a); return l > 1e-6f ? Mul(a, 1.0f / l) : V3{ 0, 0, 1 }; }
V3 Pos(const Mat34 &m) { return { m.m[0][3], m.m[1][3], m.m[2][3] }; }

// rotation taking unit vector a onto unit vector b
void RotBetween(V3 a, V3 b, float R[3][3])
{
    V3 v = Cross(a, b);
    float c = Dot(a, b);
    float k = c > -0.999f ? 1.0f / (1.0f + c) : 0.0f;
    float out[3][3] = {
        { c + k * v.x * v.x, k * v.x * v.y - v.z, k * v.x * v.z + v.y },
        { k * v.y * v.x + v.z, c + k * v.y * v.y, k * v.y * v.z - v.x },
        { k * v.z * v.x - v.y, k * v.z * v.y + v.x, c + k * v.z * v.z },
    };
    std::memcpy(R, out, sizeof(out));
}

void RotateBone(Mat34 &m, const float R[3][3], V3 pivotOld, V3 pivotNew)
{
    Mat34 o = m;
    for (int r = 0; r < 3; r++)
        for (int c = 0; c < 3; c++)
            m.m[r][c] = R[r][0] * o.m[0][c] + R[r][1] * o.m[1][c] + R[r][2] * o.m[2][c];
    V3 p = Sub(Pos(o), pivotOld);
    m.m[0][3] = pivotNew.x + R[0][0] * p.x + R[0][1] * p.y + R[0][2] * p.z;
    m.m[1][3] = pivotNew.y + R[1][0] * p.x + R[1][1] * p.y + R[1][2] * p.z;
    m.m[2][3] = pivotNew.z + R[2][0] * p.x + R[2][1] * p.y + R[2][2] * p.z;
}

// Move the hips back but keep the feet planted (two-bone leg IK).
void ApplyHipBack(const Rig &rig, Mat34 *m, int n, V3 fwd, float duck, float weight)
{
    if (!rig.legs || weight <= 0.001f)
        return;
    float hipBack = g_cfg.hipBack + (g_cfg.crouchHipBack - g_cfg.hipBack) * duck;
    V3 d{ -fwd.x * hipBack * weight, -fwd.y * hipBack * weight, g_cfg.hipUp * (1.0f - duck) * weight };
    Mat34 orig[kMaxBones];
    std::memcpy(orig, m, sizeof(Mat34) * n);

    for (int i = 0; i < n; i++)
        if (rig.tag[i] == kBody) { m[i].m[0][3] += d.x; m[i].m[1][3] += d.y; m[i].m[2][3] += d.z; }

    for (int sd = 0; sd < 2; sd++)
    {
        int ti = rig.thigh[sd], ci = rig.calf[sd], fi = rig.foot[sd];
        if (ti >= n || ci >= n || fi >= n)
            continue;
        V3 H = Pos(orig[ti]), K = Pos(orig[ci]), A = Pos(orig[fi]);
        V3 H2 = Add(H, d);
        float L1 = Len(Sub(K, H)), L2 = Len(Sub(A, K));
        V3 toA = Sub(A, H2);
        float dist = Len(toA);
        V3 u = Norm(toA);
        float maxd = (L1 + L2) * 0.999f;
        V3 A2 = A;
        if (dist > maxd && g_cfg.hipUp > 0.0f) // stretch up to 25% so the foot stays down
        {
            float stretch = std::min(dist / maxd, 1.25f);
            L1 *= stretch; L2 *= stretch; maxd *= stretch;
        }
        if (dist > maxd) { dist = maxd; A2 = Add(H2, Mul(u, dist)); }
        float a = (L1 * L1 - L2 * L2 + dist * dist) / (2.0f * dist);
        float h = std::sqrt(std::max(L1 * L1 - a * a, 0.0f));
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
        for (int i = 0; i < n; i++)
        {
            if (rig.side[i] != sd)
                continue;
            switch (rig.tag[i])
            {
            case kThigh: m[i] = orig[i]; RotateBone(m[i], R1, H, H2); break;
            case kCalf:  m[i] = orig[i]; RotateBone(m[i], R2, K, K2); break;
            case kFoot:  m[i] = orig[i]; m[i].m[0][3] += footMove.x; m[i].m[1][3] += footMove.y; m[i].m[2][3] += footMove.z; break;
            }
        }
    }
}

// What the draw in progress on this thread does to the bones.
struct Edit
{
    const Rig *rig = nullptr;
    bool shadow = false;
    float yaw = 0.0f, duck = 0.0f, weight = 1.0f;
};
thread_local Edit t_edit;

bool AlreadyEdited(const Rig &rig, const Mat34 *m, int n, bool shadow)
{
    const std::vector<uint8_t> &hidden = shadow ? rig.hideShadow : rig.hideLegsView;
    for (int i = 0; i < n; i++)
    {
        if (!hidden[i])
            continue;
        for (int r = 0; r < 3; r++)
            for (int c = 0; c < 3; c++)
                if (m[i].m[r][c] != 0.0f)
                    return false;
        return true;
    }
    return false;
}

void ApplyEdits(const Edit &edit, Mat34 *m, int n)
{
    const Rig &rig = *edit.rig;
    n = std::min(n, rig.num);
    if (n <= 0 || AlreadyEdited(rig, m, n, edit.shadow))
        return;

    if (!edit.shadow)
    {
        float yaw = edit.yaw * 3.14159265f / 180.0f;
        V3 fwd{ std::cos(yaw), std::sin(yaw), 0.0f };
        V3 right{ fwd.y, -fwd.x, 0.0f };
        ApplyHipBack(rig, m, n, fwd, edit.duck, edit.weight);
        V3 shift = Add(Mul(fwd, -g_cfg.back), Mul(right, g_cfg.side));
        for (int i = 0; i < n; i++) { m[i].m[0][3] += shift.x; m[i].m[1][3] += shift.y; }
    }

    const std::vector<uint8_t> &hidden = edit.shadow ? rig.hideShadow : rig.hideLegsView;
    int anchor = edit.shadow ? rig.shadowAnchor : rig.legsAnchor;
    V3 at = Pos(m[anchor < n ? anchor : 0]);
    for (int i = 0; i < n; i++)
    {
        if (!hidden[i])
            continue;
        m[i] = Mat34{};
        m[i].m[0][3] = at.x; m[i].m[1][3] = at.y; m[i].m[2][3] = at.z;
    }
}

// ---- hooks ------------------------------------------------------------------

bool DecideShouldDraw(void *ent, bool result, const void *caller)
{
    if (ent != LocalPlayer())
        return result;
    c_shouldDraw++;
    // the game already draws us (third person, death camera): leave it alone
    bool active = g_cfg.enabled && !result && Field<uint8_t>(ent, kOffLifeState) == 0;
    g_fpActive = active;
    if (!active)
        return result;
    // Strict: only the visibility update hears "yes", so the gun, gloves and muzzle
    // flash keep behaving as in first person.
    if (g_cfg.strict && caller != g_client + kVisibilityReturn)
        return result;
    c_forced++;
    return true;
}

bool hkShouldDraw(void *ent)
{
    return DecideShouldDraw(ent, o_ShouldDraw(ent), __builtin_return_address(0));
}

bool hkRendShouldDraw(void *rend)
{
    return DecideShouldDraw(static_cast<char *>(rend) - 8, o_RendShouldDraw(rend), __builtin_return_address(0));
}

void AfterSetupBones(void *ent, Mat34 *out, int maxBones, float time, bool ok)
{
    if (ent != LocalPlayer())
        return;
    if (time > g_lastBoneTime.load())
        g_lastBoneTime = time;
    if (ok && out && t_edit.rig)
        ApplyEdits(t_edit, out, maxBones);
}

bool hkSetupBones(void *ent, Mat34 *out, int maxBones, int mask, float time)
{
    bool ok = o_SetupBones(ent, out, maxBones, mask, time);
    AfterSetupBones(ent, out, maxBones, time, ok);
    return ok;
}

bool hkRendSetupBones(void *rend, Mat34 *out, int maxBones, int mask, float time)
{
    bool ok = o_RendSetupBones(rend, out, maxBones, mask, time);
    AfterSetupBones(static_cast<char *>(rend) - 8, out, maxBones, time, ok);
    return ok;
}

const Rig *RigFor(void *ent)
{
    thread_local Rig rig;
    thread_local bool usable = false;
    char *studio = Field<char *>(ent, kOffStudioHdr);
    const char *sh = studio ? *reinterpret_cast<const char **>(studio) : nullptr;
    if (!sh)
        return nullptr;
    if (rig.hdr != sh || rig.num != *reinterpret_cast<const int *>(sh + kHdrNumBones))
        usable = BuildRig(sh, rig);
    return usable ? &rig : nullptr;
}

// Draw with an edited copy of the bone cache, then put the real bones back.
int DrawPlayer(void *ent, int flags, const void *instance, void *self, DrawModelFn original)
{
    // nested calls (the other table's hook) go straight through
    if (ent != LocalPlayer() || !g_fpActive || t_edit.rig)
        return original(self, flags, instance);
    c_draw++;

    uint32_t &visFlags = Field<uint32_t>(ent, kOffVisFlags);
    uint32_t savedVis = visFlags;
    visFlags = savedVis | 1;

    const Rig *rig = RigFor(ent);
    Mat34 saved[kMaxBones];
    Mat34 *cache = nullptr;
    int n = 0;
    Edit edit;
    if (rig)
    {
        // build every bone from the real skeleton first
        if (g_lastBoneTime.load() > 0.0f)
            o_SetupBones(ent, nullptr, kMaxBones, 0x0007FF00, g_lastBoneTime.load());
        cache = Field<Mat34 *>(ent, kOffBoneCache);
        n = std::min({ rig->num, Field<int>(ent, kOffBoneCount), kMaxBones });
    }
    if (cache && n > 0)
    {
        void *rend = static_cast<char *>(ent) + 8;
        void **rendVt = *reinterpret_cast<void ***>(rend);
        const float *angles = reinterpret_cast<GetAnglesFn>(rendVt[kRendGetRenderAngles])(rend);
        static float blend = 1.0f; // the hip offset fades out in the air
        static auto last = std::chrono::steady_clock::now();
        auto now = std::chrono::steady_clock::now();
        float dt = std::chrono::duration<float>(now - last).count();
        last = now;
        bool onGround = (Field<uint32_t>(ent, kOffFlags) & 1) != 0;
        blend += ((onGround ? 1.0f : 0.0f) - blend) * std::min(1.0f, dt / 0.12f);

        edit.rig = rig;
        edit.shadow = (flags & kStudioShadowDepth) != 0;
        edit.yaw = angles ? angles[1] : 0.0f;
        edit.duck = std::clamp(Field<float>(ent, kOffDuckAmount), 0.0f, 1.0f);
        edit.weight = blend;

        std::memcpy(saved, cache, sizeof(Mat34) * n);
        ApplyEdits(edit, cache, n);
        t_edit = edit;
        c_edited++;
    }

    int result = original(self, flags, instance);

    if (t_edit.rig)
    {
        t_edit = Edit{};
        std::memcpy(cache, saved, sizeof(Mat34) * n);
    }
    visFlags = (visFlags & ~1u) | (savedVis & 1);
    return result;
}

int hkDrawModel(void *ent, int flags, const void *instance)
{
    return DrawPlayer(ent, flags, instance, ent, o_DrawModel);
}

int hkRendDrawModel(void *rend, int flags, const void *instance)
{
    return DrawPlayer(static_cast<char *>(rend) - 8, flags, instance, rend, o_RendDrawModel);
}

// ---- install ----------------------------------------------------------------

void **Slot(const SlotInfo &s) { return reinterpret_cast<void **>(g_client + s.vt) + s.index; }

bool Matches()
{
    for (const SlotInfo *s : { &kShouldDraw, &kSetupBones, &kDrawModel, &kRendShouldDraw, &kRendSetupBones, &kRendDrawModel })
        if (*Slot(*s) != g_client + s->expected)
            return false;
    static const uint8_t call[]{ 0xff, 0x90, 0xa8, 0x04, 0x00, 0x00 };
    return std::memcmp(g_client + kVisibilityCall, call, sizeof(call)) == 0;
}

template<typename Fn>
bool Hook(const SlotInfo &s, Fn hook, Fn &original)
{
    void **slot = Slot(s);
    uintptr_t page = reinterpret_cast<uintptr_t>(slot) & ~static_cast<uintptr_t>(sysconf(_SC_PAGESIZE) - 1);
    if (mprotect(reinterpret_cast<void *>(page), sysconf(_SC_PAGESIZE), PROT_READ | PROT_WRITE))
        return false;
    original = reinterpret_cast<Fn>(*slot);
    *slot = reinterpret_cast<void *>(hook);
    mprotect(reinterpret_cast<void *>(page), sysconf(_SC_PAGESIZE), PROT_READ);
    return true;
}

bool Install()
{
    return Hook(kSetupBones, &hkSetupBones, o_SetupBones)
        && Hook(kRendSetupBones, &hkRendSetupBones, o_RendSetupBones)
        && Hook(kDrawModel, &hkDrawModel, o_DrawModel)
        && Hook(kRendDrawModel, &hkRendDrawModel, o_RendDrawModel)
        && Hook(kShouldDraw, &hkShouldDraw, o_ShouldDraw)
        && Hook(kRendShouldDraw, &hkRendShouldDraw, o_RendShouldDraw);
}

void LoadSettings()
{
    for (const auto &[key, value] : GetConfig().m_fpLegsOverrides)
    {
        float f = std::strtof(value.c_str(), nullptr);
        if (key == "enable") g_cfg.enabled = f != 0;
        else if (key == "back") g_cfg.back = f;
        else if (key == "side") g_cfg.side = f;
        else if (key == "hip_back") g_cfg.hipBack = f;
        else if (key == "crouch_hip_back") g_cfg.crouchHipBack = f;
        else if (key == "hip_up") g_cfg.hipUp = f;
        else if (key == "strict_shoulddraw") g_cfg.strict = f != 0;
        else if (key == "debug") g_cfg.debug = f != 0;
    }
}

int FindClient(dl_phdr_info *info, size_t, void *)
{
    const char *name = info->dlpi_name;
    if (name && (strstr(name, "client_panorama_client.so")))
    {
        g_client = reinterpret_cast<char *>(info->dlpi_addr);
        return 1;
    }
    return 0;
}

void Worker()
{
    Log("linux build 1, waiting for client_panorama_client.so...");
    while (!dl_iterate_phdr(FindClient, nullptr))
        std::this_thread::sleep_for(std::chrono::milliseconds(200));

    for (int i = 0; !Matches(); i++)
    {
        if (i == 150)
        {
            Log("this client_panorama_client.so is a different build. Nothing was changed.");
            return;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    }

    if (!Install())
    {
        Log("could not write the vtables.");
        return;
    }
    Log("hooks installed. Legs appear from your next spawn.");

    long lastSeen = 0;
    while (g_cfg.debug)
    {
        std::this_thread::sleep_for(std::chrono::seconds(10));
        if (c_shouldDraw != lastSeen)
        {
            lastSeen = c_shouldDraw;
            Log("status: shoulddraw=" + std::to_string(c_shouldDraw.load()) + " forced=" + std::to_string(c_forced.load())
                + " draws=" + std::to_string(c_draw.load()) + " edited=" + std::to_string(c_edited.load())
                + " firstperson=" + std::to_string(g_fpActive.load()));
        }
    }
}

} // namespace

void FpLegsStart()
{
    if (!GetConfig().m_fpLegsEnabled)
        return;
    LoadSettings();
    std::thread(Worker).detach();
}

void FpLegsTick() {}

#endif
