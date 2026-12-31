// CS2 lower-body animation playback for fplegs. Picks and blends the CS2 clips from the
// player's movement, then writes the result onto the CS:GO bones. CS2 and CS:GO share the
// leg bone names, lengths and local axes, so no retargeting is needed.
// Plain C++ (no Windows or game headers).
#pragma once

#include "fplegs_cs2anim_data.h"
#include "fplegs_cs2chute_data.h"
#include "fplegs_cs2move_data.h"
#include <cmath>
#include <cstring>

namespace Cs2Anim {

constexpr int kNumDriven = 9; // order of the quaternions in a frame
constexpr const char *kBoneNames[kNumDriven] = { "pelvis",
    "leg_upper_L", "leg_lower_L", "ankle_L", "ball_L",
    "leg_upper_R", "leg_lower_R", "ankle_R", "ball_R" };

struct Pose { float v[kFrameFloats]; };

struct Input {
    float forward, left, up; // velocity in body space, units/s
    float duck;              // 0..1
    bool  onGround;
    float dt;                // seconds since the last call
    bool  ladder = false;    // climbing: play CS2's ladder cycle
    float ladderAngle = 0;   // where the ladder is relative to the view, radians (+ = left)
    float ladderStride = 64; // height climbed per step cycle
    bool  walking = false;   // holding walk (m_bIsWalking)
    bool  parachute = true;  // allow the parachute clips
    int   action = 0;        // 0 = none, 1 = planting, 2 = defusing
    float turn = 0;          // how fast the legs are stepping round on the spot, deg/s (+ = left)
};

struct State {
    bool  init = false;
    bool  running = false;        // CS2's walk/run state
    float runBlend = 0;           // 0 = walk, 1 = run
    float forward = 0, left = 0;  // smoothed velocity
    float phase = 0;              // position in the walk/run cycle, 0..1
    float turnBlend = 0, turnPhase = 0, turnSide = 1;
    float climbPhase = 0;
    int   action = 0;                 // the last action played
    float actionTime = 0, actionBlend = 0;
    float ground = 1;             // 0 = air pose, 1 = ground pose
    float airTime = 0, airShown = 0, landTime = 10, fallSpeed = 0, landSpeed = 0;
    float weight = 1;             // 0 = leave CS:GO's own legs
    float vertical = 0, chuteTime = 0, chute = 0; // parachute detection and blend, 0..1
    float chutePhase = 0, chuteSide = 0, chuteLean = 0; // loop position, direction 0..8, how far from centre
    float chuteAngle = 0;
};

inline float Saturate(float x) { return x < 0 ? 0 : x > 1 ? 1 : x; }

inline void Normalize(Pose &p)
{
    for (int b = 0; b < kNumDriven; ++b) {
        float *q = p.v + 3 + b * 4;
        float l = std::sqrt(q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3]);
        if (l > 1e-6f) for (int i = 0; i < 4; ++i) q[i] /= l;
    }
}

// a = lerp(a, b, t), taking the short way round for every quaternion
inline void Blend(Pose &a, const float *b, float t)
{
    if (t <= 0) return;
    for (int i = 0; i < 3; ++i) a.v[i] += (b[i] - a.v[i]) * t;
    for (int n = 0; n < kNumDriven; ++n) {
        int o = 3 + n * 4;
        float d = a.v[o] * b[o] + a.v[o + 1] * b[o + 1] + a.v[o + 2] * b[o + 2] + a.v[o + 3] * b[o + 3];
        float s = d < 0 ? -1.0f : 1.0f;
        for (int i = o; i < o + 4; ++i) a.v[i] += (b[i] * s - a.v[i]) * t;
    }
    Normalize(a);
}

