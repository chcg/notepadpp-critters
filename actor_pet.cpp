// Sprite pets: pixel-art animals loaded from a folder (pet.ini + sheet.png).
// They walk along the tops of text lines, hop between lines, follow the mouse
// or the caret, nap when bored and play with the code (knock, bark at or eat
// letters). The format is documented in pets/README.txt.

#include "engine.h"
#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <string>

namespace {

struct Anim {
    int row = -1, frames = 1, start = 0;
    float fps = 6;
    bool ok() const { return row >= 0; }
};

enum Effect { FX_NONE, FX_KNOCK, FX_BARK, FX_EAT };

struct PetDef {
    std::wstring name;
    Sprite sheet;
    int fw = 16, fh = 16;
    bool facesRight = true;
    float lines = 2.2f;      // sprite height, in text lines
    float speed = 6.0f;      // walking speed, in text lines per second
    int baseline = 0;        // empty source pixels under the feet
    Anim idle, walk, run, sit, sleep, action, jump;
    Effect effect = FX_KNOCK;
};

std::string trim(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

// "row 2, frames 4, fps 8, start 1" in any order.
Anim parseAnim(const std::string& v) {
    Anim a;
    auto num = [&](const char* key, float fallback) {
        size_t p = v.find(key);
        return p == std::string::npos ? fallback : (float)atof(v.c_str() + p + strlen(key));
    };
    a.row = (int)num("row", -1);
    a.frames = std::max(1, (int)num("frames", 1));
    a.start = std::max(0, (int)num("start", 0));
    a.fps = clampf(num("fps", 6), 0.2f, 60.0f);
    return a;
}

bool loadDef(const std::wstring& folder, PetDef& d) {
    FILE* f = nullptr;
    if (_wfopen_s(&f, (folder + L"\\pet.ini").c_str(), L"rb") || !f) return false;
    std::map<std::string, std::string> kv;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        std::string s = line;
        if (s.size() >= 3 && (unsigned char)s[0] == 0xEF) s = s.substr(3);   // UTF-8 BOM
        size_t c = s.find_first_of(";#");
        if (c != std::string::npos) s = s.substr(0, c);
        size_t eq = s.find('=');
        if (eq == std::string::npos) continue;
        std::string k = trim(s.substr(0, eq));
        std::transform(k.begin(), k.end(), k.begin(), [](char ch) { return (char)tolower((unsigned char)ch); });
        kv[k] = trim(s.substr(eq + 1));
    }
    fclose(f);

    std::string sheet = kv.count("sheet") ? kv["sheet"] : "sheet.png";
    if (sheet.find("..") != std::string::npos || sheet.find_first_of(":/\\") != std::string::npos) return false;
    wchar_t wide[260] = {};
    MultiByteToWideChar(CP_UTF8, 0, sheet.c_str(), -1, wide, 260);
    if (!loadSprite((folder + L"\\" + wide).c_str(), d.sheet)) return false;

    std::string name = kv.count("name") ? kv["name"] : "";
    wchar_t wname[40] = {};
    MultiByteToWideChar(CP_UTF8, 0, name.c_str(), -1, wname, 40);
    d.name = wname[0] ? wname : folder.substr(folder.find_last_of(L'\\') + 1).substr(0, 39);

    if (kv.count("frame")) sscanf_s(kv["frame"].c_str(), "%dx%d", &d.fw, &d.fh);
    if (d.fw < 1 || d.fh < 1 || d.fw > d.sheet.w || d.fh > d.sheet.h) return false;
    if (kv.count("faces")) d.facesRight = kv["faces"] != "left";
    if (kv.count("lines")) d.lines = clampf((float)atof(kv["lines"].c_str()), 0.5f, 8.0f);
    if (kv.count("speed")) d.speed = clampf((float)atof(kv["speed"].c_str()), 0.5f, 40.0f);
    if (kv.count("baseline")) d.baseline = std::max(0, std::min(d.fh - 1, atoi(kv["baseline"].c_str())));
    const std::string fx = kv.count("effect") ? kv["effect"] : "knock";
    d.effect = fx == "none" ? FX_NONE : fx == "bark" ? FX_BARK : fx == "eat" ? FX_EAT : FX_KNOCK;

    struct { const char* key; Anim* a; } anims[] = { { "idle", &d.idle }, { "walk", &d.walk }, { "run", &d.run },
        { "sit", &d.sit }, { "sleep", &d.sleep }, { "action", &d.action }, { "jump", &d.jump } };
    int cols = d.sheet.w / d.fw, rows = d.sheet.h / d.fh;
    for (auto& e : anims) {
        if (!kv.count(e.key)) continue;
        Anim a = parseAnim(kv[e.key]);
        if (a.row < 0 || a.row >= rows || a.start >= cols) continue;
        a.frames = std::min(a.frames, cols - a.start);
        *e.a = a;
    }
    if (!d.idle.ok() && !d.walk.ok()) return false;
    if (!d.idle.ok()) { d.idle = d.walk; d.idle.frames = 1; }
    if (!d.walk.ok()) d.walk = d.idle;
    return true;
}

enum State { WALK, HOP, IDLE, ACTION, SLEEP };

class Pet : public Actor {
    PetDef def;
    int index;
    float x = 0;
    int row = 3;
    int facing = 1;
    State state = WALK;
    float t = 0, animT = 0, idleFor = 0, nextAction = 2, excited = 0;
    // motion feel: real velocity (eases in and out), run with hysteresis, a personal
    // stroll around the meeting spot, a crouch before each hop and a settle after it
    float vx = 0, wander = 0, wanderT = 0, land = 0;
    bool running = false;
    static constexpr float CROUCH = 0.07f;
    V2 excitedAt{};
    // hop
    V2 hopFrom{}, hopTo{};
    float hopDur = 0.3f, hopHeight = 0;
    int hopRow = 0;
    // action
    intptr_t victim = -1;
    bool struck = false;
    float bark = 0;
    // eaten letters, waiting to be spat out
    struct Meal { Letter* l; float t; };
    std::vector<Meal> belly;
    Letter* mouthful = nullptr;
    float gulp = 0;

