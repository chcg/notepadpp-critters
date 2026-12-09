// Critters engine: Notepad++ plugin glue, the per-pixel overlay, the code
// queries, the letter physics and the actor registry. See engine.h.

#include "engine.h"
#include <shellapi.h>
#include <shlobj.h>
#include <wincodec.h>
#include <algorithm>
#include <cstring>
#include <string>
#include <unordered_map>

// ---------------------------------------------------------------- Notepad++ / Scintilla glue
struct NppData { HWND npp, sciMain, sciSecond; };
typedef void (__cdecl *PFUNCPLUGINCMD)();
struct ShortcutKey { bool isCtrl, isAlt, isShift; UCHAR key; };
struct FuncItem {
    wchar_t itemName[64];
    PFUNCPLUGINCMD pFunc;
    int cmdID;
    bool init2Check;
    ShortcutKey* pShKey;
};
struct SciNotification {
    NMHDR hdr;
    intptr_t position;
    int ch;
    int modifiers;
    int modificationType;
    const char* text;
    intptr_t length;
};

#define NPPMSG                     (WM_USER + 1000)
#define NPPM_GETCURRENTSCINTILLA   (NPPMSG + 4)
#define NPPM_SETSTATUSBAR          (NPPMSG + 24)
#define NPPM_SETMENUITEMCHECK      (NPPMSG + 40)
#define NPPM_GETPLUGINSCONFIGDIR    (NPPMSG + 46)
#define NPPN_SHUTDOWN              (1000 + 9)
#define NPPN_BUFFERACTIVATED       (1000 + 10)

#define SCN_CHARADDED                   2001
#define SCN_MODIFIED                    2008
#define SC_MOD_INSERTTEXT               0x1
#define SC_MOD_DELETETEXT               0x2

#define SCI_GETLENGTH                   2006
#define SCI_GETCHARAT                   2007
#define SCI_GETCURRENTPOS               2008
#define SCI_GETSTYLEAT                  2010
#define SCI_GETCODEPAGE                 2137
#define SCI_GETMARGINLEFT               2156
#define SCI_POINTXFROMPOSITION          2164
#define SCI_POINTYFROMPOSITION          2165
#define SCI_GETDIRECTFUNCTION           2184
#define SCI_GETDIRECTPOINTER            2185
#define SCI_GETMARGINWIDTHN             2243
#define SCI_TEXTWIDTH                   2276
#define SCI_TEXTHEIGHT                  2279
#define SCI_GETZOOM                     2374
#define SCI_GETXOFFSET                  2398
#define SCI_STYLEGETFORE                2481
#define SCI_STYLEGETBACK                2482
#define SCI_STYLEGETBOLD                2483
#define SCI_STYLEGETSIZE                2485
#define SCI_STYLEGETFONT                2486
#define SCI_CHARPOSITIONFROMPOINTCLOSE  2562
#define SCI_GETCARETLINEVISIBLEALWAYS   2654
#define SCI_GETELEMENTCOLOUR            2754
#define SCI_GETELEMENTISSET             2757
#define SC_ELEMENT_CARET_LINE_BACK      50
#define STYLE_DEFAULT                   32

typedef intptr_t (*SciFn)(intptr_t ptr, unsigned int msg, uintptr_t w, intptr_t l);

static HINSTANCE g_inst = nullptr;
static NppData   g_npp = {};
static HWND      g_overlay = nullptr;
static HWND      g_sci = nullptr;
static SciFn     g_sciFn = nullptr;
static intptr_t  g_sciPtr = 0;

static inline intptr_t Sci(unsigned int msg, uintptr_t w = 0, intptr_t l = 0) {
    return g_sciFn(g_sciPtr, msg, w, l);
}

static uint32_t g_rng = 0x9E3779B9u;
uint32_t rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return g_rng; }

// ---------------------------------------------------------------- engine internals
static const int PAD = 3;              // horizontal padding of a glyph mask
static const int MAX_LETTERS = 2500;
static const int MAX_SPARKS = 4000;

struct GlyphMask { std::vector<uint8_t> a; };
struct Spark { V2 p, v; COLORREF c; float life, maxLife, size; };

struct Engine::Impl {
    // pixels
    HDC memDC = nullptr;
    HBITMAP dib = nullptr;
    uint32_t* bits = nullptr;
    // glyphs
    HDC glyphDC = nullptr;
    HBITMAP glyphDib = nullptr;
    uint32_t* glyphBits = nullptr;
    int gw = 0, gh = 0, glyphYOff = 0;
    HFONT font = nullptr, fontBold = nullptr;
    std::string fontFace;
    int fontPt = 0;
    std::unordered_map<uint32_t, GlyphMask> glyphs;
    // code
    bool utf8 = true;
    intptr_t docLen = 0;
    COLORREF styleFg[256];
    bool styleBold[256];
    bool styleKnown[256];
    float caretLineY = -1e9f;
    COLORREF caretLineBg = 0;
    bool caretLineOn = false;
    std::vector<intptr_t> holes;
    // letters, sparks
    std::vector<Letter> letters;
    int letterHint = 0;
    std::vector<Spark> sparks;
    std::vector<int> pile;            // resting letters per column bin
    std::vector<Letter*> resting;
    // typing
    std::vector<TypedChar> pendingTyped;
    // timing
    LARGE_INTEGER freq{}, last{};
};

static Engine g_e;
static Engine::Impl g_impl;

static inline void blendPx(uint32_t* bits, int idx, int r, int g, int b, int A) {
    uint32_t d = bits[idx];
    int ia = 256 - A;
    int nb = (b * A + (int)(d & 0xFF) * ia) >> 8;
    int ng = (g * A + (int)((d >> 8) & 0xFF) * ia) >> 8;
    int nr = (r * A + (int)((d >> 16) & 0xFF) * ia) >> 8;
    int na = (255 * A + (int)(d >> 24) * ia) >> 8;
    bits[idx] = ((uint32_t)na << 24) | ((uint32_t)nr << 16) | ((uint32_t)ng << 8) | (uint32_t)nb;
}

void Engine::blend(int x, int y, COLORREF c, float a) {
    if (a <= 0.003f || x < 0 || y < 0 || x >= W || y >= H) return;
    blendPx(impl->bits, y * W + x, GetRValue(c), GetGValue(c), GetBValue(c), (int)(std::min(a, 1.0f) * 256));
}

void Engine::rect(float x0, float y0, float x1, float y1, COLORREF c, float a) {
    int ix0 = std::max(0, (int)std::lround(x0)), ix1 = std::min(W, (int)std::lround(x1));
    int iy0 = std::max(0, (int)std::lround(y0)), iy1 = std::min(H, (int)std::lround(y1));
    int A = (int)(clampf(a, 0, 1) * 256);
    if (A <= 0) return;
    int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
    for (int y = iy0; y < iy1; ++y)
        for (int x = ix0; x < ix1; ++x) blendPx(impl->bits, y * W + x, r, g, b, A);
}