// u is 0..1 over the clip
inline Pose Sample(int clip, float u, bool loop)
{
    const Clip &c = kClips[clip];
    float x = loop ? (u - std::floor(u)) * c.frames : Saturate(u) * (c.frames - 1);
    int i = static_cast<int>(x);
    float f = x - i;
    int a = i % c.frames, b = loop ? (i + 1) % c.frames : (i + 1 < c.frames ? i + 1 : a);
    Pose p;
    std::memcpy(p.v, kFrames[c.first + a], sizeof(p.v));
    Blend(p, kFrames[c.first + b], f);
    return p;
}

// Blend the two clips nearest to the movement direction. dirs clips, counter-clockwise from forward.
inline Pose Directional(int base, int dirs, float angle, float phase, float &stride)
{
    float x = angle / (2.0f * 3.14159265f) * dirs;
    x -= std::floor(x / dirs) * dirs;
    int i = static_cast<int>(x) % dirs, j = (i + 1) % dirs;
    float f = x - std::floor(x);
    Pose p = Sample(base + i, phase, true);
    Pose q = Sample(base + j, phase, true);
    Blend(p, q.v, f);
    stride = kClips[base + i].stride * (1 - f) + kClips[base + j].stride * f;
    return p;
}

// The frames of one parachute clip around the loop position.
inline void ChuteFrame(const State &s, int clip, int &a, int &b, float &f)
{
    float x = s.chutePhase * kChuteFrames;
    int i = static_cast<int>(x) % kChuteFrames;
    f = x - std::floor(x);
    a = clip * kChuteFrames + i;
    b = clip * kChuteFrames + (i + 1) % kChuteFrames;
}

// The two directional clips (1..8, counter-clockwise from forward) nearest the movement.
inline void ChuteDirections(const State &s, int &first, int &second, float &f)
{
    float x = s.chuteAngle / 6.2831853f * 8.0f;
    x -= std::floor(x / 8.0f) * 8.0f;
    int i = static_cast<int>(x) % 8;
    f = x - std::floor(x);
    first = 1 + i;
    second = 1 + (i + 1) % 8;
}

inline Pose ChuteLegs(const State &s)
{
    auto sample = [&s](int clip) {
        int a, b; float f;
        ChuteFrame(s, clip, a, b, f);
        Pose p;
        std::memcpy(p.v, kChuteLegs[a], sizeof(p.v));
        Blend(p, kChuteLegs[b], f);
        return p;
    };
    int first, second; float f;
    ChuteDirections(s, first, second, f);
    Pose dir = sample(first);
    Blend(dir, sample(second).v, f);
    Pose out = sample(0);
    Blend(out, dir.v, s.chuteLean);
    return out;
}

// out = lerp(out, q, t) for one quaternion, the short way round, normalised
inline void BlendQuat(float *out, const float *q, float t)
{
    float d = out[0] * q[0] + out[1] * q[1] + out[2] * q[2] + out[3] * q[3];
    float sign = d < 0 ? -1.0f : 1.0f, len = 0;
    for (int i = 0; i < 4; ++i) { out[i] += (q[i] * sign - out[i]) * t; len += out[i] * out[i]; }
    len = std::sqrt(len);
    if (len > 1e-6f) for (int i = 0; i < 4; ++i) out[i] /= len;
}

// Model-space rotation of upper-body bone 'bone' (index into kUpperNames) under the parachute.
inline void ChuteUpper(const State &s, int bone, float out[4])
{
    auto sample = [&s, bone](int clip, float q[4]) {
        int a, b; float f;
        ChuteFrame(s, clip, a, b, f);
        std::memcpy(q, kChuteUpper[a] + bone * 4, sizeof(float) * 4);
        BlendQuat(q, kChuteUpper[b] + bone * 4, f);
    };
    int first, second; float f;
    ChuteDirections(s, first, second, f);
    float dir[4], other[4];
    sample(first, dir);
    sample(second, other);
    BlendQuat(dir, other, f);
    sample(0, out);
    BlendQuat(out, dir, s.chuteLean);
}

