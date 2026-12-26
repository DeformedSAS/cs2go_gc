// CS2 lower-body animation playback for fplegs. Picks and blends the CS2 clips from the
// player's movement, then writes the result onto the CS:GO bones. CS2 and CS:GO share the
// leg bone names, lengths and local axes, so no retargeting is needed.
// Plain C++ (no Windows or game headers).
#pragma once

#include "fplegs_cs2anim_data.h"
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
    int   action = 0;        // 0 = none, 1 = planting, 2 = defusing
    float turn = 0;          // how fast the legs are stepping round on the spot, deg/s (+ = left)
};

struct State {
    bool  init = false;
    float forward = 0, left = 0;  // smoothed velocity
    float phase = 0;              // position in the walk/run cycle, 0..1
    float turnBlend = 0, turnPhase = 0, turnSide = 1;
    float climbPhase = 0;
    int   action = 0;                 // the last action played
    float actionTime = 0, actionBlend = 0;
    float ground = 1;             // 0 = air pose, 1 = ground pose
    float airTime = 0, airShown = 0, landTime = 10, fallSpeed = 0, landSpeed = 0;
    float lastUp = 0, steady = 0; // time spent off the ground without gravity (ladder, noclip)
    float weight = 1;             // 0 = leave CS:GO's own legs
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
        s.airTime = 0; s.fallSpeed = 0; s.steady = 0;
    } else {
        s.airTime += dt;
        s.airShown = s.airTime; // kept after touchdown, while the air pose fades out
        s.landTime = 10;
        if (-in.up > s.fallSpeed) s.fallSpeed = -in.up;
        // gravity changes the vertical speed by 800 u/s^2; ladders and noclip don't
        if (dt > 0.001f) s.steady = std::fabs(in.up - s.lastUp) / dt < 200.0f ? s.steady + dt : 0.0f;
    }
    if (dt > 0.001f) s.lastUp = in.up;
    float step = dt / 0.1f;
    s.ground += (in.onGround ? 1.0f : -1.0f) * step;
    s.ground = Saturate(s.ground);
    float wantWeight = s.steady > 0.25f ? 0.0f : 1.0f;
    s.weight += (wantWeight - s.weight) * (1.0f - std::exp(-dt / 0.1f));

    if (in.ladder) { // driven by height climbed, so it holds still when you do and reverses going down
        s.climbPhase += in.up * dt / (in.ladderStride > 1.0f ? in.ladderStride : 1.0f);
        s.climbPhase -= std::floor(s.climbPhase);
        s.airTime = 0; s.fallSpeed = 0; s.steady = 0; s.weight = 1; s.landTime = 10; s.ground = 1;
        float unused; // eight clips, 45 degrees apart
        return Directional(kLadder, 8, in.ladderAngle, s.climbPhase, unused);
    }

    float duck = Saturate(in.duck);
    float moving = Saturate((speed - 5.0f) / 60.0f);
    float running = Saturate((speed - 135.0f) / 80.0f);

    // standing: idle -> walk -> run
    Pose stand = Sample(kIdle, 0, false);
    Pose crouch = Sample(kCrouchIdle, 0, false);
    float walkStride, runStride, crouchStride;
    Pose walk = Directional(kWalk, 8, angle, s.phase, walkStride);
    Pose run = Directional(kRun, 8, angle, s.phase, runStride);
    Pose sneak = Directional(kCrouchWalk, 4, angle, s.phase, crouchStride);
    Blend(walk, run.v, running);
    Blend(stand, walk.v, moving);
    Blend(crouch, sneak.v, moving);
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
    float stride = walkStride + (runStride - walkStride) * running;
    stride += (crouchStride - stride) * duck;
    if (s.ground > 0.5f && speed > 5.0f && stride > 1.0f) {
        s.phase += speed * dt / stride;
        s.phase -= std::floor(s.phase);
    }

    // landing dip, mostly when not running out of it
    if (s.landTime < 1.6f) {
        bool heavy = s.landSpeed > 450.0f;
        float len = heavy ? 1.55f : 0.75f;
        float u = s.landTime / len;
        if (u < 1.0f) {
            float w = Saturate(s.landTime / 0.06f) * Saturate((1.0f - u) / 0.3f);
            w *= (1.0f - 0.75f * moving) * (1.0f - duck);
            Pose land = Sample(heavy ? kLandHeavy : kLandLight, u, false);
            Blend(stand, land.v, w);
        }
    }

    // air
    if (s.ground < 1.0f) {
        float u = s.airShown / 0.6f;
        Pose air = Sample(kJumpStand, u, false);
        Pose fwd = Sample(kJumpMove, u, false);
        Pose tuck = Sample(kJumpCrouch, u, false);
        Blend(air, fwd.v, moving);
        Blend(air, tuck.v, duck);
        Blend(stand, air.v, 1.0f - s.ground);
    }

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
