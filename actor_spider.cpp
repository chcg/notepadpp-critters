// The spider: eight procedural legs (two-bone inverse kinematics, alternating
// tetrapod gait) and a body textured with glyphs. It hunts e.target, infects
// the code it walks over, tears lines and kicks letters loose with its feet.

#include "engine.h"
#include <algorithm>

namespace {

struct Leg {
    int side;      // -1 left, +1 right
    int k;         // 0 (front) .. 3 (rear)
    V2 foot, from, to;
    float t;
    bool stepping;
};
struct Tear { int row, c0, c1, shift; float ttl; };

// Lengths in "u" (one text line, shrunk in small views).
const float FEMUR = 5.0f, TIBIA = 7.0f;
const float HIP_F[4] = { 0.6f, 0.2f, -0.2f, -0.6f };
const float HIP_L[4] = { 0.4f, 0.55f, 0.55f, 0.4f };
const float REST_ANG[4] = { 0.66f, 1.26f, 1.88f, 2.53f };
const float REST_REACH[4] = { 9.2f, 8.4f, 8.4f, 9.6f };

const COLORREF BLOOD = RGB(28, 0, 6), DARK = RGB(170, 0, 25), CRIMSON = RGB(255, 35, 60), HOT = RGB(255, 225, 230);
const wchar_t BODY_GLYPHS[] = L"$#%&@8X$";
const wchar_t GLITCH[] = L"!@#$%^&*?/\\|~<>[]{}=+-_;:";
const int N_GLITCH = (int)(sizeof(GLITCH) / sizeof(wchar_t)) - 1;

class Spider : public Actor {
    V2 pos{}, vel{};
    float heading = 0.75f, u = 16;
    Leg legs[8];
    V2 lastTarget{};
    float idle = 0, wanderIn = 0;
    V2 wander{};
    bool wandering = false;
    std::vector<Tear> tears;
    std::vector<float> body, scar;
    int cols = 0, rows = 0;

    V2 hip(const Leg& l) const {
        V2 f = rot(heading), r = perp(f);
        return pos + f * (HIP_F[l.k] * u) + r * (HIP_L[l.k] * u * (float)l.side);
    }
    V2 rest(const Leg& l) const {
        return hip(l) + rot(heading + REST_ANG[l.k] * (float)l.side) * (REST_REACH[l.k] * u);
    }
    V2 knee(const Leg& l, V2 h) const {
        float l1 = FEMUR * u, l2 = TIBIA * u;
        V2 d = l.foot - h;
        float dist = clampf(len(d), std::fabs(l1 - l2) + 0.01f, l1 + l2 - 0.01f);
        float base = std::atan2(d.y, d.x);
        float a = std::acos(clampf((l1 * l1 + dist * dist - l2 * l2) / (2.0f * l1 * dist), -1.0f, 1.0f));
        V2 k1 = h + rot(base + a) * l1, k2 = h + rot(base - a) * l1;
        V2 f = rot(heading);
        bool forward = l.k < 2;   // front pairs arch forward, rear pairs backward
        return ((dot(k1 - pos, f) > dot(k2 - pos, f)) == forward) ? k1 : k2;
    }

    void addCapsule(std::vector<float>& field, const Engine& e, V2 a, V2 b, float ra, float rb, float soft, float gain) {
        float gx0 = e.gridX0(), rmax = std::max(ra, rb) + soft;
        int c0 = std::max(0, (int)std::floor((std::min(a.x, b.x) - rmax - gx0) / e.cw));
        int c1 = std::min(cols - 1, (int)std::floor((std::max(a.x, b.x) + rmax - gx0) / e.cw));
        int r0 = std::max(0, (int)std::floor((std::min(a.y, b.y) - rmax) / e.ch));
        int r1 = std::min(rows - 1, (int)std::floor((std::max(a.y, b.y) + rmax) / e.ch));
        V2 ab = b - a;
        float ab2 = std::max(0.0001f, dot(ab, ab));
        for (int r = r0; r <= r1; ++r) {
            for (int c = c0; c <= c1; ++c) {
                V2 p = { gx0 + (c + 0.5f) * e.cw, (r + 0.5f) * e.ch };
                float t = clampf(dot(p - a, ab) / ab2, 0.0f, 1.0f);
                float d = len(p - (a + ab * t));
                float v = clampf(1.0f - (d - lerpf(ra, rb, t)) / soft, 0.0f, 1.0f) * gain;
                float& cell = field[(size_t)r * cols + c];
                if (v > cell) cell = v;
            }
        }
    }

public:
    const wchar_t* name() const override { return L"Spider"; }

    void start(Engine& e) override {
        u = e.ch;
        pos = { -6.0f * u, -6.0f * u };   // crawls in from the top-left corner
        vel = { 0, 0 };
        heading = 0.75f;
        for (int i = 0; i < 8; ++i) {
            Leg& l = legs[i];
            l.side = i < 4 ? -1 : 1;
            l.k = i % 4;
            l.stepping = false;
            l.t = 0;
            l.foot = l.from = l.to = rest(l);
        }
        lastTarget = e.target;
        idle = 0;
        wandering = false;
        tears.clear();
        cols = rows = 0;
    }