// CS2 blends its walk and run clips over a square: idle in the middle, the eight clips on the
// edge at +-reach (150 for run, 100 for walk). x = leftwards speed, y = forward speed.
// stride is the distance one cycle covers at this blend.
inline Pose Square(int base, float reach, float x, float y, float phase, float &stride)
{
    float ax = std::fabs(x) / reach, ay = std::fabs(y) / reach;
    float m = ax > ay ? ax : ay;
    if (m > 1.0f) { ax /= m; ay /= m; m = 1.0f; } // faster than the clips: same shape, quicker cycle
    float lo = ax < ay ? ax : ay;
    // clips are counter-clockwise from forward: n nw w sw s se e ne
    int side = ax > ay ? (x > 0 ? 2 : 6) : (y >= 0 ? 0 : 4);
    int corner = y >= 0 ? (x > 0 ? 1 : 7) : (x > 0 ? 3 : 5);
    float wIdle = 1.0f - m, wSide = m - lo, wCorner = lo;

    Pose p = Sample(kIdle, 0, false);
    float total = wIdle;
    if (wSide > 0.0f) {
        total += wSide;
        Pose q = Sample(base + side, phase, true);
        Blend(p, q.v, wSide / total);
    }
    if (wCorner > 0.0f) {
        total += wCorner;
        Pose q = Sample(base + corner, phase, true);
        Blend(p, q.v, wCorner / total);
    }
    stride = wSide * kClips[base + side].stride + wCorner * kClips[base + corner].stride * 1.41421356f;
    return p;
}

// CS2's crouch blend: four clips at 45 units/s, crouched idle in the middle.
inline Pose Diamond(float x, float y, float phase, float &stride)
{
    constexpr float kReach = 45.0f;
    float ax = std::fabs(x) / kReach, ay = std::fabs(y) / kReach;
    if (ax + ay > 1.0f) { float k = 1.0f / (ax + ay); ax *= k; ay *= k; }
    int side = x > 0 ? 1 : 3, front = y >= 0 ? 0 : 2;
    Pose p = Sample(kCrouchIdle, 0, false);
    float total = 1.0f - ax - ay;
    if (ay > 0.0f) {
        total += ay;
        Pose q = Sample(kCrouchWalk + front, phase, true);
        Blend(p, q.v, ay / total);
    }
    if (ax > 0.0f) {
        total += ax;
        Pose q = Sample(kCrouchWalk + side, phase, true);
        Blend(p, q.v, ax / total);
    }
    stride = ay * kClips[kCrouchWalk + front].stride + ax * kClips[kCrouchWalk + side].stride;
    return p;
}

inline Pose SampleMove(int clip, float seconds)
{
    const MoveClip &c = kMoveClips[clip];
    float x = Saturate(seconds / c.seconds) * (c.frames - 1);
    int i = static_cast<int>(x);
    int j = i + 1 < c.frames ? i + 1 : i;
    Pose p;
    std::memcpy(p.v, kMoveFrames[c.first + i], sizeof(p.v));
    Blend(p, kMoveFrames[c.first + j], x - i);
    return p;
}

// CS2's jump blend: standing still, forward, left, back, right, at 350 units/s.
inline Pose Air(int base, float x, float y, float seconds)
{
    constexpr float kReach = 350.0f;
    float ax = std::fabs(x) / kReach, ay = std::fabs(y) / kReach;
    if (ax + ay > 1.0f) { float k = 1.0f / (ax + ay); ax *= k; ay *= k; }
    Pose p = SampleMove(base, seconds);
    float total = 1.0f - ax - ay;
    if (ay > 0.0f) {
        total += ay;
        Pose q = SampleMove(base + (y >= 0 ? 1 : 3), seconds);
        Blend(p, q.v, ay / total);
    }
    if (ax > 0.0f) {
        total += ax;
        Pose q = SampleMove(base + (x > 0 ? 2 : 4), seconds);
        Blend(p, q.v, ax / total);
    }
    return p;
}

