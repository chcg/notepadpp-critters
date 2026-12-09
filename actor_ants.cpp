// Critters - the ant colony.
//
// A nest hole sits on the top edge of the view. Ants pour out of it in a wobbly
// single file, walk to a word near the mouse / caret, carry its letters home one
// by one over their heads, lay them out in a neat row beside the nest, admire the
// loot for a moment and then carry everything back and rebuild the word.
//
// Colony phases:  SEARCH -> RAID -> HOARD -> REBUILD -> REST -> SEARCH ...
// Everything is expressed in units of the text cell (e.ch / e.cw), so zooming
// and resizing just work; the word's pixel position is re-queried every frame.
#include "engine.h"

namespace {

// ------------------------------------------------------------------ tunables
const int   kAnts        = 34;     // colony size
const int   kMaxWord     = 18;     // longest run of characters taken in one raid
const int   kMinWord     = 2;
const float kAntLen      = 0.72f;  // nominal body length, in text-line heights
const float kWalk        = 6.0f;   // speeds, in line heights per second
const float kCarry       = 4.7f;
const float kPanic       = 11.5f;
const float kTurn        = 9.0f;   // rad / s
const float kGaitHz      = 7.5f;   // leg cycle cap (keeps the scuttle readable at 60 fps)
const float kEmergeGap   = 0.21f;  // seconds between ants leaving the nest at start
const float kRaidMax     = 26.0f;  // seconds before the raid stops taking new letters
const float kHoardTime   = 2.8f;   // seconds the loot is admired before it is carried back
const float kRestTime    = 1.4f;
const float kSearchEvery = 0.45f;  // seconds between word searches
const int   kProbeBudget = 30;     // charAt() calls per search
const float kFearRadius  = 3.6f;   // line heights around a MOVING mouse pointer
const int   kMaxScouts   = 4;      // ants attracted by typing
const float kCarryUp     = 0.64f;  // how far above the ant the letter rides (line heights)
const float kLiftTime    = 0.40f;
const float kDropTime    = 0.32f;
const float kTrailDots   = 0.10f;  // alpha of the pheromone trail (0 = off)
const float kPi          = 3.14159265f;

enum Phase { P_SEARCH, P_RAID, P_HOARD, P_REBUILD, P_REST };

enum Job {
    J_NEST,       // inside the nest, waiting to come out
    J_OUT,        // following the trail away from the nest
    J_IN,         // following the trail back
    J_TO_CHAR,    // raid: walking under its character
    J_LIFT,       // raid: hoisting the character
    J_TO_PILE,    // raid: walking to its place in the stockpile
    J_DROP,       // raid: putting the letter down
    J_FETCH,      // rebuild: walking to a stockpiled letter
    J_LIFT_PILE,  // rebuild: hoisting it
    J_TO_HOME,    // rebuild: walking under the letter's home cell
    J_MILL,       // wandering around a point
    J_SCOUT,      // investigating freshly typed text
    J_ENTER       // walking into the nest hole
};

enum SlotState { S_TEXT, S_CARRIED, S_PILED, S_RETURNING, S_DONE, S_LOST };

struct Slot {
    intptr_t pos = -1;      // document position
    V2       cell{};        // top-left pixel of its cell (tracked every frame)
    Letter*  L = nullptr;   // valid while we hold it (LETTER_HELD)
    int      state = S_DONE;
    int      ant = -1;      // ant that claimed it
    float    tilt = 0;      // resting angle in the stockpile
};

struct Ant {
    V2    p{};
    float ang = 0, v = 0;
    float gait = 0;         // leg cycle phase, radians
    float size = 1;
    float seed = 0;
    float jit = 0;          // personal lateral offset on the trail, -1..1
    int   job = J_NEST;
    float t = 0;            // seconds in the current job
    float timer = 0;        // job specific countdown
    float u = 0;            // trail parameter 0 (nest) .. 1 (word)
    int   slot = -1;
    bool  carrying = false;
    float emerge = 0;       // 0..1 scale while crawling out of / into the hole
    float panic = 0;
    float pause = 0, greetCd = 0;
    float alert = 0;        // seconds left of the "!" / "?" above its head
    wchar_t alertCh = L'!';
    V2    mill{};           // wander centre
    float millRx = 0, millRy = 0;
    V2    goal{};           // wander goal
    float repick = 0;
    int   then = J_IN;      // job after milling
    V2    from{};           // letter position at the start of a lift / drop
    float fromAng = 0;
    bool  major = false;    // big-headed soldier
};

inline float wrapAngle(float a) {
    while (a > kPi) a -= 2 * kPi;
    while (a < -kPi) a += 2 * kPi;
    return a;
}
inline float fractf(float x) { return x - std::floor(x); }
inline float maxf(float a, float b) { return a > b ? a : b; }
inline float minf(float a, float b) { return a < b ? a : b; }

class Ants : public Actor {
public:
    const wchar_t* name() const override { return L"Ants"; }

    // ------------------------------------------------------------- lifecycle
    void start(Engine& e) override {
        releaseAll();
        phase_ = P_SEARCH;
        phaseT_ = 0;
        searchT_ = 0.2f;
        nSlots_ = 0;
        lastWordPos_ = -1;
        sameRejects_ = 0;
        lmPos_ = -1;
        anchorIdx_ = 0;
        anchorFail_ = 0;
        rr_ = 0;
        fear_ = 0;
        haveMouse_ = false;
        trailVis_ = 0;
        ph1_ = frnd(0, 6.28f);
        ph2_ = frnd(0, 6.28f);
        trailEnd_ = viewClamp(e, e.target + V2{ 0, e.ch });
        scoutPt_ = trailEnd_;
        for (int i = 0; i < kAnts; ++i) {
            Ant& a = ants_[i];
            a = Ant();
            a.seed = frnd();
            a.jit = frnd(-1, 1);
            a.major = (i % 9) == 4;
            a.size = a.major ? frnd(1.22f, 1.32f) : frnd(0.86f, 1.12f);
            a.job = J_NEST;
            a.timer = 0.25f + (float)i * kEmergeGap + frnd(0, 0.12f);
            a.p = nestPos(e);
            slow_[i] = 1;
        }
    }