void Engine::capsule(V2 a, V2 b, float ra, float rb, COLORREF c, float alpha, float feather) {
    if (alpha <= 0.003f) return;
    float rmax = std::max(ra, rb) + feather;
    int x0 = std::max(0, (int)std::floor(std::min(a.x, b.x) - rmax));
    int x1 = std::min(W - 1, (int)std::ceil(std::max(a.x, b.x) + rmax));
    int y0 = std::max(0, (int)std::floor(std::min(a.y, b.y) - rmax));
    int y1 = std::min(H - 1, (int)std::ceil(std::max(a.y, b.y) + rmax));
    V2 ab = b - a;
    float ab2 = std::max(1e-4f, dot(ab, ab));
    int r = GetRValue(c), g = GetGValue(c), bl = GetBValue(c);
    float inv = 1.0f / std::max(0.05f, feather);
    alpha = std::min(alpha, 1.0f);
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            V2 p = { x + 0.5f, y + 0.5f };
            float t = clampf(dot(p - a, ab) / ab2, 0.0f, 1.0f);
            float d = len(p - (a + ab * t)) - lerpf(ra, rb, t);
            float cov = 0.5f - d * inv;
            if (cov <= 0) continue;
            blendPx(impl->bits, y * W + x, r, g, bl, (int)(std::min(cov, 1.0f) * alpha * 256));
        }
    }
}

void Engine::disc(V2 centre, float r, COLORREF c, float a, float feather) {
    capsule(centre, centre, r, r, c, a, feather);
}

void Engine::glow(V2 centre, float r, COLORREF c, float a) {
    if (a <= 0.003f || r < 0.5f) return;
    int x0 = std::max(0, (int)std::floor(centre.x - r)), x1 = std::min(W - 1, (int)std::ceil(centre.x + r));
    int y0 = std::max(0, (int)std::floor(centre.y - r)), y1 = std::min(H - 1, (int)std::ceil(centre.y + r));
    int cr = GetRValue(c), cg = GetGValue(c), cb = GetBValue(c);
    float inv = 1.0f / r;
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            float dx = x + 0.5f - centre.x, dy = y + 0.5f - centre.y;
            float f = 1.0f - std::sqrt(dx * dx + dy * dy) * inv;
            if (f <= 0) continue;
            blendPx(impl->bits, y * W + x, cr, cg, cb, (int)(std::min(1.0f, f * f * a) * 256));
        }
    }
}

void Engine::sprite(const Sprite& s, int sx, int sy, int sw, int sh, float dx, float dy, int scale,
                    bool flip, float alpha, COLORREF halo, float haloAlpha) {
    if (s.px.empty() || scale < 1 || alpha <= 0.003f) return;
    if (sx < 0 || sy < 0 || sx + sw > s.w || sy + sh > s.h) return;
    int ox = (int)std::lround(dx), oy = (int)std::lround(dy);
    int A = (int)(std::min(alpha, 1.0f) * 256);
    auto src = [&](int x, int y) -> uint32_t {
        if (x < 0 || y < 0 || x >= sw || y >= sh) return 0;
        return s.px[(size_t)(sy + y) * s.w + sx + (flip ? sw - 1 - x : x)];
    };
    auto block = [&](int x, int y, int r, int g, int b, int a) {   // premultiplied colour, a = 0..256
        int x0 = std::max(0, ox + x * scale), x1 = std::min(W, ox + (x + 1) * scale);
        int y0 = std::max(0, oy + y * scale), y1 = std::min(H, oy + (y + 1) * scale);
        int ia = 256 - a;
        for (int py = y0; py < y1; ++py) {
            uint32_t* row = impl->bits + (size_t)py * W;
            for (int px = x0; px < x1; ++px) {
                uint32_t d = row[px];
                int nb = b + (((int)(d & 0xFF) * ia) >> 8), ng = g + (((int)((d >> 8) & 0xFF) * ia) >> 8);
                int nr = r + (((int)((d >> 16) & 0xFF) * ia) >> 8), na = (255 * a >> 8) + (((int)(d >> 24) * ia) >> 8);
                row[px] = ((uint32_t)std::min(255, na) << 24) | ((uint32_t)std::min(255, nr) << 16) |
                          ((uint32_t)std::min(255, ng) << 8) | (uint32_t)std::min(255, nb);
            }
        }
    };
    if (haloAlpha > 0.003f) {
        int ha = (int)(std::min(haloAlpha, 1.0f) * alpha * 256);
        int hr = GetRValue(halo) * ha >> 8, hg = GetGValue(halo) * ha >> 8, hb = GetBValue(halo) * ha >> 8;
        for (int y = -1; y <= sh; ++y)
            for (int x = -1; x <= sw; ++x) {
                if ((src(x, y) >> 24) >= 128) continue;
                if ((src(x - 1, y) >> 24) >= 128 || (src(x + 1, y) >> 24) >= 128 ||
                    (src(x, y - 1) >> 24) >= 128 || (src(x, y + 1) >> 24) >= 128)
                    block(x, y, hr, hg, hb, ha);
            }
    }
    for (int y = 0; y < sh; ++y)
        for (int x = 0; x < sw; ++x) {
            uint32_t c = src(x, y);
            int a = (int)(c >> 24);
            if (!a) continue;
            block(x, y, (int)((c >> 16) & 0xFF) * A >> 8, (int)((c >> 8) & 0xFF) * A >> 8, (int)(c & 0xFF) * A >> 8,
                  (a * A + 127) / 255);
        }
}

bool loadSprite(const wchar_t* path, Sprite& out) {
    out = Sprite();
    HRESULT init = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    IWICImagingFactory* factory = nullptr;
    IWICBitmapDecoder* decoder = nullptr;
    IWICBitmapFrameDecode* frame = nullptr;
    IWICFormatConverter* conv = nullptr;
    bool ok = false;
    UINT w = 0, h = 0;
    if (SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&factory))) &&
        SUCCEEDED(factory->CreateDecoderFromFilename(path, nullptr, GENERIC_READ, WICDecodeMetadataCacheOnLoad, &decoder)) &&
        SUCCEEDED(decoder->GetFrame(0, &frame)) &&
        SUCCEEDED(factory->CreateFormatConverter(&conv)) &&
        SUCCEEDED(conv->Initialize(frame, GUID_WICPixelFormat32bppPBGRA, WICBitmapDitherTypeNone, nullptr, 0.0,
                                   WICBitmapPaletteTypeCustom)) &&
        SUCCEEDED(conv->GetSize(&w, &h)) && w > 0 && h > 0 && w <= 4096 && h <= 4096) {
        out.px.resize((size_t)w * h);
        if (SUCCEEDED(conv->CopyPixels(nullptr, w * 4, (UINT)(out.px.size() * 4), (BYTE*)out.px.data()))) {
            out.w = (int)w;
            out.h = (int)h;
            ok = true;
        }
    }
    if (conv) conv->Release();
    if (frame) frame->Release();
    if (decoder) decoder->Release();
    if (factory) factory->Release();
    if (SUCCEEDED(init)) CoUninitialize();
    if (!ok) out = Sprite();
    return ok;
}