    void update(Engine& e) override {
        float dt = e.dt;
        u = e.ch * clampf((float)e.H / (46.0f * e.ch), 0.5f, 1.0f);

        int nc = (int)((e.W - e.gridX0()) / e.cw) + 1, nr = (int)(e.H / e.ch) + 1;
        if (nc != cols || nr != rows) {
            cols = nc;
            rows = nr;
            body.assign((size_t)cols * rows, 0.0f);
            scar.assign((size_t)cols * rows, 0.0f);
        }

        // Prey: e.target; after a few idle seconds the spider roams on its own.
        V2 target = e.target;
        if (len(target - lastTarget) > 2.0f) { idle = 0; wandering = false; }
        else idle += dt;
        lastTarget = target;
        if (idle > 3.0f) {
            wanderIn -= dt;
            if (!wandering || wanderIn <= 0) {
                wandering = true;
                wanderIn = frnd(2.5f, 5.5f);
                wander = { e.W * frnd(0.1f, 0.9f), e.H * frnd(0.1f, 0.9f) };
            }
            target = wander;
        }

        V2 to = target - pos;
        float dist = len(to);
        float speed = dist > 1.5f * u ? std::min(30.0f * u, dist * 3.0f) : 0.0f;
        V2 want = dist > 0.001f ? to * (speed / dist) : V2{ 0, 0 };
        vel = vel + (want - vel) * std::min(1.0f, dt * 6.0f);
        pos = pos + vel * dt;
        if (len(vel) > 0.5f * u) {
            float diff = std::remainder(std::atan2(vel.y, vel.x) - heading, 6.2831853f);
            heading += diff * std::min(1.0f, dt * 7.0f);
        }

        // Alternating tetrapod gait: two groups of four legs never swing together.
        bool busy[2] = { false, false };
        auto group = [](const Leg& l) { return (l.k + (l.side > 0 ? 1 : 0)) & 1; };
        for (Leg& l : legs) if (l.stepping) busy[group(l)] = true;
        std::vector<V2> landed;
        for (Leg& l : legs) {
            if (l.stepping) {
                l.t += dt / 0.10f;
                l.foot = lerp(l.from, l.to, smooth(l.t));
                if (l.t >= 1.0f) {
                    l.stepping = false;
                    l.foot = l.to;
                    landed.push_back(l.foot);
                }
                continue;
            }
            V2 goal = rest(l) + vel * 0.14f;
            float err = len(goal - l.foot);
            int g = group(l);
            if ((err > 3.0f * u && !busy[1 - g]) || err > 6.5f * u) {
                l.stepping = true;
                l.t = 0;
                l.from = l.foot;
                l.to = goal;
                busy[g] = true;
            }
        }

        // Rasterise the creature into the character grid.
        std::fill(body.begin(), body.end(), 0.0f);
        V2 f = rot(heading);
        float soft = 0.7f * e.ch;
        addCapsule(body, e, pos + f * (0.5f * u), pos - f * (0.3f * u), 0.55f * u, 0.70f * u, soft, 1.0f);
        addCapsule(body, e, pos - f * (1.5f * u), pos - f * (2.6f * u), 0.85f * u, 1.15f * u, soft, 1.0f);
        for (const Leg& l : legs) {
            V2 h = hip(l), k = knee(l, h);
            addCapsule(body, e, h, k, 0.20f * e.ch, 0.14f * e.ch, soft, 1.0f);
            addCapsule(body, e, k, l.foot, 0.14f * e.ch, 0.0f, soft, 1.0f);
        }
        float decay = std::exp(-dt * 2.2f);
        for (size_t i = 0; i < scar.size(); ++i) scar[i] = std::max(scar[i] * decay, body[i] * 0.85f);

        // Every footfall scars the code, throws sparks, sometimes tears a line or kicks a letter loose.
        for (V2 p : landed) {
            addCapsule(scar, e, p, p, 0.0f, 0.0f, 1.4f * e.ch, 0.95f);
            for (int i = 0; i < 4; ++i)
                e.spark(p, rot(frnd(0.0f, 6.28f)) * frnd(3.0f, 9.0f) * e.ch, i & 1 ? CRIMSON : HOT, frnd(0.2f, 0.45f));
            if (frnd() < 0.30f && tears.size() < 6) {
                int c = (int)((p.x - e.gridX0()) / e.cw);
                tears.push_back({ (int)(p.y / e.ch) + irnd(-2, 2), c - irnd(6, 22), c + irnd(6, 22),
                                  irnd(1, 3) * (frnd() < 0.5f ? -1 : 1), frnd(0.10f, 0.32f) });
            }
            CodeChar c;
            if (frnd() < 0.22f && e.charAt(p, c))
                e.detach(c, LETTER_FALL, norm(p - pos) * (frnd(6.0f, 14.0f) * e.ch) + V2{ 0, -frnd(8.0f, 16.0f) * e.ch });
        }
        for (Tear& t : tears) t.ttl -= dt;
        tears.erase(std::remove_if(tears.begin(), tears.end(), [](const Tear& t) { return t.ttl <= 0; }), tears.end());
    }