    void stop(Engine& e) override {
        (void)e;
        releaseAll();
        nSlots_ = 0;
        for (int i = 0; i < kAnts; ++i) { ants_[i].slot = -1; ants_[i].carrying = false; }
    }

    // ------------------------------------------------------------- update
    void update(Engine& e) override {
        validateLetters();
        if (e.W < 16 || e.H < 16 || e.ch < 2 || e.cw < 1) return;
        const float dt = e.dt;
        tm_ = (float)std::fmod(e.time, 1000.0);

        trackWord(e);

        // Fear: ants only mind a pointer that moves; they get used to a resting one.
        if (haveMouse_ && e.mouseInside && dt > 1e-4f) {
            float sp = len(e.mouse - prevMouse_) / dt;
            float stir = clampf(sp / (9.0f * e.ch), 0, 1);
            fear_ = maxf(fear_ * std::exp(-dt / 0.8f), stir);
        } else {
            fear_ *= std::exp(-dt / 0.8f);
        }
        prevMouse_ = e.mouse;
        haveMouse_ = e.mouseInside;

        updatePhase(e);
        recruitScouts(e);
        neighbours(e);
        for (int i = 0; i < kAnts; ++i) updateAnt(e, ants_[i], i);
        updatePile(e);

        bool showTrail = phase_ == P_RAID || phase_ == P_HOARD || phase_ == P_REBUILD;
        trailVis_ += ((showTrail ? 1.0f : 0.0f) - trailVis_) * minf(1, dt * 2.0f);
    }

    // ------------------------------------------------------------- draw
    void draw(Engine& e) override {
        if (e.W < 16 || e.H < 16 || e.ch < 2 || e.cw < 1) return;
        drawNest(e);
        drawTrail(e);
        for (int i = 0; i < kAnts; ++i)
            if (ants_[i].job != J_NEST) drawAnt(e, ants_[i]);
        COLORREF mark = e.dark ? RGB(255, 214, 96) : RGB(206, 58, 26);
        for (int i = 0; i < kAnts; ++i) {
            const Ant& a = ants_[i];
            if (a.job == J_NEST || a.alert <= 0) continue;
            float k = clampf(a.alert * 4.0f, 0, 1);
            float pop = 1.0f - clampf((a.alert - 0.55f) * 5.0f, 0, 1);   // rises as it appears
            e.glyph(a.alertCh, a.p + V2{ 0, -e.ch * (0.55f + 0.3f * pop) }, mark, k, 0.8f, 0.0f, true);
        }
    }

private:
    Ant   ants_[kAnts];
    float slow_[kAnts] = {};
    Slot  slots_[kMaxWord];
    int   nSlots_ = 0;
    int   phase_ = P_SEARCH;
    float phaseT_ = 0;
    float searchT_ = 0;
    intptr_t lastWordPos_ = -1;
    int   sameRejects_ = 0;
    intptr_t lmPos_ = -1;       // landmark: a character near the word that we never take
    V2    lmCell_{};
    int   anchorIdx_ = 0;       // -1 = landmark, else slot index
    float anchorFail_ = 0;
    int   rr_ = 0;
    V2    trailEnd_{};
    float ph1_ = 0, ph2_ = 0;
    float trailVis_ = 0;
    V2    prevMouse_{};
    bool  haveMouse_ = false;
    float fear_ = 0;
    V2    scoutPt_{};
    float tm_ = 0;
    int   nText_ = 0, nCarried_ = 0, nPiled_ = 0, nReturning_ = 0;

    // ------------------------------------------------------------- geometry
    static V2 nestPos(const Engine& e) {
        float w = (float)e.W;
        return { clampf(w * 0.72f, 3.0f * e.ch, maxf(3.0f * e.ch, w - 3.0f * e.ch)), 0.7f * e.ch };
    }
    static V2 mouthPos(const Engine& e) { return nestPos(e) + V2{ 0, 1.0f * e.ch }; }

    static V2 viewClamp(const Engine& e, V2 p) {
        float w = (float)e.W, h = (float)e.H;
        return { clampf(p.x, minf(2 * e.ch, w * 0.5f), maxf(w - 2 * e.ch, w * 0.5f)),
                 clampf(p.y, minf(3 * e.ch, h * 0.5f), maxf(h - 1.2f * e.ch, h * 0.5f)) };
    }

    // Centre of stockpile place i: a neat row to the right of the nest, wrapping downwards.
    V2 pilePos(const Engine& e, int i) const {
        V2 n = nestPos(e);
        float x0 = n.x + 2.0f * e.ch;
        int perRow = (int)(((float)e.W - 0.6f * e.ch - x0) / e.cw);
        if (perRow < 3) perRow = 3;
        if (perRow > kMaxWord) perRow = kMaxWord;
        int row = i / perRow, col = i % perRow;
        return { x0 + ((float)col + 0.5f) * e.cw, n.y + 0.1f * e.ch + (float)row * 1.05f * e.ch };
    }

    // The shared wobbly path from the nest mouth (u=0) to the word (u=1).
    V2 trailPt(const Engine& e, float u, float lat) const {
        V2 m = mouthPos(e);
        V2 d = trailEnd_ - m;
        float L = len(d);
        if (L < 1.0f) return m;
        V2 dir = d * (1.0f / L);
        V2 n = perp(dir);
        float uu = clampf(u, 0, 1);
        float s = uu * L / e.ch;
        float env = smooth(uu * 5.0f) * smooth((1.0f - uu) * 5.0f) * clampf(L / (8.0f * e.ch), 0, 1);
        float w = (std::sin(s / 4.6f + ph1_) * 0.85f + std::sin(s / 1.9f + ph2_) * 0.30f) * e.ch * env;
        return m + dir * (uu * L) + n * (w + lat);
    }
    float trailLen(const Engine& e) const { return maxf(len(trailEnd_ - mouthPos(e)), e.ch); }

    float nearestU(const Engine& e, V2 p) const {
        float best = 1e30f, bu = 0;
        for (int k = 0; k <= 12; ++k) {
            float u = (float)k / 12.0f;
            V2 d = trailPt(e, u, 0) - p;
            float q = dot(d, d);
            if (q < best) { best = q; bu = u; }
        }
        return bu;
    }