static const GlyphMask& glyphMask(Engine::Impl& im, wchar_t ch, bool bold) {
    uint32_t key = (uint32_t)ch | (bold ? 0x10000u : 0u);
    auto it = im.glyphs.find(key);
    if (it != im.glyphs.end()) return it->second;
    GlyphMask m;
    m.a.assign((size_t)im.gw * im.gh, 0);
    memset(im.glyphBits, 0, (size_t)im.gw * im.gh * 4);
    SelectObject(im.glyphDC, bold ? im.fontBold : im.font);
    SetTextColor(im.glyphDC, RGB(255, 255, 255));
    SetBkMode(im.glyphDC, TRANSPARENT);
    SetTextAlign(im.glyphDC, TA_TOP | TA_LEFT);
    ExtTextOutW(im.glyphDC, PAD, im.glyphYOff, 0, nullptr, &ch, 1, nullptr);
    GdiFlush();
    for (int i = 0; i < im.gw * im.gh; ++i) m.a[i] = (uint8_t)((im.glyphBits[i] >> 8) & 0xFF);
    return im.glyphs.emplace(key, std::move(m)).first->second;
}

void Engine::glyph(wchar_t chr, V2 centre, COLORREF c, float alpha, float scale, float angle, bool bold) {
    Impl& im = *impl;
    if (alpha <= 0.003f || chr <= 32 || im.gw <= 0) return;
    const GlyphMask& m = glyphMask(im, chr, bold);
    int r = GetRValue(c), g = GetGValue(c), b = GetBValue(c);
    alpha = std::min(alpha, 1.0f);
    int gw = im.gw, gh = im.gh;
    if (std::fabs(scale - 1.0f) < 0.01f && std::fabs(angle) < 0.01f) {
        int ox = (int)std::lround(centre.x - gw * 0.5f), oy = (int)std::lround(centre.y - gh * 0.5f);
        int A0 = (int)(alpha * 256);
        for (int y = std::max(0, -oy); y < gh && oy + y < H; ++y) {
            const uint8_t* row = &m.a[(size_t)y * gw];
            for (int x = std::max(0, -ox); x < gw && ox + x < W; ++x) {
                int cov = row[x];
                if (cov) blendPx(im.bits, (oy + y) * W + ox + x, r, g, b, (cov * A0) >> 8);
            }
        }
        return;
    }
    if (scale < 0.05f) return;
    float cs = std::cos(angle), sn = std::sin(angle);
    float ext = 0.5f * scale * std::sqrt((float)(gw * gw + gh * gh)) + 1.0f;
    int x0 = std::max(0, (int)std::floor(centre.x - ext)), x1 = std::min(W - 1, (int)std::ceil(centre.x + ext));
    int y0 = std::max(0, (int)std::floor(centre.y - ext)), y1 = std::min(H - 1, (int)std::ceil(centre.y + ext));
    float inv = 1.0f / scale;
    for (int y = y0; y <= y1; ++y) {
        for (int x = x0; x <= x1; ++x) {
            float dx = x + 0.5f - centre.x, dy = y + 0.5f - centre.y;
            float u = (dx * cs + dy * sn) * inv + gw * 0.5f - 0.5f;
            float v = (-dx * sn + dy * cs) * inv + gh * 0.5f - 0.5f;
            if (u < -1 || v < -1 || u >= gw || v >= gh) continue;
            int iu = (int)std::floor(u), iv = (int)std::floor(v);
            float fu = u - iu, fv = v - iv;
            auto at = [&](int xx, int yy) -> float {
                return (xx < 0 || yy < 0 || xx >= gw || yy >= gh) ? 0.0f : (float)m.a[(size_t)yy * gw + xx];
            };
            float cov = lerpf(lerpf(at(iu, iv), at(iu + 1, iv), fu), lerpf(at(iu, iv + 1), at(iu + 1, iv + 1), fu), fv);
            if (cov < 2.0f) continue;
            blendPx(im.bits, y * W + x, r, g, b, (int)(cov * alpha * (256.0f / 255.0f)));
        }
    }
}

// ---------------------------------------------------------------- code queries
static wchar_t decodeAt(Engine::Impl& im, intptr_t pos) {
    unsigned b0 = (unsigned)(Sci(SCI_GETCHARAT, (uintptr_t)pos) & 0xFF);
    if (b0 < 0x80 || !im.utf8) return (wchar_t)b0;
    auto cont = [&](int k) { return (unsigned)(Sci(SCI_GETCHARAT, (uintptr_t)(pos + k)) & 0x3F); };
    if ((b0 & 0xE0) == 0xC0) return (wchar_t)(((b0 & 0x1F) << 6) | cont(1));
    if ((b0 & 0xF0) == 0xE0) return (wchar_t)(((b0 & 0x0F) << 12) | (cont(1) << 6) | cont(2));
    return L'?';   // outside the basic plane (or a stray continuation byte)
}

static bool fillChar(Engine& e, intptr_t pos, CodeChar& out) {
    Engine::Impl& im = *e.impl;
    if (pos < 0 || pos >= im.docLen) return false;
    wchar_t c = decodeAt(im, pos);
    if (c <= 32 || c == 0xA0) return false;
    float x = (float)Sci(SCI_POINTXFROMPOSITION, 0, pos), y = (float)Sci(SCI_POINTYFROMPOSITION, 0, pos);
    if (x < -e.cw || y < -e.ch || x > e.W || y > e.H) return false;
    int style = (int)(Sci(SCI_GETSTYLEAT, (uintptr_t)pos) & 0xFF);
    if (!im.styleKnown[style]) {
        im.styleFg[style] = (COLORREF)Sci(SCI_STYLEGETFORE, (uintptr_t)style);
        im.styleBold[style] = Sci(SCI_STYLEGETBOLD, (uintptr_t)style) != 0;
        im.styleKnown[style] = true;
    }
    out.ch = c;
    out.color = im.styleFg[style];
    out.bold = im.styleBold[style];
    out.pos = pos;
    out.p = { x, y };
    return true;
}

bool Engine::charAt(V2 pixel, CodeChar& out) {
    if (pixel.x < 0 || pixel.y < 0 || pixel.x >= W || pixel.y >= H) return false;
    intptr_t pos = Sci(SCI_CHARPOSITIONFROMPOINTCLOSE, (uintptr_t)(int)pixel.x, (intptr_t)(int)pixel.y);
    return pos >= 0 && fillChar(*this, pos, out);
}

bool Engine::charAtPos(intptr_t pos, CodeChar& out) { return fillChar(*this, pos, out); }

float Engine::gridX0() const { return textX - std::ceil(textX / cw) * cw; }

static COLORREF cellBg(const Engine& e, float y) {
    const Engine::Impl& im = *e.impl;
    return (im.caretLineOn && std::fabs(y - im.caretLineY) < e.ch * 0.5f) ? im.caretLineBg : e.bg;
}

void Engine::hideCell(V2 topLeft) {
    rect(topLeft.x, topLeft.y, topLeft.x + cw, topLeft.y + ch, cellBg(*this, topLeft.y), 1.0f);
}

bool Engine::taken(intptr_t pos) const {
    return std::find(impl->holes.begin(), impl->holes.end(), pos) != impl->holes.end();
}
bool Engine::take(const CodeChar& c) {
    if (taken(c.pos)) return false;
    impl->holes.push_back(c.pos);
    return true;
}
void Engine::release(intptr_t pos) {
    auto& h = impl->holes;
    h.erase(std::remove(h.begin(), h.end(), pos), h.end());
}