    int scaleFor(const Engine& e) const { return std::max(1, (int)std::lround(def.lines * e.ch / (float)def.fh)); }
    float width(const Engine& e) const { return (float)(def.fw * scaleFor(e)); }
    float footY(const Engine& e) const { return (float)row * e.ch; }
    V2 mouth(const Engine& e) const {
        return { x + (float)facing * width(e) * 0.38f, footY(e) - def.lines * e.ch * 0.45f };
    }

    void enter(State s) { state = s; t = 0; animT = 0; }

    // A little dust kicked up behind the feet.
    void dust(Engine& e, int n, float dir) {
        COLORREF c = mix(e.bg, e.fg, 0.5f);
        for (int i = 0; i < n; ++i)
            e.spark({ x - dir * width(e) * frnd(0.1f, 0.35f), footY(e) - 1.0f },
                    V2{ -dir * frnd(0.8f, 3.5f), -frnd(0.4f, 2.2f) } * e.ch, c, frnd(0.18f, 0.38f), 1.4f);
    }

    bool findVictim(Engine& e, CodeChar& out) {
        float half = width(e) * 0.5f;
        for (int pass = 0; pass < 2; ++pass) {
            float y = ((float)row - (pass == 0 ? 0.5f : -0.5f)) * e.ch;   // body level first, then underfoot
            for (int i = 0; i < 4; ++i) {
                V2 p = { x + (float)facing * (half + e.cw * (0.5f + (float)i)), y };
                if (e.charAt(p, out) && !e.taken(out.pos)) return true;
            }
        }
        return false;
    }