    V2 wordAnchor(const Engine& e) const {
        if (nSlots_ <= 0) return trailEnd_;
        const Slot& a = slots_[0];
        const Slot& b = slots_[nSlots_ - 1];
        return { (a.cell.x + b.cell.x) * 0.5f + e.cw * 0.5f, a.cell.y + e.ch * 1.6f };
    }
    V2 underCell(const Engine& e, const Slot& s) const {
        return { s.cell.x + e.cw * 0.5f, s.cell.y + e.ch * (0.5f + kCarryUp) };
    }

    V2 carryPos(const Engine& e, const Ant& a) const {
        return { a.p.x + std::cos(a.ang) * 0.12f * e.ch,
                 a.p.y - kCarryUp * e.ch + std::sin(a.gait * 2.0f) * 0.035f * e.ch };
    }
    float carryTilt(const Ant& a) const {
        float t = std::cos(a.ang) * 0.13f + std::sin(a.gait) * 0.06f;
        if (a.panic > 0) t += std::sin(tm_ * 31.0f + a.seed * 9.0f) * 0.22f;
        return t;
    }

    // ------------------------------------------------------------- letters
    static void letGo(Letter* L) {
        if (!L || L->dead) return;
        if (L->mode == LETTER_HELD) {
            L->mode = (L->home >= 0) ? LETTER_RETURN : LETTER_FADE;
            L->age = 0;
            L->v = { 0, 0 };
            L->spin = 0;
        }
    }
    void releaseAll() {
        for (int i = 0; i < nSlots_; ++i) {
            Slot& s = slots_[i];
            if (s.L) { letGo(s.L); s.L = nullptr; }
            if (s.state != S_LOST) s.state = S_DONE;
            s.ant = -1;
        }
    }
    // The user may edit the text under us: the engine then orphans / kills the letter.
    void validateLetters() {
        for (int i = 0; i < nSlots_; ++i) {
            Slot& s = slots_[i];
            if (!s.L) continue;
            Letter* L = s.L;
            if (L->dead) { s.L = nullptr; s.state = S_LOST; continue; }
            if (L->home < 0 || L->mode != LETTER_HELD) {
                if (L->mode == LETTER_HELD) { L->mode = LETTER_FADE; L->age = 0; }
                s.L = nullptr;
                s.state = S_LOST;
            }
        }
    }

    // ------------------------------------------------------------- word tracking
    // Scrolling moves the text under the ants. One anchor character is re-queried
    // every frame and its movement is applied to the whole word; a second query
    // walks round-robin over the slots to fix individual cells (zoom, wrapping).
    void trackWord(Engine& e) {
        if (nSlots_ <= 0) return;
        CodeChar c;
        intptr_t apos = -1;
        V2* acell = nullptr;
        if (anchorIdx_ < 0 && lmPos_ >= 0) { apos = lmPos_; acell = &lmCell_; }
        else {
            if (anchorIdx_ < 0 || anchorIdx_ >= nSlots_) anchorIdx_ = 0;
            apos = slots_[anchorIdx_].pos;
            acell = &slots_[anchorIdx_].cell;
        }
        if (apos >= 0 && e.charAtPos(apos, c)) {
            V2 d = c.p - *acell;
            if (dot(d, d) > 0.02f) {
                for (int i = 0; i < nSlots_; ++i) slots_[i].cell = slots_[i].cell + d;
                lmCell_ = lmCell_ + d;
                trailEnd_ = trailEnd_ + d;
            }
            *acell = c.p;
            anchorFail_ = 0;
        } else {
            anchorFail_ += e.dt;
            // try another candidate next frame: the landmark, then each slot in turn
            ++anchorIdx_;
            if (anchorIdx_ >= nSlots_) anchorIdx_ = (lmPos_ >= 0) ? -1 : 0;
        }
        rr_ = (rr_ + 1) % nSlots_;
        if (rr_ != anchorIdx_ && slots_[rr_].state != S_LOST && e.charAtPos(slots_[rr_].pos, c))
            slots_[rr_].cell = c.p;
    }

    bool probe(Engine& e, int col, float y, int& budget, CodeChar& c) const {
        if (budget <= 0) return false;
        float x = e.gridX0() + ((float)col + 0.5f) * e.cw;
        if (x < 0 || x >= (float)e.W) return false;
        V2 n = nestPos(e);
        if (y < 2.4f * e.ch && x > n.x - 2.5f * e.ch) return false;   // the nest's own yard
        --budget;
        if (!e.charAt(V2{ x, y }, c)) return false;
        if (e.taken(c.pos)) return false;
        return true;
    }

    // Look for a run of characters on a row near the target. Bounded by kProbeBudget.
    bool findWord(Engine& e) {
        int budget = kProbeBudget;
        int rowI = (int)std::floor(e.target.y / e.ch);
        if (irnd(0, 2) != 0) rowI += irnd(-3, 3);
        float y = ((float)rowI + 0.5f) * e.ch;
        if (y < 0 || y > (float)e.H - 0.5f * e.ch) return false;
        int col0 = (int)std::floor((e.target.x - e.gridX0()) / e.cw) + irnd(-5, 5);

        CodeChar right[kMaxWord], left[kMaxWord];
        int hitCol = 0;
        bool hit = false;
        for (int k = 0; k < 8 && !hit; ++k) {
            hitCol = col0 + ((k & 1) ? (k + 1) / 2 : -(k / 2));
            hit = probe(e, hitCol, y, budget, right[0]);
        }
        if (!hit) return false;
        int nr = 1, nl = 0;
        while (nr < kMaxWord && probe(e, hitCol + nr, y, budget, right[nr])) ++nr;
        while (nl + nr < kMaxWord && probe(e, hitCol - 1 - nl, y, budget, left[nl])) ++nl;
        int n = nl + nr;
        if (n < kMinWord) return false;
        intptr_t firstPos = nl > 0 ? left[nl - 1].pos : right[0].pos;
        if (firstPos == lastWordPos_ && ++sameRejects_ < 5) return false;
        sameRejects_ = 0;
        lastWordPos_ = firstPos;

        for (int i = 0; i < n; ++i) {
            const CodeChar& c = i < nl ? left[nl - 1 - i] : right[i - nl];
            Slot& s = slots_[i];
            s = Slot();
            s.pos = c.pos;
            s.cell = c.p;
            s.state = S_TEXT;
            s.tilt = (hashf(i, (int)(c.pos & 0xFFFF), 7) - 0.5f) * 0.16f;
        }
        nSlots_ = n;
        for (int i = 0; i < kAnts; ++i) { ants_[i].slot = -1; ants_[i].carrying = false; }

        // A landmark that stays in the text, so scrolling can be followed even when
        // every character of the word is in the air.
        lmPos_ = -1;
        CodeChar lm;
        const int tryCol[4] = { hitCol + nr + 1, hitCol - nl - 2, hitCol, hitCol };
        const float tryY[4] = { y, y, y + e.ch, y - e.ch };
        for (int k = 0; k < 4 && lmPos_ < 0; ++k)
            if (probe(e, tryCol[k], tryY[k], budget, lm)) { lmPos_ = lm.pos; lmCell_ = lm.p; }
        anchorIdx_ = (lmPos_ >= 0) ? -1 : 0;
        anchorFail_ = 0;
        rr_ = 0;
        return true;
    }

