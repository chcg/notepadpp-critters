// Critters - the Cat.
//
// A black cat that treats every line of code as a shelf: it walks along the top
// edge of text rows, jumps between rows, follows the mouse / caret, sits down
// next to it and bats real characters off the line with its paw. It pounces on
// freshly typed characters, loafs and finally falls asleep when nothing happens.
//
// Everything is procedural: a small skeleton in "cat units" (1 unit = kSize text
// lines), 2-bone IK legs with a distance-driven gait (feet stay planted), a
// curvature-chain tail and a handful of smoothed pose weights (sit, loaf,
// crouch, air, stretch) that blend between postures.
#include "engine.h"
#include <algorithm>
#include <cmath>

namespace {

// ------------------------------------------------------------------ tunables
const float kPi           = 3.14159265f;
const float kSize         = 1.20f;   // one cat unit, in text-line heights (cat is ~2.6 lines standing, ~3 sitting)
const float kWalkSpeed    = 5.5f;    // units / s when close
const float kRunSpeed     = 11.0f;   // units / s when far away
const float kStopDist     = 0.75f;   // sits down this far (units) from the target
const float kLeaveDist    = 3.2f;    // gets up when the target is further than this (units)
const float kLeaveDelay   = 0.22f;   // ... for at least this long (s)
const float kJumpReach    = 4.5f;    // max horizontal distance of one jump (units)
const int   kJumpUpRows   = 4;       // max rows climbed by one jump
const int   kJumpDownRows = 6;       // max rows dropped by one jump
const float kGravity      = 50.0f;   // jump gravity, units / s^2
const float kCrouchTime   = 0.24f;   // anticipation before a jump (s)
const float kPounceCrouch = 0.50f;   // longer butt-wiggle before a pounce (s)
const float kBatMin       = 1.1f;    // seconds between paw swipes while sitting
const float kBatMax       = 2.2f;
const float kBatReachMin  = 0.60f;   // paw reach window in front of the cat (units)
const float kBatReachMax  = 1.25f;
const float kSwipeWind    = 0.26f;   // swipe timeline (s): wind-up ends
const float kSwipeHit     = 0.36f;   // paw touches the letter -> detach
const float kSwipeFollow  = 0.47f;   // follow-through ends
const float kSwipeDur     = 0.78f;   // paw back on the shelf
const float kFlickVx0     = 170.0f, kFlickVx1 = 300.0f;   // letter velocity at ch = 16 px
const float kFlickVy0     = 190.0f, kFlickVy1 = 330.0f;
const float kSpin0        = 7.0f,   kSpin1    = 15.0f;    // letter spin, rad / s
const float kLoafAfter    = 16.0f;   // idle seconds before loafing
const float kSleepAfter   = 30.0f;   // idle seconds before sleeping
const float kStretchDur   = 0.95f;   // stretch after waking up (s)
const float kPounceRange  = 7.0f;    // pounces on typed chars within this distance (units)
const float kPounceChance = 0.55f;
const float kPounceCdMin  = 5.0f, kPounceCdMax = 9.0f;    // seconds between pounces
const bool  kPounceBats   = true;    // bat the freshly typed char after landing on it

const float kStride       = 0.85f;   // gait: stride length (units)
const float kDuty         = 0.62f;   // gait: fraction of the cycle a foot is planted
const int   kTailSegs     = 7;

inline int clampi(int v, int lo, int hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline float fract(float v) { return v - std::floor(v); }
inline V2 rotv(V2 v, float a) {
    float c = std::cos(a), s = std::sin(a);
    return { v.x * c - v.y * s, v.x * s + v.y * c };
}
// Frame-rate independent exponential approach.
inline void approach(float& v, float target, float rate, float dt) {
    v += (target - v) * (1.0f - std::exp(-rate * dt));
}

// 2-bone IK in a y-up frame. Returns the middle joint; `b` is pulled in if out of reach.
V2 ik(V2 a, V2& b, float l1, float l2, float bend) {
    V2 d = b - a;
    float L = len(d);
    if (L < 1e-4f) { d = { 0.0f, -1.0f }; L = 1e-4f; }
    V2 n = d * (1.0f / L);
    float lo = std::fabs(l1 - l2) + 0.01f, hi = l1 + l2 - 0.004f;
    float Lc = clampf(L, lo, hi);
    b = a + n * Lc;
    float px = (l1 * l1 - l2 * l2 + Lc * Lc) / (2.0f * Lc);
    float h2 = l1 * l1 - px * px;
    float h = h2 > 0.0f ? std::sqrt(h2) : 0.0f;
    return a + n * px + perp(n) * (h * bend);
}

// ------------------------------------------------------------------ shape batch
// Shapes are collected per depth layer and drawn twice: first inflated in the rim
// colour (one clean outline around the union), then filled.
struct Shape { V2 a, b; float ra, rb; COLORREF c; };

struct Layer {
    enum { kMax = 40 };
    Shape s[kMax];
    int   n = 0;

    void cap(V2 a, V2 b, float ra, float rb, COLORREF c) {
        if (n < kMax) s[n++] = { a, b, ra, rb, c };
    }
    void disc(V2 a, float r, COLORREF c) { cap(a, a, r, r, c); }

    static void one(Engine& e, const Shape& sh, float grow, COLORREF c, float alpha) {
        if (sh.a.x == sh.b.x && sh.a.y == sh.b.y)
            e.disc(sh.a, std::max(sh.ra, sh.rb) + grow, c, alpha);
        else
            e.capsule(sh.a, sh.b, sh.ra + grow, sh.rb + grow, c, alpha);
    }
    void flush(Engine& e, float rimW, COLORREF rim, float rimA) {
        if (rimW > 0.0f)
            for (int i = 0; i < n; ++i) one(e, s[i], rimW, rim, rimA);
        for (int i = 0; i < n; ++i) one(e, s[i], 0.0f, s[i].c, 1.0f);
        n = 0;
    }
};

// ------------------------------------------------------------------ the cat
class Cat : public Actor {
    enum State { WALK, CROUCH, JUMP, SIT, LOAF, SLEEP, STRETCH };

    // --- locomotion
    int   state = WALK;
    float stT = 0;            // seconds in the current state
    float x = 0;              // body centre, pixels
    int   row = 3;            // shelf: feet at row * ch
    float vx = 0;             // pixels / s
    int   dir = 1;            // wanted facing
    float face = 1;           // drawn facing (-1..1), eases through 0 when turning
    float phase = 0;          // gait phase, advanced by distance travelled
    float walkAmt = 0;

    // --- pose weights (0..1)
    float sit = 0, loaf = 0, crouch = 0, air = 0, stretch = 0, sleepAmt = 0;
    float pitch = 0;          // body pitch while airborne (rad, nose up > 0)
    float earBack = 0;

    // --- jump
    float jx0 = 0, jx1 = 0;
    int   jrow0 = 0, jrow1 = 0;
    float ju = 0;             // 0..1 progress
    float airY = 0;           // feet height while airborne, pixels
    float jvx = 0;            // horizontal speed of the current jump
    bool  pounce = false;
    V2    pounceP{};

    // --- paw swipe
    float    swipeT = -1;     // < 0: inactive
    CodeChar swipeChar{};
    bool     swipeLow = true; // letter is on the shelf row (below the feet) rather than the row above
    float    batTimer = 1.5f;
    int      bats = 0;

    // --- attention / idle
    float idleT = 0, leaveT = 0, wakeMeter = 0, pounceCd = 2.0f;
    V2    lastTarget{};
    V2    look{};             // smoothed look direction in cat space
    V2    lookPt{};
    float lookHold = 0;
    float glanceT = 3.0f, glanceHold = 0;
    V2    glancePt{};

    // --- little motions
    float blinkT = 2.0f, blinkAnim = 0, eyeBase = 1, eyeOpen = 1;
    float twitchT = 3.0f, twitchEnv = 0;
    float flick = 0;          // tail excitement from typing
    float swayPh = 0, flickPh = 0, breathPh = 0, wigglePh = 0, zPh = 0;

    static float unit(const Engine& e) { return clampf(e.ch, 6.0f, 64.0f) * kSize; }

    void setState(int s) { state = s; stT = 0; leaveT = 0; }

    // Jump trajectory (ballistic, recomputed every frame so zooming mid-air is harmless).
    void jumpParams(float ch, float s, float& y0, float& h1, float& g, float& T) const {
        y0 = (float)jrow0 * ch;
        float y1 = (float)jrow1 * ch;
        float top = std::min(y0, y1) - std::max(0.7f * s, 0.28f * std::fabs(jx1 - jx0));
        g = kGravity * s;
        h1 = y0 - top;
        float h2 = y1 - top;
        T = std::sqrt(2.0f * h1 / g) + std::sqrt(2.0f * h2 / g);
        if (T < 0.05f) T = 0.05f;
    }

    // Nearest untaken real character within paw reach on side `d`.
    bool findChar(Engine& e, float s, float ch, int d, CodeChar& out, bool& low) {
        float gy = (float)row * ch;
        float step = std::max(e.cw * 0.9f, 2.0f);
        for (int pass = 0; pass < 2; ++pass) {
            float py = pass == 0 ? gy + ch * 0.5f : gy - ch * 0.5f;
            float off = kBatReachMin * s;
            for (int k = 0; k < 12 && off <= kBatReachMax * s; ++k, off += step) {
                CodeChar c;
                if (e.charAt({ x + (float)d * off, py }, c) && !e.taken(c.pos)) {
                    out = c;
                    low = pass == 0;
                    return true;
                }
            }
        }
        return false;
    }

    void startSwipe(const CodeChar& c, bool low) {
        swipeChar = c;
        swipeLow = low;
        swipeT = 0;
    }

    // Point of the letter the paw aims at.
    V2 swipeContact(const Engine& e) const {
        return { swipeChar.p.x + e.cw * 0.5f, swipeChar.p.y + e.ch * (swipeLow ? 0.30f : 0.50f) };
    }

    void hitLetter(Engine& e, float s) {
        CodeChar c;
        if (!e.charAtPos(swipeChar.pos, c)) return;          // scrolled away or edited: a miss
        float k = clampf(e.ch, 6.0f, 64.0f) / 16.0f;
        V2 v{ (float)dir * frnd(kFlickVx0, kFlickVx1) * k, -frnd(kFlickVy0, kFlickVy1) * k };
        Letter* l = e.detach(c, LETTER_FALL, v);
        if (!l) return;
        l->spin = (float)dir * frnd(kSpin0, kSpin1) * (frnd() < 0.2f ? -1.0f : 1.0f);
        V2 cp = e.centreOf(c);
        for (int i = 0; i < 4; ++i)
            e.spark(cp, { (float)dir * frnd(40.0f, 160.0f) * k, -frnd(40.0f, 170.0f) * k }, c.color,
                    frnd(0.25f, 0.5f));
        ++bats;
        // watch it tumble over the edge
        lookPt = { cp.x + (float)dir * 2.5f * s, cp.y + 4.0f * s };
        lookHold = 0.9f;
        twitchEnv = 1.0f;
    }

    void updateSwipe(Engine& e, float s) {
        if (std::fabs(face - (float)dir) > 0.2f) return;      // finish turning first
        float prev = swipeT;
        swipeT += e.dt;
        if (prev < kSwipeHit && swipeT >= kSwipeHit) hitLetter(e, s);
        if (swipeT >= kSwipeDur) {
            swipeT = -1;
            batTimer = frnd(kBatMin, kBatMax) + std::min(1.5f, (float)bats * 0.12f);
        }
    }

    // Paw position (cat space) and forward lean for the current swipe.
    bool swipePose(const Engine& e, float s, float gy, V2& paw, float& lean) const {
        if (swipeT < 0) return false;
        V2 cw = swipeContact(e);
        V2 R{ 0.42f, 0.10f };
        V2 C{ (cw.x - x) * (float)dir / s, (gy - cw.y) / s };
        C.x = clampf(C.x, 0.3f, 1.5f);
        C.y = clampf(C.y, -0.6f, 0.9f);
        V2 Wd{ 0.28f, std::max(C.y, 0.0f) + 0.80f };
        V2 F{ C.x + 0.50f, C.y + 0.42f };
        float t = swipeT;
        if (t < kSwipeWind) {
            paw = lerp(R, Wd, smooth(t / kSwipeWind));
        } else if (t < kSwipeHit) {
            float k = (t - kSwipeWind) / (kSwipeHit - kSwipeWind);
            paw = lerp(Wd, C, k * k);
        } else if (t < kSwipeFollow) {
            float k = 1.0f - (t - kSwipeHit) / (kSwipeFollow - kSwipeHit);
            paw = lerp(C, F, 1.0f - k * k);
        } else {
            paw = lerp(F, R, smooth((t - kSwipeFollow) / (kSwipeDur - kSwipeFollow)));
        }
        float env = t < kSwipeFollow ? smooth(t / (kSwipeWind * 0.9f))
                                     : 1.0f - smooth((t - kSwipeFollow) / (kSwipeDur - kSwipeFollow));
        lean = env * (swipeLow ? 1.0f : 0.35f);
        return true;
    }

    void tryPounce(Engine& e, float s, float ch, int minRow, int maxRow) {
        if (e.typed.empty() || pounceCd > 0) return;
        V2 p = e.typed.back().p;
        int pr = clampi((int)std::floor(p.y / ch), minRow, maxRow);
        float dxp = p.x - x, a = std::fabs(dxp);
        if (a < 1.4f * s || a > kPounceRange * s || std::abs(pr - row) > 3) return;
        if (frnd() > kPounceChance) { pounceCd = 1.0f; return; }
        int sg = dxp < 0 ? -1 : 1;
        pounce = true;
        pounceP = p;
        jrow1 = pr;
        jx1 = p.x - (float)sg * 0.9f * s;
        dir = sg;
        swipeT = -1;
        pounceCd = frnd(kPounceCdMin, kPounceCdMax);
        setState(CROUCH);
    }

    void land(Engine& e, float s, float ch) {
        row = jrow1;
        x = jx1;
        crouch = 0.9f;                 // squash, springs back
        vx = jvx * 0.25f;
        if (pounce) {
            pounce = false;
            vx = 0;
            setState(SIT);
            batTimer = frnd(0.8f, 1.4f);
            CodeChar c;
            if (kPounceBats && e.charAt(pounceP, c) && !e.taken(c.pos)) {
                float gy = (float)row * ch;
                float fwd = (c.p.x + e.cw * 0.5f - x) * (float)dir;
                bool lowRow = c.p.y > gy - ch * 0.5f;
                if (fwd > 0.3f * s && fwd < 1.6f * s && std::fabs(c.p.y - (lowRow ? gy : gy - ch)) < ch * 0.6f)
                    startSwipe(c, lowRow);
            }
        } else {
            setState(WALK);
        }
    }

public:
    const wchar_t* name() const override { return L"Cat"; }

    void start(Engine& e) override {
        *this = Cat();
        float ch = std::max(e.ch, 4.0f);
        float s = unit(e);
        int maxRow = std::max(1, (int)std::floor(((float)e.H - 1.0f) / ch));
        int minRow = std::min(3, maxRow);
        bool fromRight = (rnd() & 1) != 0;
        // enter from the side that is further from the target: a longer walk-in
        if (e.W > 0) fromRight = e.target.x < (float)e.W * 0.5f;
        x = fromRight ? (float)e.W + 3.0f * s : -3.0f * s;
        dir = fromRight ? -1 : 1;
        face = (float)dir;
        row = clampi((int)std::floor(e.target.y / ch), minRow, maxRow);
        lastTarget = e.target;
        blinkT = frnd(1.0f, 3.0f);
        twitchT = frnd(1.5f, 4.0f);
    }

    void update(Engine& e) override {
        const float dt = e.dt;
        const float ch = std::max(e.ch, 4.0f);
        const float s = unit(e);
        const float Wf = (float)e.W;
        const int maxRow = std::max(1, (int)std::floor(((float)e.H - 1.0f) / ch));
        const int minRow = std::min(3, maxRow);
        const int tRow = clampi((int)std::floor(e.target.y / ch), minRow, maxRow);
        const float margin = std::min(1.3f * s, Wf * 0.5f);
        const float tX = clampf(e.target.x, margin, std::max(margin, Wf - margin));

        if (state != JUMP) row = clampi(row, minRow, maxRow);
        x = clampf(x, -4.0f * s, Wf + 4.0f * s);

        // ---- stimuli
        const bool typedNow = !e.typed.empty();
        if (typedNow) {
            flick = 1.0f;
            idleT = 0;
            if (twitchEnv < 0.2f) twitchEnv = 1.0f;
        }
        flick = std::max(flick * std::exp(-dt * 2.2f), clampf(e.typingRate / 9.0f, 0.0f, 0.7f));
        if (len(e.target - lastTarget) > 3.0f) { idleT = 0; lastTarget = e.target; }
        idleT += dt;
        pounceCd -= dt;
        stT += dt;

        const float dx = tX - x, adx = std::fabs(dx);
        const int sg = dx < 0 ? -1 : 1;
        const bool away = tRow != row || adx > kLeaveDist * s;

        switch (state) {
        case WALK: {
            float des = 0;
            float vmax = lerpf(kWalkSpeed, kRunSpeed, smooth((adx / s - 5.0f) / 6.0f)) * s;
            bool jumpNow = false;
            if (tRow != row) {
                if (adx > kJumpReach * s * 0.9f) des = (float)sg * vmax;
                else jumpNow = true;
            } else {
                float farBy = adx - kStopDist * s;
                if (farBy > 0) des = (float)sg * std::min(vmax, farBy * 5.0f + 0.8f * s);
                else if (std::fabs(vx) < 0.9f * s) {
                    setState(SIT);
                    batTimer = frnd(0.7f, 1.3f);
                    bats = 0;
                }
            }
            float up = (1.0f - sit) * (1.0f - stretch);
            des *= up * up;                                  // no sliding while still getting up
            approach(vx, des, 7.0f, dt);
            x += vx * dt;
            phase = fract(phase + std::fabs(vx) * dt / (kStride / kDuty * s));
            if (std::fabs(vx) > 0.4f * s) dir = vx > 0 ? 1 : -1;
            if (state == WALK) {
                if (jumpNow) { pounce = false; setState(CROUCH); }
                else if (x > -s && x < Wf + s) tryPounce(e, s, ch, minRow, maxRow);
            }
            break;
        }
        case CROUCH: {
            approach(vx, 0.0f, 12.0f, dt);
            x += vx * dt;
            phase = fract(phase + std::fabs(vx) * dt / (kStride / kDuty * s));
            if (!pounce) {
                if (tRow == row) { setState(WALK); break; }  // target came back: never mind
                if (adx > 0.3f * s) dir = sg;
            }
            if (stT >= (pounce ? kPounceCrouch : kCrouchTime)) {
                jx0 = x;
                jrow0 = row;
                if (!pounce) {
                    jrow1 = row + clampi(tRow - row, -kJumpUpRows, kJumpDownRows);
                    jx1 = x + clampf(dx, -kJumpReach * s, kJumpReach * s);
                }
                if (std::fabs(jx1 - jx0) > 0.2f * s) dir = jx1 > jx0 ? 1 : -1;
                ju = 0;
                airY = (float)row * ch;
                setState(JUMP);
            }
            break;
        }
        case JUMP: {
            jrow0 = clampi(jrow0, 0, maxRow);
            jrow1 = clampi(jrow1, minRow, maxRow);
            float y0, h1, g, T;
            jumpParams(ch, s, y0, h1, g, T);
            ju += dt / T;
            jvx = (jx1 - jx0) / T;
            if (ju >= 1.0f) { land(e, s, ch); break; }
            float tau = ju * T;
            float v0 = std::sqrt(2.0f * g * h1);
            airY = y0 - v0 * tau + 0.5f * g * tau * tau;
            float vy = -v0 + g * tau;
            x = lerpf(jx0, jx1, ju);
            vx = jvx;
            float want = clampf(std::atan2(-vy, std::fabs(jvx) + 4.0f * s), -0.75f, 0.75f);
            approach(pitch, want, 16.0f, dt);
            break;
        }
        case SIT: {
            approach(vx, 0.0f, 12.0f, dt);
            x += vx * dt;
            if (swipeT >= 0) { updateSwipe(e, s); break; }
            if (adx > 0.6f * s) dir = sg;                    // face whatever it follows
            if (away) {
                leaveT += dt;
                if (leaveT > kLeaveDelay) { setState(WALK); break; }
            } else leaveT = 0;
            tryPounce(e, s, ch, minRow, maxRow);
            if (state != SIT) break;
            batTimer -= dt;
            if (batTimer <= 0 && sit > 0.9f && std::fabs(face - (float)dir) < 0.15f) {
                CodeChar c;
                bool low = true;
                if (findChar(e, s, ch, dir, c, low)) startSwipe(c, low);
                else if (findChar(e, s, ch, -dir, c, low)) { dir = -dir; startSwipe(c, low); }
                else { batTimer = frnd(1.2f, 2.5f); twitchEnv = 1.0f; }
            }
            if (idleT > kLoafAfter && swipeT < 0) setState(LOAF);
            break;
        }
        case LOAF: {
            approach(vx, 0.0f, 12.0f, dt);
            if (away) {
                leaveT += dt;
                if (leaveT > kLeaveDelay) { setState(STRETCH); break; }
            } else leaveT = 0;
            if (idleT < 0.05f && stT > 1.5f) {               // something moved nearby: sit back up
                setState(SIT);
                batTimer = frnd(0.9f, 1.6f);
                twitchEnv = 1.0f;
                break;
            }
            if (idleT > kSleepAfter) { setState(SLEEP); wakeMeter = 0; }
            break;
        }
        case SLEEP: {
            vx = 0;
            wakeMeter = std::max(0.0f, wakeMeter - dt * 0.5f) + (float)e.typed.size();
            if (away) leaveT += dt; else leaveT = 0;
            if (leaveT > 0.6f || wakeMeter >= 4.0f) setState(STRETCH);
            break;
        }
        case STRETCH: {
            vx = 0;
            if (stT >= kStretchDur) setState(WALK);
            break;
        }
        }

        // ---- pose weights
        const bool seated = state == SIT || state == LOAF || state == SLEEP;
        const bool lying = state == LOAF || state == SLEEP;
        approach(sit, seated ? 1.0f : 0.0f, 9.0f, dt);
        approach(loaf, lying ? 1.0f : 0.0f, lying ? 4.0f : 7.0f, dt);
        approach(sleepAmt, state == SLEEP ? 1.0f : 0.0f, 2.5f, dt);
        approach(crouch, state == CROUCH ? 1.0f : 0.0f, state == CROUCH ? 14.0f : 9.0f, dt);
        approach(air, state == JUMP ? 1.0f : 0.0f, state == JUMP ? 20.0f : 16.0f, dt);
        if (state != JUMP) approach(pitch, 0.0f, 14.0f, dt);
        approach(earBack, state == CROUCH ? 1.0f : (state == JUMP ? 0.55f : 0.0f), 12.0f, dt);
        float stW = 0;
        if (state == STRETCH) {
            float k = clampf(stT / kStretchDur, 0.0f, 1.0f);
            stW = smooth(k / 0.3f) * (1.0f - smooth((k - 0.65f) / 0.35f));
        }
        approach(stretch, stW, 14.0f, dt);
        approach(walkAmt, (state == WALK || state == CROUCH) ? clampf(std::fabs(vx) / (2.0f * s), 0.0f, 1.0f) : 0.0f,
                 10.0f, dt);
        float turn = dt * 7.0f;
        face += clampf((float)dir - face, -turn, turn);

        // ---- eyes
        blinkT -= dt;
        if (blinkT <= 0) { blinkAnim = 0.16f; blinkT = frnd() < 0.2f ? 0.3f : frnd(1.8f, 5.5f); }
        float baseT = state == SLEEP ? 0.0f : (state == LOAF ? 0.55f : 1.0f);
        approach(eyeBase, baseT, state == SLEEP ? 1.6f : 7.0f, dt);
        eyeOpen = eyeBase;
        if (blinkAnim > 0) {
            eyeOpen *= std::fabs(2.0f * (blinkAnim / 0.16f) - 1.0f);
            blinkAnim -= dt;
        }

        // ---- ears
        twitchT -= dt;
        if (twitchT <= 0) { twitchEnv = 1.0f; twitchT = frnd(2.0f, 7.0f); }
        twitchEnv *= std::exp(-dt * 6.0f);

        // ---- where it looks
        V2 headW{ x + (float)dir * 0.9f * s, (state == JUMP ? airY : (float)row * ch) - 1.6f * s };
        V2 L = e.target;
        if (lookHold > 0) lookHold -= dt;
        if (glanceHold > 0) glanceHold -= dt;
        if (swipeT >= 0 && swipeT < kSwipeHit) L = swipeContact(e);
        else if (lookHold > 0) L = lookPt;
        else if (pounce) L = pounceP;
        else if (flick > 0.35f && !e.mouseInside) L = e.caret;
        else if (state == SIT) {
            glanceT -= dt;
            if (glanceT <= 0) {
                glanceT = frnd(2.5f, 6.0f);
                glanceHold = frnd(0.5f, 1.1f);
                glancePt = { headW.x + frnd(-6.0f, 6.0f) * s, headW.y + frnd(-3.0f, 2.0f) * s };
            }
            if (glanceHold > 0) L = glancePt;
        }
        V2 lv{ (L.x - headW.x) * (float)dir, -(L.y - headW.y) };
        float ld = len(lv);
        V2 lookT = norm(lv) * std::min(1.0f, ld / (4.0f * s));
        if (lookT.x < -0.35f) lookT.x = -0.35f;              // no owl necks
        if (state == SLEEP) lookT = { 0.0f, -0.3f };
        approach(look.x, lookT.x, 9.0f, dt);
        approach(look.y, lookT.y, 9.0f, dt);

        // ---- phases
        swayPh = std::fmod(swayPh + dt * (2.3f + 2.5f * walkAmt + 2.0f * flick), 2.0f * kPi * 64.0f);
        flickPh = std::fmod(flickPh + dt * 17.0f, 2.0f * kPi * 64.0f);
        breathPh = std::fmod(breathPh + dt * lerpf(2.4f, 1.5f, sleepAmt), 2.0f * kPi);
        wigglePh = std::fmod(wigglePh + dt * 30.0f, 2.0f * kPi);
        zPh = fract(zPh + dt * 0.42f);
    }

    void draw(Engine& e) override {
        const float s = unit(e);
        const float ch = std::max(e.ch, 4.0f);
        // nothing to draw while still far outside the view
        if (x < -6.0f * s || x > (float)e.W + 6.0f * s) return;

        const float gy = state == JUMP ? airY : (float)row * ch;
        const float f = face;
        auto Wp = [&](V2 l) { return V2{ x + l.x * s * f, gy - l.y * s }; };

        // ---- colours
        const COLORREF fill   = e.dark ? RGB(9, 9, 12) : RGB(24, 24, 29);
        const COLORREF farCol = e.dark ? RGB(24, 25, 32) : mix(fill, e.bg, 0.24f);
        const COLORREF rim    = e.dark ? RGB(205, 212, 236) : e.bg;
        const float    rimA   = e.dark ? 0.85f : 0.9f;
        const float    rimW   = e.dark ? std::max(1.1f, 0.06f * s) : std::max(1.0f, 0.045f * s);
        const COLORREF eyeCol = RGB(200, 255, 80);

        // ---- skeleton, cat space: x forward, y up from the shelf, 1 = s pixels
        V2 paw{};
        float lean = 0;
        const bool swiping = swipePose(e, s, gy, paw, lean);

        V2 hip{ -0.80f, 1.00f }, sh{ 0.75f, 1.02f }, hOff{ 0.50f, 0.42f };
        float rHip = 0.40f, rSh = 0.38f;
        const float ph2 = phase * 4.0f * kPi;
        hip.y += 0.035f * walkAmt * std::sin(ph2);
        sh.y  += 0.035f * walkAmt * std::sin(ph2 + 1.3f);
        // crouch (anticipation, landing squash) with the pre-pounce wiggle
        hip.y -= 0.20f * crouch;
        sh.y  -= 0.40f * crouch;
        sh.x  += 0.05f * crouch;
        hOff = hOff + V2{ 0.08f, -0.12f } * crouch;
        const float wig = state == CROUCH ? crouch * (pounce ? 1.0f : 0.45f) : 0.0f;
        hip.x += 0.055f * wig * std::sin(wigglePh);
        hip.y += 0.030f * wig * std::cos(wigglePh);
        // stretch: front down, rump up
        sh  = sh + V2{ 0.22f, -0.52f } * stretch;
        hip = hip + V2{ 0.0f, 0.12f } * stretch;
        hOff = hOff + V2{ 0.05f, 0.14f } * stretch;
        // sit
        hip = lerp(hip, { -0.50f, 0.50f }, sit);
        sh  = lerp(sh, { 0.22f, 1.26f }, sit);
        hOff = lerp(hOff, { 0.30f, 0.55f }, sit);
        rHip = lerpf(rHip, 0.50f, sit);
        rSh  = lerpf(rSh, 0.36f, sit);
        // lean into the swipe
        sh = sh + V2{ 0.40f, -0.50f } * lean;
        hOff = hOff + V2{ 0.18f, -0.32f } * lean;
        // loaf / sleep
        hip = lerp(hip, { -0.70f, 0.46f }, loaf);
        sh  = lerp(sh, { 0.55f, 0.50f }, loaf);
        hOff = lerp(hOff, { 0.46f, 0.30f }, loaf);
        rHip = lerpf(rHip, 0.46f, loaf);
        rSh  = lerpf(rSh, 0.45f, loaf);
        hOff.y -= 0.20f * sleepAmt;
        // breathing
        const float br = std::sin(breathPh);
        sh.y += 0.015f * sit * br;
        rHip *= 1.0f + 0.035f * loaf * br;
        rSh  *= 1.0f + 0.045f * loaf * br;
        // airborne pitch
        const float pa = pitch * air;
        if (pa != 0.0f) {
            V2 mid = (hip + sh) * 0.5f;
            hip = mid + rotv(hip - mid, pa);
            sh  = mid + rotv(sh - mid, pa);
            hOff = rotv(hOff, pa * 0.6f);
        }
        V2 headC = sh + hOff + V2{ look.x * 0.07f, look.y * 0.07f };
        const float rHead = 0.38f;

        Layer farL, nearL;

        // ---- tail
        V2 tailPts[kTailSegs + 1];
        {
            V2 tb = hip + rotv({ -0.40f, 0.10f - 0.32f * sit }, pa);
            float a0 = 2.75f, kc = -0.20f, tipK = 0.0f;
            a0 = lerpf(a0, 3.30f, sit);  kc = lerpf(kc, -0.02f, sit); tipK = lerpf(tipK, -0.60f, sit);
            a0 = lerpf(a0, 4.20f, loaf); kc = lerpf(kc, 0.33f, loaf);  tipK = lerpf(tipK, 0.0f, loaf);
            a0 = lerpf(a0, 2.95f, air) + pa; kc = lerpf(kc, -0.05f, air);
            float swayA = lerpf(lerpf(0.20f, 0.11f, walkAmt), 0.34f, sit);
            swayA = lerpf(swayA, 0.10f, loaf) * (1.0f - 0.8f * sleepAmt);
            const float tipBias = std::max(sit, loaf);       // seated: only the tip moves
            const float drag = clampf(vx * (float)dir / (10.0f * s), -1.0f, 1.0f) * 0.28f;
            const float seg = 0.25f;
            V2 p = tb;
            float a = a0;
            tailPts[0] = p;
            for (int i = 0; i < kTailSegs; ++i) {
                float w = (float)(i + 1) / (float)kTailSegs;
                float ws = lerpf(w, w * w, tipBias);
                float ai = a + swayA * ws * std::sin(swayPh - (float)i * 0.55f)
                             + 0.45f * flick * ws * std::sin(flickPh - (float)i * 0.8f)
                             + 0.30f * wig * w * std::sin(wigglePh * 0.5f + (float)i)
                             + drag * w;
                p = p + rot(ai) * seg;
                if (air < 0.3f && p.y < 0.10f) p.y = 0.10f;  // lies on the shelf
                tailPts[i + 1] = p;
                a += kc + tipK * w * w;
            }
            Layer& tl = loaf > 0.5f ? nearL : farL;          // a loaf wraps its tail in front
            if (loaf <= 0.5f)
                for (int i = 0; i < kTailSegs; ++i) {
                    float r0 = lerpf(0.130f, 0.075f, (float)i / (float)kTailSegs);
                    float r1 = lerpf(0.130f, 0.075f, (float)(i + 1) / (float)kTailSegs);
                    tl.cap(Wp(tailPts[i]), Wp(tailPts[i + 1]), r0 * s, r1 * s, fill);
                }
        }

        // ---- legs
        const V2 aB = hip + rotv({ 0.05f, -0.12f }, pa);
        const V2 aF = sh + rotv({ 0.0f, -0.15f }, pa);
        const float bone = 0.52f * (1.0f - 0.6f * loaf);
        const float uu = state == JUMP ? smooth(ju) : 1.0f;
        const float mid = state == JUMP ? std::sin(kPi * clampf(ju, 0.0f, 1.0f)) : 0.0f;

        // leg order: 0 far back, 1 far front, 2 near back, 3 near front
        static const float kLegPhase[4] = { 0.50f, 0.75f, 0.00f, 0.25f };
        for (int i = 0; i < 4; ++i) {
            const bool front = (i & 1) != 0, nearSide = i >= 2;
            const float depth = nearSide ? 0.0f : 0.09f;
            V2 at = front ? aF : aB;
            // planted gait foot
            float neutral = (front ? 0.78f : -0.82f) + depth;
            float p = fract(phase + kLegPhase[i]);
            V2 ft;
            if (p < kDuty) {
                ft = { neutral + kStride * (0.5f - p / kDuty), 0.10f };
            } else {
                float t = (p - kDuty) / (1.0f - kDuty);
                ft = { neutral + kStride * (smooth(t) - 0.5f), 0.10f + 0.28f * std::sin(kPi * t) };
            }
            ft = { lerpf(neutral, ft.x, walkAmt), lerpf(0.10f, ft.y, walkAmt) };
            if (front) ft.x += 0.48f * stretch;
            // seated / loafing feet
            ft = lerp(ft, { (front ? 0.42f : -0.02f) + depth, 0.10f }, sit);
            ft = lerp(ft, { (front ? 0.85f : -0.45f) + depth, 0.10f }, loaf);
            // airborne: push off, stretch out, reach for the landing
            if (air > 0.001f) {
                V2 off = front ? lerp({ 0.30f, -0.50f }, { 0.50f, -0.88f }, uu) + V2{ 0.35f, 0.20f } * mid
                               : lerp({ -0.45f, -0.85f }, { 0.10f, -0.62f }, uu) + V2{ -0.25f, 0.25f } * mid;
                off.x += depth;
                ft = lerp(ft, at + rotv(off, pa), air);
            }
            if (swiping && i == 3) ft = paw;

            V2 knee = ik(at, ft, bone, bone, front ? -1.0f : 1.0f);
            const COLORREF c = nearSide ? fill : farCol;
            Layer& L = nearSide ? nearL : farL;
            float rTh = front ? 0.19f : 0.24f + 0.13f * sit;
            L.cap(Wp(at), Wp(knee), rTh * s, 0.13f * s, c);
            L.cap(Wp(knee), Wp(ft), 0.13f * s, 0.095f * s, c);
            V2 toe = ft + rotv({ 0.15f, -0.01f }, pa * 0.6f);
            if (swiping && i == 3) toe = ft + norm(ft - knee) * 0.13f;   // paw points along the strike
            L.cap(Wp(ft), Wp(toe), 0.105f * s, 0.10f * s, c);
        }

        // ---- ears
        const float tw = twitchEnv * std::sin(twitchEnv * 14.0f);
        const V2 earShift = V2{ -0.24f, -0.20f } * earBack + V2{ -0.08f, -0.12f } * sleepAmt;
        {
            V2 base = headC + V2{ 0.15f, 0.22f };
            V2 tip = headC + V2{ 0.19f, 0.70f } + earShift + V2{ 0.05f * tw, 0.0f };
            farL.cap(Wp(base), Wp(tip), 0.17f * s, 0.03f * s, farCol);
        }

        // ---- body, neck, head
        nearL.cap(Wp(hip), Wp(sh), rHip * s, rSh * s, fill);
        nearL.cap(Wp(sh + V2{ 0.08f, 0.06f }), Wp(headC), 0.33f * s, 0.28f * s, fill);
        nearL.disc(Wp(headC), rHead * s, fill);
        nearL.disc(Wp(headC + V2{ 0.25f, -0.12f }), 0.20f * s, fill);          // muzzle
        {
            V2 base = headC + V2{ -0.13f, 0.20f };
            V2 tip = headC + V2{ -0.22f, 0.70f } + earShift + V2{ 0.13f * tw, 0.02f * tw };
            nearL.cap(Wp(base), Wp(tip), 0.17f * s, 0.03f * s, fill);
        }
        if (loaf > 0.5f)
            for (int i = 0; i < kTailSegs; ++i) {
                float r0 = lerpf(0.130f, 0.075f, (float)i / (float)kTailSegs);
                float r1 = lerpf(0.130f, 0.075f, (float)(i + 1) / (float)kTailSegs);
                nearL.cap(Wp(tailPts[i]), Wp(tailPts[i + 1]), r0 * s, r1 * s, fill);
            }

        farL.flush(e, rimW, rim, rimA);
        nearL.flush(e, rimW, rim, rimA);

        // ---- whiskers
        if (s >= 12.0f) {
            const COLORREF wc = e.dark ? rim : fill;
            V2 m = Wp(headC + V2{ 0.34f, -0.12f });
            static const V2 kW[3] = { { 0.40f, 0.12f }, { 0.44f, -0.03f }, { 0.38f, -0.17f } };
            for (int i = 0; i < 3; ++i)
                e.capsule(m, Wp(headC + V2{ 0.34f, -0.12f } + kW[i]), 0.55f, 0.4f, wc, 0.5f);
        }

        // ---- eyes
        {
            const float excite = std::max(crouch, air);
            const float af = std::fabs(f);
            const COLORREF lid = e.dark ? rim : RGB(96, 96, 108);
            for (int i = 0; i < 2; ++i) {
                float r = (i == 0 ? 0.105f : 0.085f) * s;
                V2 c = Wp(headC + V2{ (i == 0 ? 0.09f : 0.28f) + look.x * 0.035f, 0.05f + look.y * 0.035f });
                if (eyeOpen < 0.14f) {                       // closed: a content little line
                    e.capsule(c - V2{ r * af, -0.25f * r }, c + V2{ r * af, 0.25f * r }, 0.65f, 0.65f, lid, 0.85f);
                    continue;
                }
                float ry = r * eyeOpen;
                float hw = r * (1.0f - eyeOpen) * 0.7f;
                e.glow(c, r * 3.4f, eyeCol, 0.32f * eyeOpen);
                if (hw > 0.3f) e.capsule(c - V2{ hw, 0.0f }, c + V2{ hw, 0.0f }, ry, ry, eyeCol, 1.0f);
                else e.disc(c, ry, eyeCol, 1.0f);
                if (r > 1.7f) {                              // pupil: slit, round when excited
                    float pr = r * lerpf(0.24f, 0.62f, excite);
                    float phh = std::max(0.0f, ry * 0.85f - pr);
                    V2 pc = c + V2{ look.x * r * 0.25f * f, -look.y * r * 0.2f };
                    if (phh > 0.3f) e.capsule(pc - V2{ 0.0f, phh }, pc + V2{ 0.0f, phh }, pr, pr, RGB(8, 10, 8), 0.95f);
                    else e.disc(pc, std::min(pr, ry * 0.85f), RGB(8, 10, 8), 0.95f);
                }
            }
        }

        // ---- z z z
        if (sleepAmt > 0.05f) {
            const COLORREF zc = mix(e.fg, e.bg, 0.25f);
            V2 hw = Wp(headC + V2{ 0.1f, 0.5f });
            for (int i = 0; i < 3; ++i) {
                float p = fract(zPh + (float)i / 3.0f);
                V2 zp{ hw.x + f * (0.25f + 0.75f * p) * s + std::sin(p * 9.0f + (float)i) * 0.10f * s,
                       hw.y - (0.2f + 1.9f * p) * s };
                float a = std::sin(kPi * p) * 0.9f * sleepAmt;
                e.glyph(i == 1 ? L'Z' : L'z', zp, zc, a, 0.55f + 0.75f * p, 0.25f * std::sin(p * 6.0f + (float)i));
            }
        }
    }
};

} // namespace

Actor* createCat() { return new Cat(); }