    void strike(Engine& e) {
        CodeChar c;
        if (!e.charAtPos(victim, c) || e.taken(c.pos)) return;
        V2 at = e.centreOf(c);
        if (def.effect == FX_EAT) {
            mouthful = e.detach(c, LETTER_HELD);
            gulp = 0;
            return;
        }
        float power = def.effect == FX_BARK ? 1.5f : 1.0f;
        if (Letter* l = e.detach(c, LETTER_FALL, { (float)facing * frnd(6.0f, 11.0f) * e.ch * power,
                                                    -frnd(9.0f, 14.0f) * e.ch * power })) {
            l->spin = (float)facing * frnd(6.0f, 13.0f);
        }
        for (int i = 0; i < 5; ++i)
            e.spark(at, V2{ (float)facing * frnd(2.0f, 8.0f), -frnd(2.0f, 9.0f) } * e.ch, c.color, frnd(0.2f, 0.45f));
        if (def.effect == FX_BARK) {
            bark = 0.5f;
            CodeChar c2;   // a bark blows away the neighbour too
            if (e.charAt(at + V2{ (float)facing * e.cw, 0 }, c2) && !e.taken(c2.pos))
                if (Letter* l = e.detach(c2, LETTER_FALL, { (float)facing * frnd(9.0f, 15.0f) * e.ch, -frnd(7.0f, 12.0f) * e.ch }))
                    l->spin = (float)facing * frnd(6.0f, 13.0f);
        }
    }

    void drop(Letter* l) {
        if (!l || l->dead || l->mode != LETTER_HELD) return;
        l->alpha = 1;
        l->age = 0;
        l->mode = l->home >= 0 ? LETTER_RETURN : LETTER_FADE;
    }

public:
    Pet(PetDef&& d, int idx) : def(std::move(d)), index(idx) {}
    const wchar_t* name() const override { return def.name.c_str(); }

    void start(Engine& e) override {
        stop(e);
        bool fromLeft = (hash3(index, 3, 1) & 1) != 0;
        x = fromLeft ? -width(e) : (float)e.W + width(e);
        facing = fromLeft ? 1 : -1;
        row = std::max(3, std::min((int)(e.H / e.ch) - 1, (int)(e.target.y / e.ch)));
        enter(WALK);
        vx = 0;
        running = false;
        wander = 0;
        wanderT = frnd(2.0f, 5.0f);
        land = 0;
        idleFor = 0;
        excited = 0;
        nextAction = frnd(1.2f, 3.0f);
        bark = 0;
    }

    void stop(Engine&) override {
        drop(mouthful);
        mouthful = nullptr;
        for (Meal& m : belly) drop(m.l);
        belly.clear();
    }