    // ------------------------------------------------------------- colony brain
    int claim(int state, int antIdx) {
        for (int i = 0; i < nSlots_; ++i)
            if (slots_[i].state == state && slots_[i].ant < 0) { slots_[i].ant = antIdx; return i; }
        return -1;
    }
    bool unclaimed(int state) const {
        for (int i = 0; i < nSlots_; ++i)
            if (slots_[i].state == state && slots_[i].ant < 0) return true;
        return false;
    }
    void setPhase(int p) { phase_ = p; phaseT_ = 0; }

    void updatePhase(Engine& e) {
        phaseT_ += e.dt;
        nText_ = nCarried_ = nPiled_ = nReturning_ = 0;
        for (int i = 0; i < nSlots_; ++i) {
            switch (slots_[i].state) {
            case S_TEXT: ++nText_; break;
            case S_CARRIED: ++nCarried_; break;
            case S_PILED: ++nPiled_; break;
            case S_RETURNING: ++nReturning_; break;
            default: break;
            }
        }
        V2 want = trailEnd_;
        switch (phase_) {
        case P_SEARCH:
            want = viewClamp(e, e.target + V2{ 0, e.ch });
            searchT_ -= e.dt;
            if (searchT_ <= 0) {
                searchT_ = kSearchEvery;
                if (findWord(e)) {
                    ph1_ = frnd(0, 6.28f);
                    ph2_ = frnd(0, 6.28f);
                    setPhase(P_RAID);
                }
            }
            break;
        case P_RAID:
            want = wordAnchor(e);
            // out of time, or the word scrolled away: leave what is still in the text
            if (phaseT_ > kRaidMax || (anchorFail_ > 1.2f && nText_ > 0)) {
                bool hard = phaseT_ > kRaidMax + 18.0f;
                for (int i = 0; i < nSlots_; ++i)
                    if (slots_[i].state == S_TEXT && (slots_[i].ant < 0 || hard)) slots_[i].state = S_DONE;
            }
            if (nText_ == 0 && nCarried_ == 0) setPhase(nPiled_ > 0 ? P_HOARD : P_REST);
            break;
        case P_HOARD:
            want = wordAnchor(e);
            if (phaseT_ > kHoardTime) setPhase(P_REBUILD);
            break;
        case P_REBUILD:
            want = wordAnchor(e);
            if (phaseT_ > 50.0f) releaseAll();   // safety net: let the engine fly them home
            if (nPiled_ == 0 && nReturning_ == 0) setPhase(P_REST);
            break;
        default: // P_REST
            want = wordAnchor(e);
            if (phaseT_ > kRestTime) {
                releaseAll();
                nSlots_ = 0;
                for (int i = 0; i < kAnts; ++i) { ants_[i].slot = -1; ants_[i].carrying = false; }
                searchT_ = 0;
                setPhase(P_SEARCH);
            }
            break;
        }
        trailEnd_ = lerp(trailEnd_, want, 1.0f - std::exp(-e.dt * 3.5f));
    }

    // Freshly typed characters smell interesting: the nearest idle ants run over.
    void recruitScouts(Engine& e) {
        if (e.typed.empty()) return;
        scoutPt_ = e.typed.back().p;
        int count = 0;
        for (int i = 0; i < kAnts; ++i)
            if (ants_[i].job == J_SCOUT) { ++count; ants_[i].timer = maxf(ants_[i].timer, 1.6f); }
        for (int added = 0; count < kMaxScouts && added < 2; ++added, ++count) {
            int best = -1;
            float bd = 1e30f;
            for (int i = 0; i < kAnts; ++i) {
                const Ant& a = ants_[i];
                if (a.carrying || a.slot >= 0 || a.emerge < 0.9f) continue;
                if (a.job != J_OUT && a.job != J_IN && a.job != J_MILL) continue;
                V2 d = a.p - scoutPt_;
                float q = dot(d, d);
                if (q < bd) { bd = q; best = i; }
            }
            if (best < 0) break;
            Ant& a = ants_[best];
            a.job = J_SCOUT;
            a.t = 0;
            a.timer = frnd(2.2f, 3.6f);
            a.alert = 0.8f;
            a.alertCh = L'!';
            a.goal = scoutPt_;
            a.repick = 0;
        }
    }

