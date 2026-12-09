// Critters engine - shared interface between the engine and its actors.
//
// The engine owns a per-pixel, click-through overlay stretched over the active
// Notepad++ editor. Actors (creatures and effects) draw on it every frame and
// may "take" real characters out of the code: a taken character is hidden in
// place and lives on as a Letter sprite with physics. The document itself is
// never modified.
//
// Coordinates are pixels, origin at the top-left of the editor client area,
// y pointing down. One text cell is `cw` x `ch` pixels.
#pragma once
#include <windows.h>
#include <cmath>
#include <cstdint>
#include <vector>

// ------------------------------------------------------------------ math
struct V2 { float x, y; };
inline V2 operator+(V2 a, V2 b) { return { a.x + b.x, a.y + b.y }; }
inline V2 operator-(V2 a, V2 b) { return { a.x - b.x, a.y - b.y }; }
inline V2 operator*(V2 a, float s) { return { a.x * s, a.y * s }; }
inline float dot(V2 a, V2 b) { return a.x * b.x + a.y * b.y; }
inline float len(V2 a) { return std::sqrt(dot(a, a)); }
inline V2 norm(V2 a) { float l = len(a); return l > 1e-5f ? a * (1.0f / l) : V2{ 0, 0 }; }
inline V2 rot(float a) { return { std::cos(a), std::sin(a) }; }
inline V2 perp(V2 a) { return { -a.y, a.x }; }
inline float clampf(float v, float lo, float hi) { return v < lo ? lo : (v > hi ? hi : v); }
inline float lerpf(float a, float b, float t) { return a + (b - a) * t; }
inline V2 lerp(V2 a, V2 b, float t) { return a + (b - a) * t; }
inline float smooth(float t) { t = clampf(t, 0, 1); return t * t * (3 - 2 * t); }

// Random numbers (shared global generator) and stable hashes.
uint32_t rnd();
inline float frnd() { return (rnd() & 0xFFFFFF) / 16777216.0f; }             // [0,1)
inline float frnd(float lo, float hi) { return lo + (hi - lo) * frnd(); }
inline int irnd(int lo, int hi) { return lo + (int)(rnd() % (uint32_t)(hi - lo + 1)); }   // inclusive
inline uint32_t hash3(int a, int b, int c) {
    uint32_t x = (uint32_t)a * 374761393u + (uint32_t)b * 668265263u + (uint32_t)c * 2246822519u;
    x = (x ^ (x >> 13)) * 1274126177u;
    return x ^ (x >> 16);
}
inline float hashf(int a, int b, int c) { return (hash3(a, b, c) & 0xFFFFFF) / 16777216.0f; }

inline COLORREF mix(COLORREF a, COLORREF b, float t) {
    t = clampf(t, 0.0f, 1.0f);
    return RGB((int)lerpf((float)GetRValue(a), (float)GetRValue(b), t),
               (int)lerpf((float)GetGValue(a), (float)GetGValue(b), t),
               (int)lerpf((float)GetBValue(a), (float)GetBValue(b), t));
}

// ------------------------------------------------------------------ code and letters
// A real character currently visible in the editor.
struct CodeChar {
    wchar_t  ch;      // never blank
    COLORREF color;   // its syntax colour
    bool     bold;
    intptr_t pos;     // document position (stable while the text is not edited)
    V2       p;       // top-left pixel of its cell
};

enum LetterMode {
    LETTER_FALL,    // gravity; bounces, then rests in a pile at the bottom of the view
    LETTER_REST,    // lying in the pile; after a few seconds returns home (or fades)
    LETTER_HELD,    // an actor moves it: the engine only draws it
    LETTER_RETURN,  // flies back to its place in the code, then the real char reappears
    LETTER_FADE     // fades out and dies (its real char reappears)
};

// A character sprite living on the overlay. Pointers to letters stay valid
// until the letter is dead; the engine never kills a LETTER_HELD letter.
struct Letter {
    wchar_t  ch;
    COLORREF color;
    bool     bold;
    V2       p;          // centre, pixels
    V2       v;          // pixels / second
    float    angle;      // radians
    float    spin;       // radians / second
    float    scale;
    float    alpha;
    float    age;        // seconds in the current mode
    int      mode;       // LetterMode
    intptr_t home;       // document position it was taken from, or -1
    int      tag;        // free for the owning actor
    bool     dead;
};

struct TypedChar { wchar_t ch; V2 p; };   // p = centre of the cell just typed

// A bitmap (sprite sheet). Pixels are premultiplied BGRA, top-down.
struct Sprite {
    int w = 0, h = 0;
    std::vector<uint32_t> px;
};
bool loadSprite(const wchar_t* pngPath, Sprite& out);   // PNG (or any format Windows can decode)