inline Pose Update(State &s, const Input &in)
{
    float dt = in.dt > 0.1f ? 0.1f : in.dt;
    if (!s.init) {
        s = State{};
        s.init = true;
        s.forward = in.forward; s.left = in.left;
        s.ground = in.onGround ? 1.0f : 0.0f;
    }
    float k = 1.0f - std::exp(-dt / 0.08f);
    s.forward += (in.forward - s.forward) * k;
    s.left += (in.left - s.left) * k;
    float speed = std::sqrt(s.forward * s.forward + s.left * s.left);
    float angle = std::atan2(s.left, s.forward);

    // ground / air bookkeeping
    if (in.onGround) {
        if (s.airTime > 0.15f) { s.landTime = 0; s.landSpeed = s.fallSpeed; }
        else s.landTime += dt;
        s.airTime = 0; s.fallSpeed = 0;
    } else {
        s.airTime += dt;
        s.airShown = s.airTime; // kept after touchdown, while the air pose fades out
        s.landTime = 10;
        if (-in.up > s.fallSpeed) s.fallSpeed = -in.up;
    }
    float step = dt / 0.1f;
    s.ground += (in.onGround ? 1.0f : -1.0f) * step;
    s.ground = Saturate(s.ground);
    // Always the CS2 pose. Handing noclip back to CS:GO's legs broke them, and guessing
    // from vertical acceleration also caught parachutes and water.
    s.weight = 1.0f;

    if (in.ladder) { // driven by height climbed, so it holds still when you do and reverses going down
        s.climbPhase += in.up * dt / (in.ladderStride > 1.0f ? in.ladderStride : 1.0f);
        s.climbPhase -= std::floor(s.climbPhase);
        s.airTime = 0; s.fallSpeed = 0; s.weight = 1; s.landTime = 10; s.ground = 1;
        float unused; // eight clips, 45 degrees apart
        return Directional(kLadder, 8, in.ladderAngle, s.climbPhase, unused);
    }

    // Under a parachute: falling fast, but not speeding up the way gravity would make you.
    // The speed is smoothed because it comes from the render origin and is noisy.
    {
        float before = s.vertical;
        s.vertical += (in.up - s.vertical) * (1.0f - std::exp(-dt / 0.1f));
        bool gliding = in.parachute && !in.onGround && s.vertical < -100.0f
            && dt > 0.001f && std::fabs(s.vertical - before) / dt < 250.0f;
        s.chuteTime = gliding ? (s.chuteTime + dt > 0.5f ? 0.5f : s.chuteTime + dt)
                              : (s.chuteTime - dt > 0.0f ? s.chuteTime - dt : 0.0f);
        bool open = !in.onGround && s.chuteTime > 0.3f;
        s.chute = Saturate(s.chute + (open ? dt / 0.35f : -dt / 0.15f));
        s.chutePhase += dt / kChuteSeconds;
        s.chutePhase -= std::floor(s.chutePhase);
        s.chuteLean += (Saturate(speed / 200.0f) - s.chuteLean) * (1.0f - std::exp(-dt / 0.2f));
        if (speed > 20.0f) // turn the short way round the eight directions
            s.chuteAngle += std::remainder(angle - s.chuteAngle, 6.2831853f) * (1.0f - std::exp(-dt / 0.2f));
    }

    float duck = Saturate(in.duck);
    float moving = Saturate((speed - 5.0f) / 60.0f);

    // CS2's walk/run rule, with its 0.1 s cross-fade: walk turns into run above 125 units/s
    // unless walk is held; run goes back to walk when walk is held and you are down to 150.
    if (speed < 5.0f) s.running = false;
    else if (!s.running) s.running = speed > 125.0f && !in.walking;
    else if (in.walking && speed <= 150.0f) s.running = false;
    s.runBlend = Saturate(s.runBlend + (s.running ? dt : -dt) / 0.1f);

    float walkStride, runStride, crouchStride;
    Pose walk = Square(kWalk, 100.0f, s.left, s.forward, s.phase, walkStride);
    Pose run = Square(kRun, 150.0f, s.left, s.forward, s.phase, runStride);
    Pose crouch = Diamond(s.left, s.forward, s.phase, crouchStride);
    Pose stand = walk;
    Blend(stand, run.v, s.runBlend);
    Blend(stand, crouch.v, duck);

    // turning on the spot: mix in a bit of CS2's side step so the feet lift as they come round
    float wantTurn = Saturate(std::fabs(in.turn) / 150.0f) * (1.0f - moving);
    s.turnBlend += (wantTurn - s.turnBlend) * (1.0f - std::exp(-dt / 0.07f));
    if (std::fabs(in.turn) > 1.0f) {
        s.turnSide = in.turn > 0 ? 1.0f : -1.0f;
        s.turnPhase += std::fabs(in.turn) * dt / 180.0f;
        s.turnPhase -= std::floor(s.turnPhase);
    }
    if (s.turnBlend > 0.001f) {
        int side = s.turnSide > 0 ? 2 : 6; // walk left / right
        Pose step = Sample(kWalk + side, s.turnPhase, true);
        Pose low = Sample(kCrouchWalk + (s.turnSide > 0 ? 1 : 3), s.turnPhase, true);
        Blend(step, low.v, duck);
        Blend(stand, step.v, 0.35f * s.turnBlend);
    }

    // advance the cycle by distance travelled, so the feet don't slide
    float stride = walkStride + (runStride - walkStride) * s.runBlend;
    stride += (crouchStride - stride) * duck;
    if (s.ground > 0.5f && speed > 5.0f && stride > 1.0f) {
        s.phase += speed * dt / stride;
        s.phase -= std::floor(s.phase);
    }

    // landing dip, standing or crouched, mostly when not running out of it
    if (s.landTime < 1.6f) {
        bool heavy = s.landSpeed > 450.0f;
        const MoveClip &low = kMoveClips[heavy ? kLandHeavyDuck : kLandLightDuck];
        float len = heavy ? 1.55f : 0.75f;
        len += (low.seconds - len) * duck;
        float u = s.landTime / len;
        if (u < 1.0f) {
            float w = Saturate(s.landTime / 0.06f) * Saturate((1.0f - u) / 0.3f);
            w *= 1.0f - 0.75f * moving;
            Pose land = Sample(heavy ? kLandHeavy : kLandLight, u, false);
            Pose lowPose = SampleMove(heavy ? kLandHeavyDuck : kLandLightDuck, u * low.seconds);
            Blend(land, lowPose.v, duck);
            Blend(stand, land.v, w);
        }
    }

    // air
    if (s.ground < 1.0f) {
        Pose air = Air(kAirStand, s.left, s.forward, s.airShown);
        Pose tuck = Air(kAirDuck, s.left, s.forward, s.airShown);
        Blend(air, tuck.v, duck);
        Blend(stand, air.v, 1.0f - s.ground);
    }

    if (s.chute > 0.0f) Blend(stand, ChuteLegs(s).v, s.chute);

    // planting / defusing, faded in and out over whatever the legs were doing
    if (in.action != 0) {
        if (in.action != s.action) { s.action = in.action; s.actionTime = 0; }
        else s.actionTime += dt;
        s.actionBlend = Saturate(s.actionBlend + dt / 0.2f);
    } else {
        s.actionBlend = Saturate(s.actionBlend - dt / 0.25f);
        if (s.actionBlend <= 0.0f) s.action = 0;
    }
    if (s.actionBlend > 0.0f) {
        Pose act;
        if (s.action == 1) {
            act = Sample(kPlant, s.actionTime / 3.3f, false);
        } else {
            act = Sample(kDefuse, s.actionTime / 2.0f, true);
            Pose low = Sample(kDefuseCrouch, s.actionTime / 2.0f, true);
            Blend(act, low.v, duck);
        }
        Blend(stand, act.v, s.actionBlend);
    }
    return stand;
}