    // Queueing behind the ant ahead, and a quick antenna greeting when two meet head-on.
    void neighbours(Engine& e) {
        const float r = 0.62f * e.ch, r2 = r * r;
        for (int i = 0; i < kAnts; ++i) slow_[i] = 1;
        for (int i = 0; i < kAnts; ++i) {
            Ant& a = ants_[i];
            if (a.job == J_NEST) continue;
            V2 fa = rot(a.ang);
            for (int j = 0; j < kAnts; ++j) {
                if (j == i) continue;
                Ant& b = ants_[j];
                if (b.job == J_NEST) continue;
                V2 d = b.p - a.p;
                float q = dot(d, d);
                if (q > r2 || dot(d, fa) <= 0) continue;
                float facing = dot(fa, rot(b.ang));
                if (facing > 0.3f) {
                    slow_[i] = 0.55f;
                } else if (facing < -0.5f && j > i && !a.carrying && !b.carrying &&
                           a.panic <= 0 && b.panic <= 0 && a.greetCd <= 0 && b.greetCd <= 0 &&
                           (a.job == J_OUT || a.job == J_IN) && (b.job == J_OUT || b.job == J_IN)) {
                    float t = frnd(0.16f, 0.32f);
                    a.pause = b.pause = t;
                    a.greetCd = frnd(3.0f, 7.0f);
                    b.greetCd = frnd(3.0f, 7.0f);
                }
            }
        }
    }

    // ------------------------------------------------------------- one ant
    void startMill(Ant& a, V2 centre, float rx, float ry, float secs, int then) {
        a.job = J_MILL;
        a.t = 0;
        a.timer = secs;
        a.mill = centre;
        a.millRx = rx;
        a.millRy = ry;
        a.then = then;
        a.repick = 0;
        a.goal = a.p;
    }
    void setJob(Ant& a, int job) { a.job = job; a.t = 0; }

    // Back at the nest with nothing to carry: what next?
    void atNest(Ant& a, int idx) {
        if (phase_ == P_REBUILD) {
            int s = claim(S_PILED, idx);
            if (s >= 0) { a.slot = s; setJob(a, J_FETCH); return; }
        }
        if (phase_ == P_RAID && unclaimed(S_TEXT)) { a.u = 0; setJob(a, J_OUT); return; }
        setJob(a, J_ENTER);
    }

    void emergeAnt(Engine& e, Ant& a, int idx) {
        V2 n = nestPos(e);
        a.p = n + V2{ frnd(-0.15f, 0.15f) * e.ch, frnd(0.0f, 0.1f) * e.ch };
        a.ang = kPi * 0.5f + frnd(-0.7f, 0.7f);
        a.v = 0;
        a.emerge = 0.2f;
        a.panic = 0;
        a.pause = 0;
        a.slot = -1;
        a.carrying = false;
        a.u = 0;
        a.jit = frnd(-1, 1);
        if (phase_ == P_REBUILD) {
            int s = claim(S_PILED, idx);
            if (s >= 0) { a.slot = s; setJob(a, J_FETCH); return; }
        }
        if (phase_ == P_HOARD && nSlots_ > 0 && frnd() < 0.7f) {
            // come out and admire the loot
            V2 c = (pilePos(e, 0) + pilePos(e, nSlots_ - 1)) * 0.5f + V2{ 0, 0.8f * e.ch };
            startMill(a, c, maxf(1.5f * e.ch, (float)nSlots_ * e.cw * 0.5f), 0.35f * e.ch,
                      frnd(1.2f, 2.6f), J_ENTER);
            return;
        }
        setJob(a, J_OUT);
    }

    void wander(Engine& e, Ant& a, V2 centre, float rx, float ry) {
        a.repick -= e.dt;
        V2 d = a.goal - a.p;
        if (a.repick <= 0 || dot(d, d) < (0.25f * e.ch) * (0.25f * e.ch)) {
            a.goal = centre + V2{ frnd(-1, 1) * rx, frnd(-1, 1) * ry };
            a.repick = frnd(0.35f, 0.9f);
            if (frnd() < 0.28f) a.pause = frnd(0.15f, 0.45f);   // stop and sniff
        }
    }

