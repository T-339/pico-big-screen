// You: walking, falling, and the hook. No headset code here either, so it can be tested on its own.
#pragma once
#include "town.hpp"
struct Ninja {
    V3 feet{}; float yaw = 0, vy = 0, stride = 0; bool on = true; V3 headIn{0, 1.6f, 0};         // headIn: where the headset is inside your own play space, before turning
    struct Hook { int st = 0; int hand = 0; float t = 0, dur = 1; V3 from{}, bite{}, to{}, start{}; } hook; // st: 0 idle, 1 flying out, 2 pulling
    struct Aim { bool hit = false, ok = false; V3 at{}, stand{}; } aim[2];
    int steps = 0, lands = 0, bites = 0, throws = 0; float speed = 0, vig = 0;
    // the point under your head is what stands on things; the play space is carried along with it
    V3 origin() const { V3 h = rot(yawQ(yaw), {headIn.x, 0, headIn.z}); return {feet.x - h.x, feet.y, feet.z - h.z}; }
    V3 head() const { return {feet.x, feet.y + headIn.y, feet.z}; }
    void moved(V3 h, const Town& t) { V3 d = rot(yawQ(yaw), {h.x - headIn.x, 0, h.z - headIn.z}); headIn = h; if (len(d) < .6f && hook.st != 2) { feet.x += d.x; feet.z += d.z; } }
    void turn(float a) { yaw += a; }
    Aim look(const Town& t, V3 p, V3 d) const { Aim a; d = norm(d); for (float s = .6f; s < 48; s += s < 12 ? .06f : .12f) { V3 q = p + d * s; if (q.y < 0 || q.x < 1 || q.z < 1 || q.x > 255 || q.z > 255) return a; if (!t.solid(q)) continue; a.hit = true; a.at = q; float T = t.top(q.x, q.z), best = -1; V3 f = norm({d.x, 0, d.z});
            // land on what you hit, or, if it was a wall or the edge of the eaves, a step in from its edge
            for (float in : {.15f, .5f, .9f, 1.4f}) { V3 w = q + f * in; float y = t.top(w.x, w.z); if (y >= q.y - .4f && y < q.y + 7.f) { best = y; a.stand = {w.x, y, w.z}; if (in > .4f || T - q.y < .3f) break; } } a.ok = best >= 0 && len(a.stand - feet) > 1.2f; return a; } return a; }
    void fire(int hand, V3 from) { if (hook.st || !aim[hand].ok) return; hook = {1, hand, 0, .05f + len(aim[hand].at - from) / 70, from, aim[hand].at, aim[hand].stand, feet}; throws++; }
    void jump() { if (on && !hook.st) { vy = 4.1f; on = false; } }
    void step(const Town& t, float dt, float sx, float sy, float headYaw, V3 handPos) {
        speed = 0; float want = 0;
        if (hook.st) { hook.t += dt; hook.from = handPos; if (hook.st == 1 && hook.t >= hook.dur) { hook.st = 2; hook.t = 0; hook.start = feet; hook.dur = .38f + len(hook.to - feet) / 26; bites++; }
            else if (hook.st == 2) { float u = std::min(1.f, hook.t / hook.dur), e = u * u * (3 - 2 * u); V3 p = hook.start + (hook.to - hook.start) * e; float d = len(hook.to - hook.start); float over = std::sin(e * 3.14159f) * std::min(1.6f, d * .07f) + std::max(0.f, hook.to.y - hook.start.y) * .25f * std::sin(e * 3.14159f); p.y += over; speed = d / hook.dur; want = std::min(1.f, .35f + d / 40) * std::sin(std::min(1.f, u * 1.15f) * 3.14159f); feet = p; vy = 0; if (u >= 1) { hook.st = 0; feet = hook.to; on = true; lands++; } } }
        if (hook.st != 2) { float m = std::sqrt(sx * sx + sy * sy); if (m > .15f) { float k = std::min(1.f, (m - .15f) / .7f) * 3.4f * dt / m; float c = std::cos(headYaw), s = std::sin(headYaw); float dx = (sx * c - sy * s) * k, dz = (-sx * s - sy * c) * k; auto free = [&](float x, float z) { const Cell& q = t.at(x * 4, z * 4); float g = t.ground(x, feet.y, z); bool bump = q.hi && q.lo / 16.f < feet.y + 1.5f && q.hi / 16.f > feet.y + .7f; return g <= feet.y + .62f && !bump; }; float ox = feet.x, oz = feet.z; if (free(feet.x + dx * (1 + .25f / std::max(.02f, std::fabs(dx))), feet.z)) feet.x += dx; if (free(feet.x, feet.z + dz * (1 + .25f / std::max(.02f, std::fabs(dz))))) feet.z += dz; float w = std::sqrt((feet.x - ox) * (feet.x - ox) + (feet.z - oz) * (feet.z - oz)); if (on) { stride += w; if (stride > .85f) { stride = 0; steps++; } } want = std::max(want, .30f * std::min(1.f, w / (3.4f * dt))); }
            float g = t.ground(feet.x, feet.y, feet.z); if (on && feet.y - g < .75f) { feet.y += (g - feet.y) * std::min(1.f, dt * 14); if (std::fabs(feet.y - g) < .004f) feet.y = g; } else { on = false; vy -= 9.8f * dt; if (vy < -16) vy = -16; feet.y += vy * dt; speed = std::fabs(vy); if (vy < -3) want = std::max(want, std::min(.8f, -vy / 12)); g = t.ground(feet.x, feet.y + .3f, feet.z); if (feet.y <= g && vy <= 0) { feet.y = g; on = true; vy = 0; lands++; } } }
        feet.x = std::clamp(feet.x, 2.f, 254.f); feet.z = std::clamp(feet.z, 2.f, 254.f);
        vig += (want - vig) * std::min(1.f, dt * (want > vig ? 9 : 4));
    }
    // start on a roof with the red gate and the pagoda ahead
    void start(const Town& t) { float best = -1; for (int z = 660; z < 770; z++) for (int x = 440; x < 590; x++) { const Cell& c = t.at(x, z); if (c.hi || c.h < 70 || c.mat != 3) continue; int flat = 0; for (int d : {-2, 2}) flat += std::abs(t.at(x + d, z).h - c.h) < 3; float s = c.h - std::fabs(x - 512) * .35f - (z - 660) * .25f + flat * 14; if (s > best) { best = s; feet = {(x + .5f) / 4, c.h / 16.f, (z + .5f) / 4}; } } yaw = std::atan2(feet.x - 128, feet.z - 118); }
};