    void draw(Engine& e) override {
        if (!cols) return;
        float gx0 = e.gridX0();
        int tb = (int)(e.time * 14.0);
        V2 f = rot(heading);

        e.glow(pos - f * u, 7.0f * u, CRIMSON, e.dark ? 0.22f : 0.14f);

        // Infected code: real characters bleed to crimson, jitter and mutate.
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                size_t i = (size_t)r * cols + c;
                if (body[i] > 0.5f) continue;
                float v = std::max(body[i], scar[i]);
                if (v < 0.08f) continue;
                V2 centre = { gx0 + (c + 0.5f) * e.cw, (r + 0.5f) * e.ch };
                float roll = hashf(c, r, tb);
                CodeChar cc;
                if (e.charAt(centre, cc) && !e.taken(cc.pos)) {
                    wchar_t g = roll < v * 0.7f ? GLITCH[hash3(r, c, tb) % N_GLITCH] : cc.ch;
                    V2 jit = { v > 0.3f ? (float)(hash3(c, tb, r) % 3) - 1.0f : 0.0f,
                               v > 0.5f ? (float)(hash3(tb, c, r) % 3) - 1.0f : 0.0f };
                    e.hideCell(cc.p);
                    e.glyph(g, e.centreOf(cc) + jit, mix(cc.color, CRIMSON, v * 1.6f), 1.0f, 1.0f, 0.0f, true);
                } else if (roll < v * 0.30f) {
                    e.glyph(GLITCH[hash3(r, c, tb) % N_GLITCH], centre, CRIMSON, v);
                }
            }
        }

        // Tears: a stretch of a line slides sideways for a few frames.
        for (const Tear& t : tears) {
            if (t.row < 0 || t.row >= rows) continue;
            for (int c = std::max(0, t.c0); c <= std::min(cols - 1, t.c1); ++c) {
                if (body[(size_t)t.row * cols + c] > 0.5f) continue;
                V2 cell = { gx0 + c * e.cw, t.row * e.ch };
                V2 centre = cell + V2{ e.cw * 0.5f, e.ch * 0.5f };
                CodeChar here, src;
                bool hasHere = e.charAt(centre, here);
                bool hasSrc = e.charAt(centre - V2{ t.shift * e.cw, 0 }, src) && !e.taken(src.pos);
                if (hasHere) e.hideCell(here.p);
                if (hasSrc) e.glyph(src.ch, centre, CRIMSON, 1.0f, 1.0f, 0.0f, true);
            }
        }

        // The body: a smooth dark silhouette textured with glyphs.
        float dim = e.dark ? 0.96f : 0.90f;
        for (const Leg& l : legs) {
            V2 h = hip(l), k = knee(l, h);
            e.capsule(h, k, 0.34f * e.ch, 0.26f * e.ch, BLOOD, dim);
            e.capsule(k, l.foot, 0.26f * e.ch, 0.06f * e.ch, BLOOD, dim);
        }
        e.capsule(pos + f * (0.5f * u), pos - f * (0.3f * u), 0.75f * u, 0.9f * u, BLOOD, dim);
        e.capsule(pos - f * (1.5f * u), pos - f * (2.6f * u), 1.05f * u, 1.35f * u, BLOOD, dim);
        for (int r = 0; r < rows; ++r) {
            for (int c = 0; c < cols; ++c) {
                float b = body[(size_t)r * cols + c];
                if (b <= 0.5f) continue;
                float t = (b - 0.5f) / 0.5f;
                COLORREF col = t < 0.6f ? mix(DARK, CRIMSON, t / 0.6f) : mix(CRIMSON, HOT, (t - 0.6f) / 0.4f);
                wchar_t g = b > 0.85f ? L'$' : BODY_GLYPHS[hash3(c, r, tb) & 7];
                e.glyph(g, { gx0 + (c + 0.5f) * e.cw, (r + 0.5f) * e.ch }, col, 1.0f, 1.0f, 0.0f, true);
            }
        }

        // Eyes.
        V2 head = pos + f * (0.95f * u), side = perp(f);
        float blink = std::fmod((float)e.time, 3.7f) < 0.12f ? 0.2f : 1.0f;
        for (int s = -1; s <= 1; s += 2) {
            V2 eye = head + side * (0.33f * u * (float)s);
            e.glow(eye, 0.6f * u, HOT, 0.8f * blink);
            e.disc(eye, 0.13f * u, RGB(255, 255, 255), blink);
        }
    }
};

}   // namespace

Actor* createSpider() { return new Spider(); }