    void updateAnt(Engine& e, Ant& a, int idx) {
        const float dt = e.dt, ch = e.ch;
        if (a.job == J_NEST) {
            a.timer -= dt;
            if (a.timer <= 0) emergeAnt(e, a, idx);
            return;
        }
        a.t += dt;
        if (a.pause > 0) a.pause -= dt;
        if (a.greetCd > 0) a.greetCd -= dt;
        if (a.alert > 0) a.alert -= dt;

        // Is the slot this ant works on still there? (edited text, timeouts)
        if (a.slot >= 0) {
            bool ok = a.slot < nSlots_ && slots_[a.slot].ant == idx;
            if (ok) {
                const Slot& s = slots_[a.slot];
                if (s.state == S_LOST || s.state == S_DONE) ok = false;
                if (a.carrying && !s.L) ok = false;
            }
            if (!ok) {
                if (a.slot < nSlots_ && slots_[a.slot].ant == idx) slots_[a.slot].ant = -1;
                bool had = a.carrying;
                a.slot = -1;
                a.carrying = false;
                if (a.job != J_OUT && a.job != J_IN && a.job != J_MILL && a.job != J_SCOUT && a.job != J_ENTER)
                    startMill(a, a.p, 1.2f * ch, 0.8f * ch, frnd(0.6f, 1.3f), J_IN);
                if (had) { a.alert = 0.9f; a.alertCh = L'?'; }   // "where did my letter go?"
            }
        }
        Slot* s = a.slot >= 0 ? &slots_[a.slot] : nullptr;

        const bool busy = a.job == J_LIFT || a.job == J_DROP || a.job == J_LIFT_PILE;

        // Scatter from a moving pointer.
        if (e.mouseInside && fear_ > 0.12f && !busy) {
            V2 d = a.p - e.mouse;
            float R = kFearRadius * ch * (0.45f + 0.55f * fear_);
            if (dot(d, d) < R * R) a.panic = maxf(a.panic, 0.3f + 0.4f * a.seed);
        }

        V2 goal = a.p;
        float vmax = (a.carrying ? kCarry : kWalk) * ch;
        float turn = kTurn;
        bool still = false, slowArrive = true;
        const bool panicking = a.panic > 0 && !busy;

        if (panicking) {
            a.panic -= dt;
            a.pause = 0;
            V2 away = norm(a.p - e.mouse);
            if (dot(away, away) < 0.5f) away = rot(a.seed * 6.28f);
            V2 zig = perp(away) * (std::sin(tm_ * 17.0f + a.seed * 40.0f) * 0.75f);
            goal = a.p + norm(away + zig) * (3.0f * ch);
            vmax = kPanic * ch;
            turn = kTurn * 2.2f;
            slowArrive = false;
        } else switch (a.job) {
        case J_OUT:
        case J_IN: {
            const float sign = a.job == J_OUT ? 1.0f : -1.0f;
            float lat = (sign * 0.20f + a.jit * 0.26f + std::sin(tm_ * 1.3f + a.seed * 20.0f) * 0.12f) * ch;
            V2 carrot = trailPt(e, a.u, lat);
            float d = len(carrot - a.p);
            float k = clampf(1.8f - d / ch, 0.0f, 1.8f);   // the carrot waits for stragglers
            a.u += sign * vmax * dt / trailLen(e) * k;
            goal = carrot;
            slowArrive = false;
            if (a.job == J_OUT && a.u >= 1.0f) {
                a.u = 1.0f;
                if (a.carrying && s) {
                    setJob(a, J_TO_HOME);
                } else {
                    int got = phase_ == P_RAID ? claim(S_TEXT, idx) : -1;
                    if (got >= 0) { a.slot = got; setJob(a, J_TO_CHAR); }
                    else {
                        float rx = maxf(1.6f * ch, (float)nSlots_ * e.cw * 0.5f + ch);
                        startMill(a, trailEnd_, rx, 0.8f * ch, frnd(0.9f, 2.4f), J_IN);
                    }
                }
            } else if (a.job == J_IN && a.u <= 0.0f) {
                a.u = 0.0f;
                if (a.carrying && s) setJob(a, J_TO_PILE);
                else atNest(a, idx);
            }
            break;
        }
        case J_TO_CHAR:
            if (!s) { setJob(a, J_IN); break; }
            goal = underCell(e, *s);
            if (len(goal - a.p) < 0.22f * ch || a.t > 7.0f) {
                CodeChar c{};
                Letter* L = nullptr;
                if (s->state == S_TEXT && e.charAtPos(s->pos, c)) L = e.detach(c, LETTER_HELD);
                if (L) {
                    s->cell = c.p;
                    s->L = L;
                    s->state = S_CARRIED;
                    a.carrying = true;
                    a.from = L->p;
                    a.fromAng = 0;
                    setJob(a, J_LIFT);
                } else {
                    s->state = S_LOST;   // gone, scrolled away or somebody else has it
                    s->ant = -1;
                    a.slot = -1;
                    startMill(a, a.p, 1.2f * ch, 0.8f * ch, frnd(0.5f, 1.2f), J_IN);
                }
            }
            break;
        case J_LIFT:
        case J_LIFT_PILE:
            still = true;
            if (a.t >= kLiftTime) {
                if (a.job == J_LIFT) { a.u = 1.0f; setJob(a, J_IN); }
                else { a.u = 0.0f; setJob(a, J_OUT); }
            }
            break;
        case J_TO_PILE:
            if (!s) { setJob(a, J_ENTER); break; }
            goal = pilePos(e, a.slot) + V2{ 0, kCarryUp * ch };
            if (len(goal - a.p) < 0.22f * ch || a.t > 7.0f) {
                a.from = s->L ? s->L->p : a.p;
                a.fromAng = s->L ? s->L->angle : 0.0f;
                setJob(a, J_DROP);
            }
            break;
        case J_DROP:
            still = true;
            if (a.t >= kDropTime) {
                if (s) {
                    if (s->L) { s->L->p = pilePos(e, a.slot); s->L->angle = s->tilt; s->L->scale = 1.0f; }
                    s->state = S_PILED;
                    s->ant = -1;
                }
                a.slot = -1;
                a.carrying = false;
                atNest(a, idx);
            }
            break;
        case J_FETCH:
            if (!s) { setJob(a, J_ENTER); break; }
            goal = pilePos(e, a.slot) + V2{ 0, kCarryUp * ch };
            if (len(goal - a.p) < 0.22f * ch || a.t > 7.0f) {
                if (s->L && s->state == S_PILED) {
                    s->state = S_RETURNING;
                    a.carrying = true;
                    a.from = s->L->p;
                    a.fromAng = s->L->angle;
                    setJob(a, J_LIFT_PILE);
                } else {
                    s->ant = -1;
                    a.slot = -1;
                    setJob(a, J_ENTER);
                }
            }
            break;
        case J_TO_HOME: {
            if (!s) { setJob(a, J_IN); break; }
            goal = underCell(e, *s);
            bool off = goal.x < -ch || goal.x > (float)e.W + ch || goal.y < -ch || goal.y > (float)e.H + ch;
            if (len(goal - a.p) < 0.25f * ch || a.t > 8.0f || off) {
                if (Letter* L = s->L) {
                    COLORREF col = L->color;
                    V2 lp = L->p;
                    letGo(L);   // LETTER_RETURN: the engine snaps it into its cell
                    for (int k = 0; k < 4; ++k)
                        e.spark(lp, V2{ frnd(-45.0f, 45.0f), frnd(-80.0f, -20.0f) }, col, frnd(0.3f, 0.6f), 1.4f);
                }
                s->L = nullptr;
                s->state = S_DONE;
                s->ant = -1;
                a.slot = -1;
                a.carrying = false;
                startMill(a, a.p, 1.2f * ch, 0.6f * ch, frnd(0.5f, 1.3f), J_IN);
            }
            break;
        }
        case J_MILL:
            a.timer -= dt;
            wander(e, a, a.mill, a.millRx, a.millRy);
            goal = a.goal;
            vmax *= 0.6f;
            if (a.timer <= 0) {
                if (a.then == J_ENTER) atNest(a, idx);
                else { a.u = nearestU(e, a.p); setJob(a, J_IN); }
            }
            break;
        case J_SCOUT: {
            a.timer -= dt;
            V2 d = scoutPt_ - a.p;
            if (dot(d, d) > (1.6f * ch) * (1.6f * ch)) {
                goal = scoutPt_ + V2{ a.jit * 0.6f * ch, (a.seed - 0.5f) * 0.8f * ch };
                vmax *= 1.45f;
                slowArrive = false;
            } else {
                wander(e, a, scoutPt_, 1.1f * ch, 0.8f * ch);
                goal = a.goal;
                vmax *= 0.65f;
            }
            if (a.timer <= 0) { a.u = nearestU(e, a.p); setJob(a, J_IN); }
            break;
        }
        case J_ENTER: {
            goal = nestPos(e);
            float d = len(goal - a.p);
            if (d < 0.9f * ch) a.emerge = minf(a.emerge, clampf(d / (0.9f * ch), 0.2f, 1.0f));
            if (d < 0.3f * ch || a.t > 6.0f) {
                a.job = J_NEST;
                a.timer = frnd(0.5f, 2.8f);
                a.emerge = 0;
                return;
            }
            break;
        }
        default: break;
        }

        if (a.job != J_ENTER || panicking) a.emerge = minf(1.0f, a.emerge + dt * 2.5f);

        // ---- steer and walk
        V2 to = goal - a.p;
        float dist = len(to);
        float da = dist > 0.01f ? wrapAngle(std::atan2(to.y, to.x) - a.ang) : 0.0f;
        const bool halted = still || a.pause > 0;
        if (!halted) {
            a.ang += clampf(da, -turn * dt, turn * dt);
            a.ang += std::sin(tm_ * (5.0f + 3.0f * a.seed) + a.seed * 50.0f) * 1.1f * dt;   // meander
        } else {
            a.ang += std::sin(tm_ * 13.0f + a.seed * 50.0f) * 0.9f * dt;                    // fidget
        }
        a.ang = wrapAngle(a.ang);
        float vt = halted ? 0.0f : vmax * (0.35f + 0.65f * maxf(0.0f, std::cos(da)));
        if (slowArrive) vt = minf(vt, dist * 7.0f);
        if (!panicking) vt *= slow_[idx];
        a.v += (vt - a.v) * minf(1.0f, dt * 12.0f);
        a.p = a.p + rot(a.ang) * (a.v * dt);

        float bodyLen = kAntLen * ch * a.size;
        float hz = clampf(a.v / (0.36f * bodyLen), 0.0f, panicking ? kGaitHz * 1.35f : kGaitHz);
        a.gait += 2.0f * kPi * hz * dt;
        if (a.gait > 200.0f * kPi) a.gait -= 200.0f * kPi;

        // ---- the letter over its head
        if (a.carrying && a.slot >= 0 && slots_[a.slot].L) {
            Letter* L = slots_[a.slot].L;
            V2 cp = carryPos(e, a);
            float tilt = carryTilt(a);
            if (a.job == J_LIFT || a.job == J_LIFT_PILE) {
                float k = smooth(a.t / kLiftTime);
                float arc = std::sin(kPi * k);
                L->p = lerp(a.from, cp, k) + V2{ 0, -arc * 0.22f * ch };
                L->angle = lerpf(a.fromAng, tilt, k);
                L->scale = lerpf(1.0f, 0.95f, k) + arc * 0.16f;
            } else if (a.job == J_DROP) {
                float k = smooth(a.t / kDropTime);
                float arc = std::sin(kPi * k);
                L->p = lerp(a.from, pilePos(e, a.slot), k) + V2{ 0, -arc * 0.18f * ch };
                L->angle = lerpf(a.fromAng, slots_[a.slot].tilt, k);
                L->scale = lerpf(0.95f, 1.0f, k);
            } else {
                L->p = cp;
                L->angle = tilt;
                L->scale = 0.95f;
            }
            L->alpha = 1.0f;
            L->v = { 0, 0 };
            L->spin = 0;
        }
    }