// ---------------------------------------------------------------- letters and sparks
static Letter* allocLetter(Engine::Impl& im) {
    for (int n = 0; n < MAX_LETTERS; ++n) {
        int i = (im.letterHint + n) % MAX_LETTERS;
        if (im.letters[i].dead) { im.letterHint = (i + 1) % MAX_LETTERS; return &im.letters[i]; }
    }
    return nullptr;
}

Letter* Engine::spawn(wchar_t chr, V2 centre, COLORREF color, int mode, V2 velocity) {
    Letter* l = allocLetter(*impl);
    if (!l) return nullptr;
    l->ch = chr;
    l->color = color;
    l->bold = false;
    l->p = centre;
    l->v = velocity;
    l->angle = 0;
    l->spin = mode == LETTER_FALL ? frnd(-7.0f, 7.0f) : 0.0f;
    l->scale = 1;
    l->alpha = 1;
    l->age = 0;
    l->mode = mode;
    l->home = -1;
    l->tag = 0;
    l->dead = false;
    return l;
}

Letter* Engine::detach(const CodeChar& c, int mode, V2 velocity) {
    if (!take(c)) return nullptr;
    Letter* l = spawn(c.ch, centreOf(c), c.color, mode, velocity);
    if (!l) { release(c.pos); return nullptr; }
    l->bold = c.bold;
    l->home = c.pos;
    return l;
}

void Engine::spark(V2 p, V2 v, COLORREF c, float life, float size) {
    if ((int)impl->sparks.size() >= MAX_SPARKS) return;
    impl->sparks.push_back({ p, v, c, life, life, size });
}

static int pileBin(const Engine& e, float x) {
    int n = (int)e.impl->pile.size();
    return n ? std::max(0, std::min(n - 1, (int)(x / e.cw))) : 0;
}

float Engine::floorY(float x) const {
    int n = impl->pile.empty() ? 0 : std::min(14, impl->pile[pileBin(*this, x)]);
    return H - ch * 0.5f - n * ch * 0.55f;
}

static void killLetter(Engine& e, Letter& l) {
    if (l.home >= 0) e.release(l.home);
    l.home = -1;
    l.dead = true;
}

static void updateLetters(Engine& e) {
    Engine::Impl& im = *e.impl;
    float dt = e.dt;

    // The pile: resting letters stack per column, oldest at the bottom.
    int bins = std::max(1, (int)(e.W / e.cw) + 1);
    im.pile.assign(bins, 0);
    im.resting.clear();
    for (Letter& l : im.letters)
        if (!l.dead && l.mode == LETTER_REST) im.resting.push_back(&l);
    std::sort(im.resting.begin(), im.resting.end(), [&](const Letter* a, const Letter* b) {
        int ba = pileBin(e, a->p.x), bb = pileBin(e, b->p.x);
        return ba != bb ? ba < bb : a->age > b->age;
    });
    for (Letter* l : im.resting) {
        int& n = im.pile[pileBin(e, l->p.x)];
        float want = e.H - e.ch * 0.5f - std::min(14, n) * e.ch * 0.55f;
        l->p.y += (want - l->p.y) * std::min(1.0f, dt * 12.0f);
        ++n;
    }

    const float G = 90.0f * e.ch;
    for (int i = 0; i < MAX_LETTERS; ++i) {
        Letter& l = im.letters[i];
        if (l.dead) continue;
        l.age += dt;
        switch (l.mode) {
        case LETTER_FALL: {
            l.v.y += G * dt;
            l.p = l.p + l.v * dt;
            l.angle += l.spin * dt;
            if (l.p.x < e.cw * 0.5f) { l.p.x = e.cw * 0.5f; l.v.x = std::fabs(l.v.x) * 0.5f; }
            if (l.p.x > e.W - e.cw * 0.5f) { l.p.x = e.W - e.cw * 0.5f; l.v.x = -std::fabs(l.v.x) * 0.5f; }
            float fy = e.floorY(l.p.x);
            if (l.p.y >= fy && l.v.y > 0) {
                l.p.y = fy;
                if (l.v.y > 9.0f * e.ch) {
                    l.v.y = -l.v.y * 0.33f;
                    l.v.x *= 0.6f;
                    l.spin *= 0.6f;
                } else {
                    l.mode = LETTER_REST;
                    l.age = 0;
                    l.v = { 0, 0 };
                    l.angle = std::remainder(l.angle, 6.2831853f) * 0.25f;
                }
            }
            break;
        }
        case LETTER_REST:
            if (l.age > 4.5f + (float)(hash3(i, 7, 13) % 3000) * 0.001f) {
                l.mode = l.home >= 0 ? LETTER_RETURN : LETTER_FADE;
                l.age = 0;
            }
            break;
        case LETTER_RETURN: {
            CodeChar c;
            if (l.home < 0 || !e.charAtPos(l.home, c)) { l.mode = LETTER_FADE; l.age = 0; break; }
            V2 to = e.centreOf(c) - l.p;
            l.p = l.p + to * std::min(1.0f, dt * 7.0f);
            l.angle *= std::max(0.0f, 1.0f - dt * 9.0f);
            l.scale += (1.0f - l.scale) * std::min(1.0f, dt * 9.0f);
            l.alpha += (1.0f - l.alpha) * std::min(1.0f, dt * 9.0f);
            if (len(to) < 1.5f) killLetter(e, l);
            break;
        }
        case LETTER_FADE:
            l.p = l.p + l.v * (dt * 0.3f);
            l.alpha -= dt * 2.5f;
            if (l.alpha <= 0) killLetter(e, l);
            break;
        default: break;   // LETTER_HELD: the owning actor moves it
        }
    }

    for (Spark& s : im.sparks) {
        s.v.y += 22.0f * e.ch * dt;
        s.p = s.p + s.v * dt;
        s.life -= dt;
    }
    im.sparks.erase(std::remove_if(im.sparks.begin(), im.sparks.end(), [](const Spark& s) { return s.life <= 0; }),
                    im.sparks.end());
}

static void drawLetters(Engine& e) {
    Engine::Impl& im = *e.impl;
    for (const Spark& s : im.sparks) {
        float k = s.life / s.maxLife;
        e.disc(s.p, s.size * (0.5f + 0.5f * k), s.c, k, 1.0f);
    }
    for (const Letter& l : im.letters)
        if (!l.dead) e.glyph(l.ch, l.p, l.color, l.alpha, l.scale, l.angle, l.bold);
}

// Text was inserted (len > 0) or deleted (len < 0) at `at`: keep holes and homes in sync.
static void shiftPositions(Engine& e, intptr_t at, intptr_t len) {
    Engine::Impl& im = *e.impl;
    auto fix = [&](intptr_t& pos) -> bool {   // false: the position itself was deleted
        if (len >= 0) { if (pos >= at) pos += len; return true; }
        if (pos >= at - len) { pos += len; return true; }
        return pos < at;
    };
    for (size_t i = 0; i < im.holes.size();) {
        if (fix(im.holes[i])) ++i;
        else { im.holes[i] = im.holes.back(); im.holes.pop_back(); }
    }
    for (Letter& l : im.letters) {
        if (l.dead || l.home < 0) continue;
        if (!fix(l.home)) {
            l.home = -1;
            if (l.mode == LETTER_RETURN) { l.mode = LETTER_FADE; l.age = 0; }
        }
    }
}