    void update(Engine& e) override {
        float dt = e.dt;
        t += dt;
        // Legs follow the real speed, so feet do not slide while speeding up or slowing down.
        float rate = 1.0f;
        if (state == WALK)
            rate = clampf(std::fabs(vx) / (def.speed * e.ch * (running ? 2.0f : 1.0f)), 0.3f, 1.5f);
        animT += dt * rate;
        land = std::max(0.0f, land - dt);
        if (state != SLEEP && (wanderT -= dt) <= 0) {
            wanderT = frnd(4.0f, 9.0f);
            wander = frnd(-5.0f, 5.0f) * e.cw;
        }
        bark = std::max(0.0f, bark - dt);
        excited = std::max(0.0f, excited - dt);

        // Freshly typed characters are irresistible for a moment.
        if (!e.typed.empty()) {
            excitedAt = e.typed.back().p;
            excited = 2.5f;
            idleFor = 0;
        }

        // Where it wants to be: next to the prey, each pet with its own spot.
        float spot = (float)((index * 4) % 9 - 4) * 4.0f * e.cw;
        V2 prey = excited > 0 ? excitedAt : e.target;
        int minRow = (int)std::ceil(def.lines) + 1, maxRow = std::max(minRow, (int)(e.H / e.ch) - 1);
        int goalRow = std::max(minRow, std::min(maxRow, (int)(prey.y / e.ch)));
        float goalX = clampf(prey.x + spot * (excited > 0 ? 0.6f : 1.0f) + (excited > 0 ? 0.0f : wander), width(e) * 0.5f, (float)e.W - width(e) * 0.5f);
        row = std::max(minRow, std::min(maxRow, row));
        float dx = goalX - x;

        switch (state) {
        case WALK: {
            if (row != goalRow && std::fabs(dx) < 14.0f * e.cw) {
                int step = std::max(-4, std::min(5, goalRow - row));
                hopRow = row + step;
                hopFrom = { x, footY(e) };
                float reach = clampf(dx, -6.0f * e.cw, 6.0f * e.cw);
                if (std::fabs(reach) > e.cw) facing = reach > 0 ? 1 : -1;
                hopTo = { x + reach, (float)hopRow * e.ch };
                hopDur = 0.26f + 0.05f * (float)std::abs(step);
                hopHeight = e.ch * (1.0f + 0.35f * (float)std::abs(step));
                vx = 0;
                enter(HOP);
                break;
            }
            float gap = std::fabs(dx);
            if (gap < 0.6f * e.cw && std::fabs(vx) < 2.5f * e.ch) { vx = 0; running = false; enter(IDLE); break; }
            int dir = dx > 0 ? 1 : -1;
            if (gap > e.cw && dir != facing) {
                if (std::fabs(vx) > def.speed * e.ch * 0.8f) dust(e, 4, (float)facing);   // skid on a turn
                facing = dir;
            }
            if (def.run.ok()) {
                if (!running && gap > 16.0f * e.cw) { running = true; dust(e, 3, (float)dir); }
                else if (running && gap < 7.0f * e.cw) running = false;
            }
            float top = def.speed * e.ch * (running ? 2.0f : 1.0f);
            float want = (float)dir * clampf(gap * 5.0f, 1.2f * e.ch, top);   // ease into the stop
            float acc = top * (want * vx < 0 ? 10.0f : 5.0f);                 // brake harder than it speeds up
            vx += clampf(want - vx, -acc * dt, acc * dt);
            float move = vx * dt;
            if (move * dx > 0 && std::fabs(move) > gap) move = dx;
            x += move;
            break;
        }
        case HOP:
            if (t >= hopDur + CROUCH) {
                x = hopTo.x;
                row = hopRow;
                land = 0.11f;
                dust(e, 3, 1.0f);
                dust(e, 3, -1.0f);
                enter(WALK);
            }
            break;
        case IDLE: {
            idleFor += dt;
            // Keeps an eye on the mouse (or the caret) while it waits.
            if (t > 0.6f && std::fabs(e.target.x - x) > 3.0f * e.cw) facing = e.target.x > x ? 1 : -1;
            if (row != goalRow || std::fabs(dx) > 3.0f * e.cw) {
                if (t > 0.15f) enter(WALK);
                break;
            }
            nextAction -= dt;
            if (nextAction <= 0) {
                nextAction = frnd(1.6f, 4.0f);
                CodeChar c;
                if (def.effect != FX_NONE && !mouthful && belly.size() < 6) {
                    bool found = findVictim(e, c);
                    if (!found) { facing = -facing; found = findVictim(e, c); }
                    if (found) {
                        victim = c.pos;
                        struck = false;
                        enter(ACTION);
                        break;
                    }
                }
            }
            if (def.sleep.ok() && idleFor > 14.0f + (float)(hash3(index, 2, 9) % 6)) enter(SLEEP);
            break;
        }
        case ACTION: {
            const Anim& a = def.action.ok() ? def.action : def.idle;
            float dur = std::max(0.5f, (float)a.frames / a.fps);
            if (!struck && t >= dur * 0.5f) { struck = true; strike(e); }
            if (t >= dur) enter(IDLE);
            break;
        }
        case SLEEP:
            if (row != goalRow || std::fabs(dx) > 8.0f * e.cw || excited > 0) { idleFor = 0; enter(WALK); }
            break;
        }

        // A letter being eaten slides into the mouth, waits in the belly, then is spat back home.
        if (mouthful) {
            if (mouthful->dead || mouthful->mode != LETTER_HELD) mouthful = nullptr;
            else {
                gulp += dt / 0.28f;
                mouthful->p = lerp(mouthful->p, mouth(e), std::min(1.0f, dt * 14.0f));
                mouthful->scale = std::max(0.15f, 1.0f - gulp);
                mouthful->angle += dt * 9.0f * (float)facing;
                if (gulp >= 1.0f) {
                    mouthful->alpha = 0;
                    belly.push_back({ mouthful, frnd(3.0f, 6.0f) });
                    mouthful = nullptr;
                }
            }
        }
        for (size_t i = 0; i < belly.size();) {
            Meal& m = belly[i];
            m.t -= dt;
            bool gone = m.l->dead || m.l->mode != LETTER_HELD;
            if (!gone && m.l->home < 0) { m.l->mode = LETTER_FADE; gone = true; }
            if (!gone && m.t <= 0) {
                m.l->p = mouth(e);
                m.l->scale = 0.3f;
                m.l->angle = 0;
                drop(m.l);
                gone = true;
            }
            if (gone) { belly[i] = belly.back(); belly.pop_back(); }
            else ++i;
        }
    }