    // Letters lying in the stockpile (they follow the nest when the window is resized).
    void updatePile(Engine& e) {
        float k = minf(1.0f, e.dt * 14.0f);
        for (int i = 0; i < nSlots_; ++i) {
            Slot& s = slots_[i];
            if (s.state != S_PILED || !s.L) continue;
            V2 tp = pilePos(e, i);
            if (phase_ == P_HOARD) {
                // a little victory wave runs along the row
                float w = std::sin(phaseT_ * 7.0f - (float)i * 0.7f);
                if (w > 0) tp.y -= w * w * 0.16f * e.ch;
            }
            s.L->p = lerp(s.L->p, tp, k);
            s.L->angle = lerpf(s.L->angle, s.tilt, k);
            s.L->scale = 1.0f;
            s.L->alpha = 1.0f;
            s.L->v = { 0, 0 };
            s.L->spin = 0;
        }
    }

    // ------------------------------------------------------------- drawing
    void drawNest(Engine& e) const {
        const float ch = e.ch;
        V2 n = nestPos(e);
        COLORREF dirt = e.dark ? RGB(126, 92, 62) : RGB(156, 118, 82);
        COLORREF dirtHi = e.dark ? RGB(158, 120, 84) : RGB(186, 150, 110);
        COLORREF dirtLo = e.dark ? RGB(84, 58, 38) : RGB(112, 80, 52);
        // loose crumbs around the mound
        for (int k = 0; k < 14; ++k) {
            float a = hashf(k, 11, 3) * kPi;                     // lower half plane
            float r = (1.2f + hashf(k, 5, 9) * 1.3f) * ch;
            V2 p = n + V2{ std::cos(a) * r * 1.25f, std::sin(a) * r * 0.75f };
            e.disc(p, maxf(0.8f, (0.05f + 0.07f * hashf(k, 2, 2)) * ch), (k & 1) ? dirt : dirtLo, 0.85f, 1.0f);
        }
        // lumpy mound
        e.disc(n, 0.95f * ch, dirtLo, 0.95f);
        for (int k = 0; k < 9; ++k) {
            float a = (float)k / 9.0f * 2.0f * kPi + 0.3f;
            float r = (0.62f + 0.2f * hashf(k, 1, 4)) * ch;
            e.disc(n + V2{ std::cos(a) * r * 1.2f, std::sin(a) * r * 0.8f },
                   (0.36f + 0.16f * hashf(k, 7, 1)) * ch, (k % 3 == 0) ? dirtHi : dirt, 0.95f);
        }
        e.disc(n, 0.7f * ch, dirt, 1.0f);
        for (int k = 0; k < 8; ++k) {
            V2 p = n + V2{ (hashf(k, 3, 3) - 0.5f) * 2.0f * ch, (hashf(k, 4, 6) - 0.5f) * 1.2f * ch };
            e.disc(p, maxf(0.7f, 0.07f * ch), (k & 1) ? dirtHi : dirtLo, 0.7f, 1.0f);
        }
        // the hole
        V2 hx{ 0.26f * ch, 0 };
        e.capsule(n - hx, n + hx, 0.36f * ch, 0.36f * ch, dirtLo, 1.0f);
        e.capsule(n - hx + V2{ 0, 0.03f * ch }, n + hx + V2{ 0, 0.03f * ch }, 0.27f * ch, 0.27f * ch,
                  RGB(16, 10, 7), 1.0f);
    }