inline void QuatToMatrix(const float *q, float R[3][3])
{
    float x = q[0], y = q[1], z = q[2], w = q[3];
    R[0][0] = 1 - 2 * (y * y + z * z); R[0][1] = 2 * (x * y - z * w);     R[0][2] = 2 * (x * z + y * w);
    R[1][0] = 2 * (x * y + z * w);     R[1][1] = 1 - 2 * (x * x + z * z); R[1][2] = 2 * (y * z - x * w);
    R[2][0] = 2 * (x * z - y * w);     R[2][1] = 2 * (y * z + x * w);     R[2][2] = 1 - 2 * (x * x + y * y);
}

// out = A * B^-1 for rigid transforms
template <class M> inline M Delta(const M &A, const M &B)
{
    M d;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 3; ++c)
            d.m[r][c] = A.m[r][0] * B.m[c][0] + A.m[r][1] * B.m[c][1] + A.m[r][2] * B.m[c][2];
        d.m[r][3] = A.m[r][3] - (d.m[r][0] * B.m[0][3] + d.m[r][1] * B.m[1][3] + d.m[r][2] * B.m[2][3]);
    }
    return d;
}
template <class M> inline M Concat(const M &A, const M &B)
{
    M o;
    for (int r = 0; r < 3; ++r) {
        for (int c = 0; c < 4; ++c)
            o.m[r][c] = A.m[r][0] * B.m[0][c] + A.m[r][1] * B.m[1][c] + A.m[r][2] * B.m[2][c];
        o.m[r][3] += A.m[r][3];
    }
    return o;
}