// The document under the overlay changed completely (other tab / view).
static void forgetHomes(Engine& e) {
    Engine::Impl& im = *e.impl;
    im.holes.clear();
    for (Letter& l : im.letters) {
        if (l.dead || l.home < 0) continue;
        l.home = -1;
        if (l.mode == LETTER_RETURN) { l.mode = LETTER_FADE; l.age = 0; }
    }
}

// ---------------------------------------------------------------- actors
struct Slot { Actor* actor; bool awake; bool needsStart; int menuIndex; };
static std::vector<Slot> g_slots;
static FuncItem g_funcs[64];
static const int MAX_SLOTS = 32;
static std::wstring g_userPets;   // the folder where users drop their own pets
static int g_funcCount = 0;
static bool g_recPending = false;
static ULONGLONG g_recStarted = 0;

static bool anyAwake() {
    for (const Slot& s : g_slots) if (s.awake) return true;
    return false;
}

// ---------------------------------------------------------------- overlay
static int g_dibW = 0, g_dibH = 0;

static void freeGfx() {
    Engine::Impl& im = g_impl;
    if (im.memDC) { DeleteDC(im.memDC); im.memDC = nullptr; }
    if (im.dib) { DeleteObject(im.dib); im.dib = nullptr; }
    if (im.glyphDC) { DeleteDC(im.glyphDC); im.glyphDC = nullptr; }
    if (im.glyphDib) { DeleteObject(im.glyphDib); im.glyphDib = nullptr; }
    if (im.font) { DeleteObject(im.font); im.font = nullptr; }
    if (im.fontBold) { DeleteObject(im.fontBold); im.fontBold = nullptr; }
    im.bits = nullptr;
    im.glyphBits = nullptr;
    im.glyphs.clear();
    im.fontPt = 0;
    im.gw = im.gh = 0;
    g_dibW = g_dibH = 0;
}

static HBITMAP makeDib(HDC dc, int w, int h, uint32_t** bits) {
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = w;
    bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* p = nullptr;
    HBITMAP bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, &p, nullptr, 0);
    *bits = (uint32_t*)p;
    return bmp;
}

static bool ensureDib(int w, int h) {
    Engine::Impl& im = g_impl;
    if (im.dib && w == g_dibW && h == g_dibH) return true;
    if (!im.memDC) im.memDC = CreateCompatibleDC(nullptr);
    HBITMAP bmp = makeDib(im.memDC, w, h, &im.bits);
    if (!bmp) return false;
    SelectObject(im.memDC, bmp);
    if (im.dib) DeleteObject(im.dib);
    im.dib = bmp;
    g_dibW = w;
    g_dibH = h;
    return true;
}

// Fonts and glyph masks follow the editor font, size and zoom.
static void ensureFont(float cw, float ch) {
    Engine::Impl& im = g_impl;
    char face[64] = {};
    Sci(SCI_STYLEGETFONT, STYLE_DEFAULT, (intptr_t)face);
    int pt = std::max(2, (int)Sci(SCI_STYLEGETSIZE, STYLE_DEFAULT) + (int)Sci(SCI_GETZOOM));
    int gw = (int)std::lround(cw) + 2 * PAD, gh = (int)std::lround(ch);
    if (im.font && pt == im.fontPt && im.fontFace == face && gw == im.gw && gh == im.gh) return;

    if (im.font) DeleteObject(im.font);
    if (im.fontBold) DeleteObject(im.fontBold);
    wchar_t wface[64] = L"Consolas";
    if (face[0]) MultiByteToWideChar(CP_UTF8, 0, face, -1, wface, 64);
    HDC screen = GetDC(nullptr);
    int px = MulDiv(pt, GetDeviceCaps(screen, LOGPIXELSY), 72);
    ReleaseDC(nullptr, screen);
    for (int bold = 0; bold < 2; ++bold) {
        HFONT f = CreateFontW(-px, 0, 0, 0, bold ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                              OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY,
                              FIXED_PITCH | FF_MODERN, wface);
        (bold ? im.fontBold : im.font) = f;
    }
    im.fontPt = pt;
    im.fontFace = face;

    if (!im.glyphDC) im.glyphDC = CreateCompatibleDC(nullptr);
    HBITMAP bmp = makeDib(im.glyphDC, gw, gh, &im.glyphBits);
    SelectObject(im.glyphDC, bmp);
    if (im.glyphDib) DeleteObject(im.glyphDib);
    im.glyphDib = bmp;
    im.gw = gw;
    im.gh = gh;
    SelectObject(im.glyphDC, im.font);
    TEXTMETRICW tm;
    GetTextMetricsW(im.glyphDC, &tm);
    im.glyphYOff = (gh - tm.tmHeight) / 2;
    im.glyphs.clear();
}

static void stopOverlay();

static void setStatus(const wchar_t* text) {
    SendMessageW(g_npp.npp, NPPM_SETSTATUSBAR, 0, (LPARAM)text);
}

#ifdef CRITTERS_CAPTURE
// Footage build only (never shipped): with CRITTERS_CAPTURE=<dir> set, a file <dir>\take.txt
//   "<name> <seconds>" followed by lines "<t> <x> <y>" (pointer keys, editor pixels)
// records <dir>\<name>.mkv from the editor + overlay at a fixed 60 fps, deterministic sim time,
// then writes <dir>\<name>.done. Works on a disconnected desktop (PrintWindow, no screen grab).
#include <cstdio>
#include <vector>
static struct Cap {
    bool init = false;
    std::wstring dir;
    HANDLE pipe = nullptr, proc = nullptr;
    std::wstring name;
    int frames = 0, total = 0, w = 0, h = 0;
    std::vector<float> keys;   // t x y
    HDC dc = nullptr;
    HBITMAP bmp = nullptr;
    uint32_t* bits = nullptr;
    std::vector<uint32_t> out;
} g_cap;