    void drawTrail(Engine& e) const {
        if (kTrailDots <= 0 || trailVis_ < 0.02f) return;
        float L = trailLen(e);
        int n = (int)(L / (0.8f * e.ch));
        if (n > 70) n = 70;
        COLORREF c = e.dark ? RGB(240, 190, 130) : RGB(70, 44, 30);
        float r = maxf(0.7f, 0.045f * e.ch);
        for (int k = 1; k < n; ++k) {
            float u = (float)k / (float)n;
            float env = smooth(u * 8.0f) * smooth((1.0f - u) * 8.0f);
            float side = (hashf(k, 3, 1) - 0.5f) * 0.3f * e.ch;
            e.disc(trailPt(e, u, side), r, c, kTrailDots * env * trailVis_, 1.0f);
        }
    }

    void drawAnt(Engine& e, const Ant& a) const {
        const float sc = 0.35f + 0.65f * a.emerge;
        const float u = kAntLen * e.ch * a.size * sc;      // body length unit
        const float alpha = clampf(a.emerge * 2.0f, 0.0f, 1.0f);
        if (alpha <= 0.01f) return;
        const V2 p = a.p, f = rot(a.ang), n = perp(f);

        COLORREF body, gaster, leg, hi;
        if (e.dark) {
            body = RGB(240, 180, 112); gaster = RGB(252, 146, 82); leg = RGB(226, 172, 122); hi = RGB(255, 246, 226);
        } else {
            body = RGB(34, 22, 18); gaster = RGB(64, 28, 20); leg = RGB(50, 34, 27); hi = RGB(255, 226, 196);
        }
        if (a.major) gaster = e.dark ? RGB(255, 122, 70) : RGB(96, 30, 18);

        // knock the code out underneath so the ant reads cleanly on top of glyphs
        e.capsule(p - f * (0.36f * u), p + f * (0.27f * u), 0.20f * u, 0.16f * u, e.bg, 0.6f * alpha, 2.0f);

        // six legs, alternating tripod: (L1, R2, L3) against (R1, L2, R3)
        static const float hipF[3]  = { 0.10f, 0.03f, -0.04f };
        static const float footF[3] = { 0.31f, 0.02f, -0.31f };
        static const float footN[3] = { 0.25f, 0.31f, 0.26f };
        static const float kneeF[3] = { 0.05f, 0.0f, -0.05f };
        const float lr = maxf(0.5f, 0.032f * u);
        for (int side = -1; side <= 1; side += 2) {
            for (int k = 0; k < 3; ++k) {
                bool groupA = ((k + (side > 0 ? 1 : 0)) & 1) == 0;
                float c = fractf((a.gait + (groupA ? 0.0f : kPi)) / (2.0f * kPi));
                float swing, lift = 0;
                if (c < 0.5f) swing = 1.0f - 4.0f * c;                       // planted, sliding back
                else { float t = (c - 0.5f) * 2.0f; swing = -1.0f + 2.0f * smooth(t); lift = std::sin(kPi * t); }
                float sd = (float)side;
                V2 hip = p + f * (hipF[k] * u) + n * (sd * 0.045f * u);
                V2 foot = p + f * ((footF[k] + swing * 0.10f) * u) + n * (sd * footN[k] * (1.0f - 0.14f * lift) * u);
                V2 knee = lerp(hip, foot, 0.48f) + f * (kneeF[k] * u) + n * (sd * 0.05f * u);
                e.capsule(hip, knee, lr * 1.15f, lr, leg, alpha, 1.0f);
                e.capsule(knee, foot, lr, lr * 0.8f, leg, alpha, 1.0f);
            }
        }

        // gaster, thorax, head (the gaster swings a little with each step)
        float sway = std::sin(a.gait) * 0.028f * u;
        V2 g0 = p - f * (0.15f * u) + n * (sway * 0.4f);
        V2 g1 = p - f * (0.36f * u) + n * sway;
        e.capsule(g0, g1, 0.07f * u, 0.125f * u, gaster, alpha);
        e.capsule(p - f * (0.05f * u), p + f * (0.11f * u), 0.065f * u, 0.082f * u, body, alpha);
        V2 hc = p + f * (0.26f * u) - n * (sway * 0.5f);
        float hr = (a.major ? 0.128f : 0.098f) * u;
        e.disc(hc, hr, body, alpha);
        e.disc(g1 + V2{ -0.035f * u, -0.045f * u }, 0.04f * u, hi, 0.4f * alpha, 1.0f);

        // elbowed antennae, always feeling around; frantic while sniffing or greeting
        bool excited = a.pause > 0 || a.job == J_SCOUT || a.job == J_LIFT || a.job == J_LIFT_PILE || a.job == J_DROP;
        float wf = excited ? 24.0f : 9.0f, wa = excited ? 0.075f : 0.04f;
        const float ar = maxf(0.45f, 0.024f * u);
        for (int side = -1; side <= 1; side += 2) {
            float sd = (float)side;
            float wig = std::sin(tm_ * wf + a.seed * 30.0f + sd * 1.3f) * wa * u;
            V2 base = hc + f * (hr * 0.6f) + n * (sd * hr * 0.5f);
            V2 elbow = hc + f * (hr + 0.09f * u) + n * (sd * (hr + 0.06f * u));
            V2 tip = elbow + f * (0.15f * u) + n * (sd * 0.02f * u + wig);
            e.capsule(base, elbow, ar, ar, leg, alpha, 1.0f);
            e.capsule(elbow, tip, ar, ar * 0.8f, leg, alpha, 1.0f);
        }
    }
};

} // namespace

Actor* createAnts() { return new Ants(); }