// Rotation part of a bone matrix as a quaternion (xyzw).
template <class M> inline void MatrixToQuat(const M &m, float q[4])
{
    float t = m.m[0][0] + m.m[1][1] + m.m[2][2];
    if (t > 0) {
        float r = std::sqrt(1 + t), k = 0.5f / r;
        q[3] = 0.5f * r;
        q[0] = (m.m[2][1] - m.m[1][2]) * k; q[1] = (m.m[0][2] - m.m[2][0]) * k; q[2] = (m.m[1][0] - m.m[0][1]) * k;
        return;
    }
    int i = m.m[1][1] > m.m[0][0] ? 1 : 0;
    if (m.m[2][2] > m.m[i][i]) i = 2;
    int j = (i + 1) % 3, n = (i + 2) % 3;
    float r = std::sqrt(1 + m.m[i][i] - m.m[j][j] - m.m[n][n]), k = r > 1e-6f ? 0.5f / r : 0.0f;
    q[i] = 0.5f * r;
    q[3] = (m.m[n][j] - m.m[j][n]) * k;
    q[j] = (m.m[j][i] + m.m[i][j]) * k;
    q[n] = (m.m[n][i] + m.m[i][n]) * k;
}

// Spine, head, arms and hands under the parachute. Run after Apply().
//   upper[b] index into kUpperNames for model bone b, or -1
template <class M>
inline void ApplyChuteUpper(M *m, M *orig, int n, const int *upper, const int *parent, float yawDeg, const State &s)
{
    if (s.chute <= 0.001f) return;
    std::memcpy(orig, m, sizeof(M) * n);
    float a = yawDeg * 3.14159265f / 180.0f;
    float yawQuat[4] = { 0, 0, std::sin(a * 0.5f), std::cos(a * 0.5f) };
    for (int b = 0; b < n; ++b) {
        int p = parent[b];
        if (p < 0 || p >= b) continue;
        M moved = Concat(Delta(m[p], orig[p]), orig[b]); // ride along with the parent
        if (upper[b] >= 0) {
            float q[4];
            ChuteUpper(s, upper[b], q);
            float w[4] = { // yaw * q
                yawQuat[3] * q[0] - yawQuat[2] * q[1], yawQuat[3] * q[1] + yawQuat[2] * q[0],
                yawQuat[3] * q[2] + yawQuat[2] * q[3], yawQuat[3] * q[3] - yawQuat[2] * q[2] };
            float cur[4];
            MatrixToQuat(moved, cur);
            BlendQuat(cur, w, s.chute);
            float R[3][3];
            QuatToMatrix(cur, R);
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 3; ++c) moved.m[r][c] = R[r][c];
        }
        m[b] = moved; // position keeps the model's own bone length
    }
}