static void capPoll(int W, int H) {
    if (!g_cap.init) {
        g_cap.init = true;
        wchar_t d[MAX_PATH] = {};
        if (GetEnvironmentVariableW(L"CRITTERS_CAPTURE", d, MAX_PATH)) g_cap.dir = d;
    }
    if (g_cap.dir.empty() || g_cap.pipe) return;
    std::wstring take = g_cap.dir + L"\\take.txt";
    FILE* f = _wfopen(take.c_str(), L"rb");
    if (!f) return;
    char name[64] = {};
    float secs = 0;
    std::vector<float> keys;
    if (fscanf(f, "%63s %f", name, &secs) == 2) {
        float t, x, y;
        while (fscanf(f, "%f %f %f", &t, &x, &y) == 3) { keys.push_back(t); keys.push_back(x); keys.push_back(y); }
    }
    fclose(f);
    if (!name[0] || secs <= 0) return;      // still being written
    _wremove(take.c_str());
    wchar_t wname[64] = {};
    MultiByteToWideChar(CP_UTF8, 0, name, -1, wname, 64);
    g_cap.name = wname;
    g_cap.keys = keys;
    g_cap.w = W & ~1;
    g_cap.h = H & ~1;
    g_cap.frames = 0;
    g_cap.total = (int)(secs * 60.0f + 0.5f);
    if (g_cap.dc) { DeleteDC(g_cap.dc); DeleteObject(g_cap.bmp); }
    g_cap.dc = CreateCompatibleDC(nullptr);
    g_cap.bmp = makeDib(g_cap.dc, W, H, &g_cap.bits);
    SelectObject(g_cap.dc, g_cap.bmp);
    g_cap.out.assign((size_t)g_cap.w * g_cap.h, 0);

    SECURITY_ATTRIBUTES sa = { sizeof(sa), nullptr, TRUE };
    HANDLE rd = nullptr, wr = nullptr;
    if (!CreatePipe(&rd, &wr, &sa, 1 << 24)) return;
    SetHandleInformation(wr, HANDLE_FLAG_INHERIT, 0);
    std::wstring cmd = L"ffmpeg -y -loglevel error -f rawvideo -pix_fmt bgr0 -s " + std::to_wstring(g_cap.w) + L"x" +
                       std::to_wstring(g_cap.h) + L" -framerate 60 -i - -c:v libx264 -preset ultrafast -crf 6 -pix_fmt yuv444p \"" +
                       g_cap.dir + L"\\" + g_cap.name + L".mkv\"";
    STARTUPINFOW si = { sizeof(si) };
    si.dwFlags = STARTF_USESTDHANDLES;
    si.hStdInput = rd;
    si.hStdOutput = GetStdHandle(STD_OUTPUT_HANDLE);
    si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
    PROCESS_INFORMATION pi = {};
    BOOL ok = CreateProcessW(nullptr, &cmd[0], nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi);
    CloseHandle(rd);
    if (!ok) { CloseHandle(wr); return; }
    CloseHandle(pi.hThread);
    g_cap.proc = pi.hProcess;
    g_cap.pipe = wr;
}

// Pointer from the take's keys (smoothstep between consecutive keys), in sim time.
static void capPointer(Engine& e) {
    if (!g_cap.pipe || g_cap.keys.size() < 3) return;
    float t = g_cap.frames / 60.0f;
    const std::vector<float>& k = g_cap.keys;
    size_t n = k.size() / 3, i = 0;
    while (i + 1 < n && k[(i + 1) * 3] <= t) ++i;
    float x = k[i * 3 + 1], y = k[i * 3 + 2];
    if (i + 1 < n && t > k[i * 3]) {
        float u = clampf((t - k[i * 3]) / std::max(0.001f, k[(i + 1) * 3] - k[i * 3]), 0, 1);
        u = u * u * (3 - 2 * u);
        x += (k[(i + 1) * 3 + 1] - x) * u;
        y += (k[(i + 1) * 3 + 2] - y) * u;
    }
    e.mouse = { x, y };
    e.mouseInside = x >= 0 && y >= 0 && x < e.W && y < e.H;
    e.target = e.mouseInside ? e.mouse : e.caret;
}

static void capFrame(HWND sci, const uint32_t* ov, int W) {
    if (!g_cap.pipe) return;
    // DirectWrite does not print: draw the editor with GDI while recording.
    if (g_cap.frames == 0 && Sci(2631 /*SCI_GETTECHNOLOGY*/) != 0) Sci(2630 /*SCI_SETTECHNOLOGY*/, 0);
    RECT rc = { 0, 0, g_cap.w, g_cap.h };
    FillRect(g_cap.dc, &rc, (HBRUSH)GetStockObject(BLACK_BRUSH));
    SendMessageW(sci, WM_PRINTCLIENT, (WPARAM)g_cap.dc, PRF_CLIENT);
    GdiFlush();
    for (int y = 0; y < g_cap.h; ++y) {
        const uint32_t* d = g_cap.bits + (size_t)y * W;
        const uint32_t* s = ov + (size_t)y * W;
        uint32_t* o = g_cap.out.data() + (size_t)y * g_cap.w;
        for (int x = 0; x < g_cap.w; ++x) {
            uint32_t sp = s[x], dp = d[x], a = sp >> 24, ia = 255 - a;
            uint32_t r = ((sp >> 16) & 255) + (((dp >> 16) & 255) * ia + 127) / 255;
            uint32_t g = ((sp >> 8) & 255) + (((dp >> 8) & 255) * ia + 127) / 255;
            uint32_t b = (sp & 255) + ((dp & 255) * ia + 127) / 255;
            o[x] = (std::min(r, 255u) << 16) | (std::min(g, 255u) << 8) | std::min(b, 255u);
        }
    }
    const char* p = (const char*)g_cap.out.data();
    size_t left = g_cap.out.size() * 4;
    while (left) {
        DWORD wrote = 0;
        if (!WriteFile(g_cap.pipe, p, (DWORD)std::min<size_t>(left, 1 << 20), &wrote, nullptr) || !wrote) break;
        p += wrote;
        left -= wrote;
    }
    if (++g_cap.frames >= g_cap.total) {
        CloseHandle(g_cap.pipe);
        g_cap.pipe = nullptr;
        WaitForSingleObject(g_cap.proc, 60000);
        CloseHandle(g_cap.proc);
        g_cap.proc = nullptr;
        FILE* f = _wfopen((g_cap.dir + L"\\" + g_cap.name + L".done").c_str(), L"wb");
        if (f) fclose(f);
    }
}
#endif

