// Wall clipping for the first-person legs, modelled on what CS2 does: a vertical plane at
// the wall you are facing, pointing back towards you, never closer than 16 units to the
// centre of the player. CS2 clips the pixels beyond that plane. This build can't set a
// render clip plane, so bones that would end up beyond it are pushed back onto it instead.
#pragma once
#include <cmath>

namespace WallClip {

constexpr int   kMaxPlanes = 3;
constexpr float kMinDist   = 16.0f; // CS2's minimum distance from the player
constexpr float kRadius    = 3.0f;  // how far the mesh sticks out past a bone (boot, knee)
constexpr float kReach     = 48.0f; // probe length; the legs never reach further

struct Plane { float nx, ny, d; }; // allowed side: x*nx + y*ny >= d

// normal/fraction: what the trace from (cx, cy) along (dx, dy) over kReach returned.
// False if that surface is not a wall.
inline bool FromHit(float cx, float cy, float dx, float dy, float fraction, const float normal[3], Plane& out) {
    if (!(fraction >= 0.0f && fraction < 1.0f)) return false;
    if (std::fabs(normal[2]) > 0.7f) return false;  // floor or ceiling
    float len = std::sqrt(normal[0] * normal[0] + normal[1] * normal[1]);
    if (len < 0.1f) return false;
    out.nx = normal[0] / len;
    out.ny = normal[1] / len;
    float hx = cx + dx * kReach * fraction, hy = cy + dy * kReach * fraction;
    out.d = out.nx * hx + out.ny * hy;
    float dist = out.nx * cx + out.ny * cy - out.d; // centre -> plane
    if (dist < 0.0f) return false;                  // facing away from us
    if (dist < kMinDist) out.d -= kMinDist - dist;
    return true;
}

// Push a point back to the allowed side of every plane.
inline void Clip(const Plane* planes, int count, float& x, float& y) {
    for (int i = 0; i < count; ++i) {
        const Plane& p = planes[i];
        float s = x * p.nx + y * p.ny - (p.d + kRadius);
        if (s < 0.0f) { x -= p.nx * s; y -= p.ny * s; }
    }
}

} // namespace WallClip