// ------------------------------------------------------------------ engine
class Engine {
public:
    // ---- view state, refreshed every frame (read-only for actors)
    int      W = 0, H = 0;          // overlay size
    float    cw = 8, ch = 16;       // text cell size
    float    textX = 0;             // x of text column 0 (moves with horizontal scroll and margins)
    float    dt = 0.016f;           // seconds since last frame (clamped to 0.05)
    double   time = 0;              // seconds since the overlay started
    int      frame = 0;
    V2       mouse{};               // mouse position (may be outside the view)
    bool     mouseInside = false;
    V2       caret{};               // centre of the text caret cell
    V2       target{};              // mouse when inside the editor, otherwise the caret
    COLORREF bg = RGB(255, 255, 255);   // editor background
    COLORREF fg = RGB(0, 0, 0);         // editor default text colour
    bool     dark = false;          // dark theme?
    std::vector<TypedChar> typed;   // characters typed since the previous frame
    float    typingRate = 0;        // smoothed characters per second

    // ---- drawing (alpha 0..1, everything is clipped to the view)
    void blend(int x, int y, COLORREF c, float a);
    void rect(float x0, float y0, float x1, float y1, COLORREF c, float a);
    void disc(V2 centre, float r, COLORREF c, float a, float feather = 1.2f);
    // Tapered round-ended segment (radius ra at a, rb at b). Great for limbs, tails, bodies.
    void capsule(V2 a, V2 b, float ra, float rb, COLORREF c, float alpha, float feather = 1.2f);
    // Soft radial glow, strongest at the centre.
    void glow(V2 centre, float r, COLORREF c, float a);
    // A character in the editor font, centred on `centre`, optionally scaled / rotated.
    void glyph(wchar_t ch, V2 centre, COLORREF c, float alpha = 1.0f, float scale = 1.0f,
               float angle = 0.0f, bool bold = false);

    // Pixel-art blit: the (sx,sy,sw,sh) region of a sheet, each source pixel drawn as a
    // scale x scale block, top-left at (dx,dy), optionally mirrored. haloAlpha > 0 adds a
    // one-pixel outline in `halo` so the sprite reads on any background.
    void sprite(const Sprite& s, int sx, int sy, int sw, int sh, float dx, float dy, int scale,
                bool flip = false, float alpha = 1.0f, COLORREF halo = 0, float haloAlpha = 0.0f);

    // ---- the code under the overlay
    // Real character whose cell contains `pixel`. False for blank space / outside the text.
    bool charAt(V2 pixel, CodeChar& out);
    // Real character at a document position. False if it is blank or scrolled out of view.
    bool charAtPos(intptr_t pos, CodeChar& out);
    V2 centreOf(const CodeChar& c) const { return { c.p.x + cw * 0.5f, c.p.y + ch * 0.5f }; }
    // Left edge of the character grid (<= 0); cell (col,row) starts at (gridX0()+col*cw, row*ch).
    float gridX0() const;
    // Hide whatever the editor shows in a cell for THIS frame only (paints the cell background).
    void hideCell(V2 topLeft);
    // Hide a real character until release(): use together with a Letter that carries its glyph.
    bool take(const CodeChar& c);            // false if it was already taken
    void release(intptr_t pos);
    bool taken(intptr_t pos) const;

    // ---- letters and sparks
    // Detach a real character: hides it and returns a Letter at the same place.
    // Returns nullptr if it is already taken or the pool is full.
    Letter* detach(const CodeChar& c, int mode, V2 velocity = { 0, 0 });
    // A letter that does not come from the code (home = -1).
    Letter* spawn(wchar_t ch, V2 centre, COLORREF color, int mode, V2 velocity = { 0, 0 });
    // Tiny glowing particle with light gravity.
    void spark(V2 p, V2 v, COLORREF c, float life, float size = 1.6f);
    // y of the floor (top of the letter pile) at a given x.
    float floorY(float x) const;

    // ---- used by the engine itself
    struct Impl;
    Impl* impl = nullptr;
};

// ------------------------------------------------------------------ actors
// A creature or an effect. update() then draw() are called once per frame while
// it is awake. Several actors can be awake at the same time.
struct Actor {
    virtual ~Actor() {}
    virtual const wchar_t* name() const = 0;   // menu label
    virtual void start(Engine& e) = 0;         // woken up: reset state (may enter from off-screen)
    virtual void update(Engine& e) = 0;
    virtual void draw(Engine& e) = 0;
    // Put to sleep: set every LETTER_HELD letter you own to LETTER_RETURN (or LETTER_FADE).
    virtual void stop(Engine& e) { (void)e; }
};

Actor* createSpider();
Actor* createCat();
Actor* createAnts();
Actor* createSparks();
// A sprite pet loaded from a folder holding pet.ini + sheet.png (see pets/README.txt).
// Returns nullptr if the folder is not a valid pet. `index` spreads pets apart.
Actor* createPet(const wchar_t* folder, int index);

// ------------------------------------------------------------------ clip recorder (recorder.cpp)
// Records the Notepad++ window (overlay included) to an animated GIF.
void recorderStart(HWND nppWindow, float seconds);
bool recorderActive();                 // true while capturing frames
void recorderTick(float dt);           // called by the engine every frame
// Path of the most recently finished clip, or nullptr; returns each finished clip once.
const wchar_t* recorderTakeFinished();