static void tick() {
    Engine& e = g_e;
    Engine::Impl& im = g_impl;
    HWND npp = g_npp.npp;

    if (const wchar_t* clip = recorderTakeFinished()) {
        g_recPending = false;
        setStatus((std::wstring(L"Critters clip saved: ") + clip).c_str());
        std::wstring args = std::wstring(L"/select,\"") + clip + L"\"";
        ShellExecuteW(nullptr, L"open", L"explorer.exe", args.c_str(), nullptr, SW_SHOWNORMAL);
    }
    // The recorder fails silently (e.g. unwritable folder): do not wait for it forever.
    if (g_recPending && GetTickCount64() - g_recStarted > 60000) g_recPending = false;
    if (!anyAwake() && !g_recPending) { stopOverlay(); return; }
    if (!IsWindowVisible(npp) || IsIconic(npp)) { ShowWindow(g_overlay, SW_HIDE); return; }
    if (GetForegroundWindow() == npp && (GetAsyncKeyState(VK_ESCAPE) & 0x8000) && anyAwake()) {
        for (Slot& s : g_slots) {
            if (!s.awake) continue;
            s.actor->stop(e);
            s.awake = false;
            SendMessageW(npp, NPPM_SETMENUITEMCHECK, (WPARAM)g_funcs[s.menuIndex].cmdID, FALSE);
        }
        if (!g_recPending) { stopOverlay(); return; }
    }

    int which = 0;
    SendMessageW(npp, NPPM_GETCURRENTSCINTILLA, 0, (LPARAM)&which);
    HWND sci = which ? g_npp.sciSecond : g_npp.sciMain;
    if (sci != g_sci || !g_sciFn) {
        if (g_sci) forgetHomes(e);
        g_sci = sci;
        g_sciFn = (SciFn)SendMessageW(sci, SCI_GETDIRECTFUNCTION, 0, 0);
        g_sciPtr = (intptr_t)SendMessageW(sci, SCI_GETDIRECTPOINTER, 0, 0);
        if (!g_sciFn) return;
    }

    RECT client;
    GetClientRect(sci, &client);
    int W = client.right, H = client.bottom;
    if (W < 40 || H < 40) { ShowWindow(g_overlay, SW_HIDE); return; }
    float ch = (float)Sci(SCI_TEXTHEIGHT, 0);
    float cw = (float)Sci(SCI_TEXTWIDTH, STYLE_DEFAULT, (intptr_t)"M");
    if (ch < 4 || cw < 2) return;
    if (!ensureDib(W, H)) return;
    ensureFont(cw, ch);

    // ---- refresh the view state
    e.W = W;
    e.H = H;
    e.cw = cw;
    e.ch = ch;
    e.textX = (float)Sci(SCI_GETMARGINLEFT) - (float)Sci(SCI_GETXOFFSET);
    for (int m = 0; m < 5; ++m) e.textX += (float)Sci(SCI_GETMARGINWIDTHN, (uintptr_t)m);

    LARGE_INTEGER now;
    QueryPerformanceCounter(&now);
    float dt = (float)((double)(now.QuadPart - im.last.QuadPart) / (double)im.freq.QuadPart);
    im.last = now;
    e.dt = clampf(dt, 0.001f, 0.05f);
#ifdef CRITTERS_CAPTURE
    capPoll(W, H);
    if (g_cap.pipe) e.dt = 1.0f / 60.0f;
#endif
    e.time += e.dt;
    e.frame++;

    e.bg = (COLORREF)Sci(SCI_STYLEGETBACK, STYLE_DEFAULT);
    e.fg = (COLORREF)Sci(SCI_STYLEGETFORE, STYLE_DEFAULT);
    e.dark = GetRValue(e.bg) * 3 + GetGValue(e.bg) * 6 + GetBValue(e.bg) < 1100;
    im.utf8 = Sci(SCI_GETCODEPAGE) == 65001;
    im.docLen = Sci(SCI_GETLENGTH);
    memset(im.styleKnown, 0, sizeof(im.styleKnown));

    POINT mp;
    GetCursorPos(&mp);
    ScreenToClient(sci, &mp);
    e.mouse = { (float)mp.x, (float)mp.y };
    e.mouseInside = mp.x >= 0 && mp.y >= 0 && mp.x < W && mp.y < H;
    intptr_t caretPos = Sci(SCI_GETCURRENTPOS);
    float caretY = (float)Sci(SCI_POINTYFROMPOSITION, 0, caretPos);
    e.caret = { clampf((float)Sci(SCI_POINTXFROMPOSITION, 0, caretPos), 0.0f, (float)W),
                clampf(caretY + ch * 0.5f, 0.0f, (float)H) };
    e.target = e.mouseInside ? e.mouse : e.caret;
#ifdef CRITTERS_CAPTURE
    capPointer(e);
#endif

    im.caretLineY = caretY;
    im.caretLineOn = false;
    if (Sci(SCI_GETELEMENTISSET, SC_ELEMENT_CARET_LINE_BACK) &&
        (GetFocus() == sci || Sci(SCI_GETCARETLINEVISIBLEALWAYS))) {
        uint32_t c = (uint32_t)Sci(SCI_GETELEMENTCOLOUR, SC_ELEMENT_CARET_LINE_BACK);
        im.caretLineBg = mix(e.bg, (COLORREF)(c & 0xFFFFFF), (float)(c >> 24) / 255.0f);
        im.caretLineOn = true;
    }

    e.typed.swap(im.pendingTyped);
    im.pendingTyped.clear();
    e.typingRate += ((float)e.typed.size() / e.dt - e.typingRate) * std::min(1.0f, e.dt * 2.0f);

    // ---- simulate
    for (Slot& s : g_slots) {
        if (!s.awake) continue;
        if (s.needsStart) { s.actor->start(e); s.needsStart = false; }
        s.actor->update(e);
    }
    updateLetters(e);

    // ---- draw
    memset(im.bits, 0, (size_t)W * H * 4);
    for (intptr_t pos : im.holes) {
        float x = (float)Sci(SCI_POINTXFROMPOSITION, 0, pos), y = (float)Sci(SCI_POINTYFROMPOSITION, 0, pos);
        if (x > -cw && y > -ch && x < W && y < H) e.hideCell({ x, y });
    }
    for (Slot& s : g_slots)
        if (s.awake && !s.needsStart) s.actor->draw(e);
    drawLetters(e);

    POINT origin = { 0, 0 };
    ClientToScreen(sci, &origin);
    SIZE size = { W, H };
    POINT src = { 0, 0 };
    BLENDFUNCTION bf = { AC_SRC_OVER, 0, 255, AC_SRC_ALPHA };
    UpdateLayeredWindow(g_overlay, nullptr, &origin, &size, im.memDC, &src, 0, &bf, ULW_ALPHA);
    if (!IsWindowVisible(g_overlay)) ShowWindow(g_overlay, SW_SHOWNOACTIVATE);

    recorderTick(e.dt);
#ifdef CRITTERS_CAPTURE
    capFrame(sci, im.bits, W);
#endif
}

// ---------------------------------------------------------------- lifecycle
static const wchar_t* OVERLAY_CLASS = L"CrittersOverlay";

static LRESULT CALLBACK overlayProc(HWND h, UINT msg, WPARAM w, LPARAM l) {
    if (msg == WM_TIMER) { tick(); return 0; }
    return DefWindowProcW(h, msg, w, l);
}

static void stopOverlay() {
    if (!g_overlay) return;
    KillTimer(g_overlay, 1);
    DestroyWindow(g_overlay);
    g_overlay = nullptr;
    for (Slot& s : g_slots) {
        if (!s.awake) continue;
        s.actor->stop(g_e);
        s.awake = false;
        SendMessageW(g_npp.npp, NPPM_SETMENUITEMCHECK, (WPARAM)g_funcs[s.menuIndex].cmdID, FALSE);
    }
    for (Letter& l : g_impl.letters) l.dead = true;
    g_impl.holes.clear();
    g_impl.sparks.clear();
    g_impl.pendingTyped.clear();
    freeGfx();
    g_sci = nullptr;
    g_sciFn = nullptr;
}

static void startOverlay() {
    if (g_overlay) return;
    Engine::Impl& im = g_impl;
    g_e.impl = &im;
    if (im.letters.empty()) {
        Letter dead = {};
        dead.dead = true;
        dead.home = -1;
        im.letters.assign(MAX_LETTERS, dead);
        im.sparks.reserve(MAX_SPARKS);
    }
    WNDCLASSW wc = {};
    wc.lpfnWndProc = overlayProc;
    wc.hInstance = g_inst;
    wc.lpszClassName = OVERLAY_CLASS;
    RegisterClassW(&wc);   // harmless if already registered
    // Click-through, never takes focus, owned by Notepad++ so it stays just above it.
    g_overlay = CreateWindowExW(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW,
                                OVERLAY_CLASS, L"", WS_POPUP, 0, 0, 0, 0, g_npp.npp, nullptr, g_inst, nullptr);
    if (!g_overlay) return;
    QueryPerformanceFrequency(&im.freq);
    QueryPerformanceCounter(&im.last);
    g_rng ^= (uint32_t)im.last.QuadPart | 1u;
    g_e.time = 0;
    g_e.frame = 0;
    g_e.typingRate = 0;
    SetTimer(g_overlay, 1, 15, nullptr);
}