    void draw(Engine& e) override {
        const Anim* a = &def.idle;
        if (state == WALK) a = running ? &def.run : &def.walk;
        else if (state == HOP) a = def.jump.ok() ? &def.jump : &def.walk;
        else if (state == ACTION && def.action.ok()) a = &def.action;
        else if (state == SLEEP) a = &def.sleep;
        else if (state == IDLE && def.sit.ok() && idleFor > 4.0f) a = &def.sit;
        int frame = (int)(animT * a->fps);
        frame = (state == ACTION || state == HOP) ? std::min(frame, a->frames - 1) : frame % a->frames;

        int scale = scaleFor(e);
        float w = (float)(def.fw * scale), h = (float)(def.fh * scale);
        V2 feet = { x, footY(e) };
        float lift = 0;
        if (state == HOP) {
            float k = clampf((t - CROUCH) / hopDur, 0.0f, 1.0f);
            feet = lerp(hopFrom, hopTo, k);
            lift = 4.0f * k * (1.0f - k) * hopHeight;
            if (t < CROUCH) lift = -(float)scale;      // crouches before the jump
        } else if (land > 0) {
            lift = -(float)scale;                      // and sinks a little on landing
        }
        // Contact shadow on the line it stands on.
        float sh = clampf(1.0f - std::max(0.0f, lift) / (e.ch * 3.0f), 0.25f, 1.0f);
        e.capsule({ feet.x - w * 0.28f * sh, feet.y }, { feet.x + w * 0.28f * sh, feet.y }, (float)scale * 0.9f,
                  (float)scale * 0.9f, RGB(0, 0, 0), (e.dark ? 0.35f : 0.16f) * sh, (float)scale);

        bool flip = (facing > 0) != def.facesRight;
        COLORREF halo = e.dark ? RGB(225, 228, 240) : RGB(255, 255, 255);
        e.sprite(def.sheet, (a->start + frame) * def.fw, a->row * def.fh, def.fw, def.fh,
                 feet.x - w * 0.5f, feet.y - lift - h + (float)(def.baseline * scale), scale, flip, 1.0f,
                 halo, e.dark ? 0.55f : 0.9f);

        if (state == SLEEP) {
            for (int i = 0; i < 3; ++i) {
                float k = std::fmod((float)e.time * 0.45f + (float)i * 0.33f, 1.0f);
                V2 p = { x + (float)facing * w * 0.3f + std::sin(k * 6.0f + (float)i) * e.cw * 0.5f + k * e.cw,
                         feet.y - h * 0.8f - k * e.ch * 1.8f };
                e.glyph(i == 1 ? L'Z' : L'z', p, e.fg, (1.0f - k) * 0.8f, 0.7f + 0.6f * k, 0.2f, true);
            }
        }
        if (bark > 0) {
            float k = 1.0f - bark / 0.5f;
            V2 p = mouth(e) + V2{ (float)facing * e.cw * (1.0f + 2.0f * k), -e.ch * 0.6f * k };
            e.glyph(L'!', p, RGB(255, 80, 60), 1.0f - k, 1.3f + k, 0.0f, true);
        }
    }
};

}   // namespace

Actor* createPet(const wchar_t* folder, int index) {
    PetDef d;
    if (!loadDef(folder, d)) return nullptr;
    return new Pet(std::move(d), index);
}