// Write the pose onto world-space bone matrices.
//   drive[i]  model bone index for kBoneNames[i]
//   parent[b] model parent of bone b; parents come before children
//   spine[b]  nonzero for spine_0 and everything above it (keeps CS:GO's aim pose, only moves)
//   orig      scratch space for n matrices
template <class M>
inline void Apply(M *m, M *orig, int n, const int *drive, const int *parent, const unsigned char *spine,
    const float origin[3], float yawDeg, const Pose &pose, float weight)
{
    if (weight <= 0.001f) return;
    for (int i = 0; i < kNumDriven; ++i)
        if (drive[i] < 0 || drive[i] >= n) return;
    std::memcpy(orig, m, sizeof(M) * n);

    float a = yawDeg * 3.14159265f / 180.0f, cs = std::cos(a), sn = std::sin(a);
    float spineMove[3] = {};
    bool haveSpineMove = false;

    for (int b = 0; b < n; ++b) {
        int p = parent[b];
        int slot = -1;
        for (int i = 0; i < kNumDriven; ++i)
            if (drive[i] == b) { slot = i; break; }

        if (slot >= 0) {
            float q[3][3];
            QuatToMatrix(pose.v + 3 + slot * 4, q);
            M t;
            for (int c = 0; c < 3; ++c) {
                t.m[0][c] = cs * q[0][c] - sn * q[1][c];
                t.m[1][c] = sn * q[0][c] + cs * q[1][c];
                t.m[2][c] = q[2][c];
            }
            float pos[3];
            if (slot == 0) {
                pos[0] = origin[0] + cs * pose.v[0] - sn * pose.v[1];
                pos[1] = origin[1] + sn * pose.v[0] + cs * pose.v[1];
                pos[2] = origin[2] + pose.v[2];
            } else {
                // keep the model's own bone length: offset in the parent's old space
                float d[3] = { orig[b].m[0][3] - orig[p].m[0][3], orig[b].m[1][3] - orig[p].m[1][3],
                    orig[b].m[2][3] - orig[p].m[2][3] };
                float local[3];
                for (int c = 0; c < 3; ++c)
                    local[c] = orig[p].m[0][c] * d[0] + orig[p].m[1][c] * d[1] + orig[p].m[2][c] * d[2];
                for (int r = 0; r < 3; ++r)
                    pos[r] = m[p].m[r][3] + m[p].m[r][0] * local[0] + m[p].m[r][1] * local[1] + m[p].m[r][2] * local[2];
            }
            for (int r = 0; r < 3; ++r) t.m[r][3] = pos[r];
            m[b] = t;
        } else if (p >= 0 && p < b) {
            if (spine[b]) {
                if (!haveSpineMove) { // first spine bone: it follows the new pelvis
                    M moved = Concat(Delta(m[p], orig[p]), orig[b]);
                    for (int r = 0; r < 3; ++r) spineMove[r] = moved.m[r][3] - orig[b].m[r][3];
                    haveSpineMove = true;
                }
                for (int r = 0; r < 3; ++r) m[b].m[r][3] = orig[b].m[r][3] + spineMove[r];
            } else {
                m[b] = Concat(Delta(m[p], orig[p]), orig[b]); // twist bones etc. ride their parent
            }
        }
    }

    // fade towards CS:GO's own pose (only the positions/axes, good enough for a short blend)
    if (weight < 0.999f)
        for (int b = 0; b < n; ++b)
            for (int r = 0; r < 3; ++r)
                for (int c = 0; c < 4; ++c) m[b].m[r][c] = orig[b].m[r][c] + (m[b].m[r][c] - orig[b].m[r][c]) * weight;
}

} // namespace Cs2Anim