static void setAwake(int slot, bool awake) {
    Slot& s = g_slots[slot];
    if (s.awake == awake) return;
    if (awake) {
        startOverlay();
        if (!g_overlay) return;
        s.awake = true;
        s.needsStart = true;
    } else {
        s.actor->stop(g_e);
        s.awake = false;
    }
    SendMessageW(g_npp.npp, NPPM_SETMENUITEMCHECK, (WPARAM)g_funcs[s.menuIndex].cmdID, awake);
}

template <int N> static void cmdToggle() { if (N < (int)g_slots.size()) setAwake(N, !g_slots[N].awake); }
#define T4(n) cmdToggle<n>, cmdToggle<n + 1>, cmdToggle<n + 2>, cmdToggle<n + 3>
static const PFUNCPLUGINCMD TOGGLES[MAX_SLOTS] = { T4(0), T4(4), T4(8), T4(12), T4(16), T4(20), T4(24), T4(28) };
#undef T4

static void cmdAll() { for (int i = 0; i < (int)g_slots.size(); ++i) setAwake(i, true); }
static void cmdSleep() { for (int i = 0; i < (int)g_slots.size(); ++i) setAwake(i, false); }

static void cmdRecord() {
    if (g_recPending) return;
    startOverlay();
    if (!g_overlay) return;
    g_recPending = true;
    g_recStarted = GetTickCount64();
    recorderStart(g_npp.npp, 10.0f);
    setStatus(L"Critters: recording a 10 second clip...");
}

static void addItem(const wchar_t* name, PFUNCPLUGINCMD fn);

static void cmdPetsFolder() {
    if (g_userPets.empty()) return;
    SHCreateDirectoryExW(nullptr, g_userPets.c_str(), nullptr);
    // Leave the format guide next to the user's pets.
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(g_inst, path, MAX_PATH);
    std::wstring dll = path;
    CopyFileW((dll.substr(0, dll.find_last_of(L'\\')) + L"\\pets\\README.txt").c_str(),
              (g_userPets + L"\\README.txt").c_str(), FALSE);
    ShellExecuteW(nullptr, L"open", g_userPets.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
}

// Every sub-folder with a pet.ini becomes a pet (and a menu item).
static void loadPets(const std::wstring& dir) {
    WIN32_FIND_DATAW fd;
    HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
    if (h == INVALID_HANDLE_VALUE) return;
    std::vector<std::wstring> names;
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && fd.cFileName[0] != L'.') names.push_back(fd.cFileName);
    } while (FindNextFileW(h, &fd));
    FindClose(h);
    std::sort(names.begin(), names.end());
    for (const std::wstring& n : names) {
        if ((int)g_slots.size() >= MAX_SLOTS) break;
        Actor* pet = createPet((dir + L"\\" + n).c_str(), (int)g_slots.size());
        if (!pet) continue;
        g_slots.push_back({ pet, false, false, g_funcCount });
        addItem((std::wstring(L"Pet: ") + pet->name()).c_str(), TOGGLES[g_slots.size() - 1]);
    }
}

static void cmdAbout() {
    MessageBoxW(g_npp.npp,
                L"Critters\n\n"
                L"Creatures that live on your code. They chase the mouse or the caret,\n"
                L"knock letters off their lines, carry words away and bring them back.\n\n"
                L"Purely visual: your document is never modified.\n"
                L"Wake them from this menu; press Esc to put everything to sleep.\n"
                L"\"Record a 10 second GIF\" saves a clip to Pictures\\Critters.",
                L"Critters", MB_OK);
}

static void addItem(const wchar_t* name, PFUNCPLUGINCMD fn) {
    FuncItem& f = g_funcs[g_funcCount++];
    wcsncpy_s(f.itemName, name ? name : L"", _TRUNCATE);
    f.pFunc = fn;
    f.cmdID = 0;
    f.init2Check = false;
    f.pShKey = nullptr;
}

// ---------------------------------------------------------------- plugin exports
extern "C" {

__declspec(dllexport) void setInfo(NppData data) {
    g_npp = data;
    Actor* actors[] = { createSpider(), createCat(), createAnts(), createSparks() };
    for (Actor* a : actors) {
        if (!a) continue;
        g_slots.push_back({ a, false, false, g_funcCount });
        addItem(a->name(), TOGGLES[g_slots.size() - 1]);
    }
    // Pets: the ones shipped next to the DLL, then the user's own.
    size_t builtIn = g_slots.size();
    addItem(nullptr, nullptr);   // separator
    wchar_t path[MAX_PATH] = {};
    GetModuleFileNameW(g_inst, path, MAX_PATH);
    std::wstring dll = path;
    loadPets(dll.substr(0, dll.find_last_of(L'\\')) + L"\\pets");
    wchar_t cfg[MAX_PATH] = {};
    SendMessageW(g_npp.npp, NPPM_GETPLUGINSCONFIGDIR, MAX_PATH, (LPARAM)cfg);
    if (cfg[0]) {
        g_userPets = std::wstring(cfg) + L"\\Critters\\pets";
        loadPets(g_userPets);
    }
    if (g_slots.size() == builtIn) --g_funcCount;   // no pets: drop the extra separator
    addItem(nullptr, nullptr);
    addItem(L"Wake everything", cmdAll);
    addItem(L"Sleep everything (Esc)", cmdSleep);
    addItem(nullptr, nullptr);
    addItem(L"Open my pets folder", cmdPetsFolder);
    addItem(L"Record a 10 second GIF", cmdRecord);
    addItem(L"About", cmdAbout);
}

__declspec(dllexport) const wchar_t* getName() { return L"Critters"; }

__declspec(dllexport) FuncItem* getFuncsArray(int* count) {
    *count = g_funcCount;
    return g_funcs;
}

__declspec(dllexport) void beNotified(void* notification) {
    const SciNotification* n = (const SciNotification*)notification;
    if (!n) return;
    unsigned code = n->hdr.code;
    if (code == NPPN_SHUTDOWN) { stopOverlay(); return; }
    if (!g_overlay || !g_sciFn) return;
    if (code == NPPN_BUFFERACTIVATED) { forgetHomes(g_e); return; }
    if (n->hdr.hwndFrom != g_sci) return;
    if (code == SCN_MODIFIED) {
        if (n->modificationType & SC_MOD_INSERTTEXT) shiftPositions(g_e, n->position, n->length);
        else if (n->modificationType & SC_MOD_DELETETEXT) shiftPositions(g_e, n->position, -n->length);
    } else if (code == SCN_CHARADDED && n->ch > 32 && g_impl.pendingTyped.size() < 64) {
        intptr_t pos = Sci(SCI_GETCURRENTPOS);
        V2 p = { (float)Sci(SCI_POINTXFROMPOSITION, 0, pos) - g_e.cw * 0.5f,
                 (float)Sci(SCI_POINTYFROMPOSITION, 0, pos) + g_e.ch * 0.5f };
        g_impl.pendingTyped.push_back({ (wchar_t)n->ch, p });
    }
}

__declspec(dllexport) LRESULT messageProc(UINT, WPARAM, LPARAM) { return TRUE; }

__declspec(dllexport) BOOL isUnicode() { return TRUE; }

}   // extern "C"

BOOL APIENTRY DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) g_inst = inst;
    return TRUE;
}
