// Typing sparks: every character you type bursts into sparks and a ghost of
// itself; type fast and a combo counter heats up next to the caret.

#include "engine.h"
#include <algorithm>
#include <cwchar>

namespace {

struct Pop { wchar_t ch; V2 p; float age; COLORREF c; };

COLORREF heat(float k) {   // 0 calm .. 1 on fire
    const COLORREF stops[] = { RGB(60, 190, 255), RGB(150, 110, 255), RGB(255, 70, 190), RGB(255, 190, 40) };
    k = clampf(k, 0.0f, 1.0f) * 3.0f;
    int i = std::min(2, (int)k);
    return mix(stops[i], stops[i + 1], k - (float)i);
}

class Sparks : public Actor {
    std::vector<Pop> pops;
    int combo = 0;
    float quiet = 0, bump = 0;

public:
    const wchar_t* name() const override { return L"Typing sparks"; }

    void start(Engine&) override {
        pops.clear();
        combo = 0;
        quiet = bump = 0;
    }

    void update(Engine& e) override {
        quiet += e.dt;
        bump = std::max(0.0f, bump - e.dt * 5.0f);
        if (quiet > 1.6f) combo = 0;
        for (const TypedChar& t : e.typed) {
            quiet = 0;
            bump = 1;
            ++combo;
            float k = (float)combo / 40.0f;
            COLORREF c = heat(k);
            if (pops.size() < 64) pops.push_back({ t.ch, t.p, 0.0f, c });
            int n = 6 + std::min(18, combo / 3);
            for (int i = 0; i < n; ++i) {
                V2 v = rot(frnd(-3.6f, 0.5f)) * (frnd(4.0f, 14.0f + 10.0f * clampf(k, 0, 1)) * e.ch);
                e.spark(t.p, v, frnd() < 0.3f ? RGB(255, 255, 255) : c, frnd(0.25f, 0.7f), frnd(1.2f, 2.4f));
            }
        }
        for (Pop& p : pops) p.age += e.dt;
        pops.erase(std::remove_if(pops.begin(), pops.end(), [](const Pop& p) { return p.age > 0.45f; }), pops.end());
    }

    void draw(Engine& e) override {
        for (const Pop& p : pops) {
            float k = p.age / 0.45f;
            e.glow(p.p, e.ch * (0.8f + 1.6f * k), p.c, 0.35f * (1.0f - k));
            e.glyph(p.ch, p.p - V2{ 0, e.ch * 0.6f * k }, p.c, 0.85f * (1.0f - k), 1.0f + 2.2f * k, 0.0f, true);
        }
        if (combo >= 8) {
            wchar_t text[16];
            int n = swprintf_s(text, L"x%d", combo);
            float k = (float)combo / 40.0f;
            float s = 1.25f + 0.35f * clampf(k, 0, 1) + 0.45f * bump;
            float fade = clampf(1.6f - quiet, 0.0f, 1.0f);
            V2 at = e.caret + V2{ e.cw * 3.0f, -e.ch * 1.5f };
            at.y = std::max(e.ch, at.y);
            at.x = std::min((float)e.W - e.cw * s * (float)(n + 1), at.x);
            at = at + V2{ frnd(-1.0f, 1.0f), frnd(-1.0f, 1.0f) } * (bump * 2.5f);
            COLORREF c = heat(k);
            e.glow(at + V2{ e.cw * s * n * 0.5f, 0 }, e.ch * 2.2f * s, c, 0.25f * fade);
            for (int i = 0; i < n; ++i)
                e.glyph(text[i], at + V2{ e.cw * s * (float)i, 0 }, c, fade, s, 0.0f, true);
        }
    }
};

}   // namespace

Actor* createSparks() { return new Sparks(); }
