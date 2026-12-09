// recorder.cpp - Critters clip recorder.
//
// Records a top-level window (as it appears on screen, so layered overlay windows above it are
// included) into a looping animated GIF89a written by a self-contained encoder.
//
//   UI thread  : recorderTick() only keeps time and, about 12.5 times per second, asks the worker
//                for a frame (a mutex + a condition variable: microseconds). The screen BitBlt
//                itself costs 5-20 ms under DWM, so it deliberately does NOT run on the UI thread.
//   worker     : BitBlts the window rectangle from the screen DC (SRCCOPY | CAPTUREBLT) into a
//                full-resolution DIB section, downscales it (area-average box filter), stores it
//                as a run-length delta against the previous frame (bounded memory) and gathers a
//                colour histogram; once capture is over it builds one global palette, LZW-encodes
//                the frames (changed rectangle + transparent unchanged pixels) and writes the file.
//
// Extra libraries: dwmapi.lib shell32.lib ole32.lib (also requested through #pragma comment).

#include <windows.h>
#include <dwmapi.h>
#include <shlobj.h>
#include <knownfolders.h>

#include <algorithm>
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <vector>

#pragma comment(lib, "dwmapi.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")

void recorderStart(HWND nppWindow, float seconds);
bool recorderActive();
void recorderTick(float dt);
const wchar_t* recorderTakeFinished();

namespace {

// ------------------------------------------------------------------ tunables
const int    kMaxWidth      = 800;                  // output is at most this wide
const int    kMaxHeight     = 1000;                 // ... and this tall
const double kFrameInterval = 0.08;                 // 12.5 fps -> exactly 8 centiseconds
const float  kMinSeconds    = 0.2f;
const float  kMaxSeconds    = 60.0f;
const size_t kMemoryBudget  = 96u * 1024u * 1024u;  // stored frame data; capture ends early beyond it

enum : int { ST_IDLE = 0, ST_CAPTURING = 1, ST_ENCODING = 2 };

// ------------------------------------------------------------------ small helpers
double qpcSeconds(const LARGE_INTEGER& from) {
    LARGE_INTEGER freq, now;
    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&now);
    return double(now.QuadPart - from.QuadPart) / double(freq.QuadPart);
}

// The screen DC works in physical pixels. If the host process is DPI-unaware or only system-aware,
// window rectangles would be virtualised and the capture would hit the wrong area, so everything
// that measures or grabs runs with the thread switched to per-monitor awareness (Windows 10 1607+;
// looked up dynamically, silently skipped on older systems). Returns the previous context.
typedef HANDLE (WINAPI *SetThreadDpiCtxFn)(HANDLE);
HANDLE setThreadDpiContext(HANDLE ctx) {
    static const SetThreadDpiCtxFn fn = reinterpret_cast<SetThreadDpiCtxFn>(
        reinterpret_cast<void*>(GetProcAddress(GetModuleHandleW(L"user32.dll"), "SetThreadDpiAwarenessContext")));
    return fn ? fn(ctx) : nullptr;
}
HANDLE enterPhysicalPixels() {
    HANDLE old = setThreadDpiContext(reinterpret_cast<HANDLE>(INT_PTR(-4)));        // PER_MONITOR_AWARE_V2
    if (!old) old = setThreadDpiContext(reinterpret_cast<HANDLE>(INT_PTR(-3)));     // PER_MONITOR_AWARE
    return old;
}

// True visible bounds of a top-level window, in the coordinate space of the screen DC.
bool windowBounds(HWND w, RECT& out) {
    RECT wr;
    if (!GetWindowRect(w, &wr)) return false;
    out = wr;
    RECT fr;
    if (SUCCEEDED(DwmGetWindowAttribute(w, DWMWA_EXTENDED_FRAME_BOUNDS, &fr, sizeof(fr)))) {
        // DWM reports physical pixels; if this process is DPI-virtualised the two rectangles live
        // in different coordinate spaces. Only trust the DWM one when it sits inside GetWindowRect.
        const int tol = 2;
        if (fr.right > fr.left && fr.bottom > fr.top &&
            fr.left >= wr.left - tol && fr.top >= wr.top - tol &&
            fr.right <= wr.right + tol && fr.bottom <= wr.bottom + tol)
            out = fr;
    }
    // A maximised window hangs a few pixels over the monitor edges: keep to its monitor.
    RECT clip;
    clip.left   = GetSystemMetrics(SM_XVIRTUALSCREEN);
    clip.top    = GetSystemMetrics(SM_YVIRTUALSCREEN);
    clip.right  = clip.left + GetSystemMetrics(SM_CXVIRTUALSCREEN);
    clip.bottom = clip.top + GetSystemMetrics(SM_CYVIRTUALSCREEN);
    if (IsZoomed(w)) {
        MONITORINFO mi = {};
        mi.cbSize = sizeof(mi);
        if (GetMonitorInfoW(MonitorFromWindow(w, MONITOR_DEFAULTTONEAREST), &mi)) clip = mi.rcMonitor;
    }
    RECT r;
    if (!IntersectRect(&r, &out, &clip)) return false;
    out = r;
    return true;
}

// ------------------------------------------------------------------ box-filter downscaler
struct Axis {
    std::vector<int>      first;   // first source index per destination index
    std::vector<int>      offset;  // offset into weights (size n + 1)
    std::vector<uint32_t> weights; // overlap weights; they sum to the source length per destination
    void build(int src, int dst) {
        first.resize(dst);
        offset.resize(dst + 1);
        weights.clear();
        for (int d = 0; d < dst; ++d) {
            const int64_t a = int64_t(d) * src, b = int64_t(d + 1) * src; // in units of 1/dst source px
            const int i0 = int(a / dst), i1 = int((b - 1) / dst);
            first[d] = i0;
            offset[d] = int(weights.size());
            for (int i = i0; i <= i1; ++i) {
                const int64_t lo = std::max<int64_t>(a, int64_t(i) * dst);
                const int64_t hi = std::min<int64_t>(b, int64_t(i + 1) * dst);
                weights.push_back(uint32_t(hi - lo));
            }
        }
        offset[dst] = int(weights.size());
    }
};

struct Scaler {
    int sw = 0, sh = 0, dw = 0, dh = 0;
    Axis ax, ay;
    std::vector<uint32_t> hrow;
    std::vector<uint64_t> acc;
    void init(int sw_, int sh_, int dw_, int dh_) {
        sw = sw_; sh = sh_; dw = dw_; dh = dh_;
        ax.build(sw, dw);
        ay.build(sh, dh);
        hrow.resize(size_t(dw) * 3);
        acc.resize(size_t(dw) * 3);
    }
    // src: sw*sh BGRX (top-down), dst: dw*dh 0x00RRGGBB
    void run(const uint32_t* src, uint32_t* dst) {
        if (sw == dw && sh == dh) {
            const size_t n = size_t(sw) * sh;
            for (size_t i = 0; i < n; ++i) dst[i] = src[i] & 0xFFFFFFu;
            return;
        }
        const uint64_t total = uint64_t(sw) * uint64_t(sh);
        const uint64_t half = total / 2;
        for (int oy = 0; oy < dh; ++oy) {
            std::fill(acc.begin(), acc.end(), uint64_t(0));
            const int ny = ay.offset[oy + 1] - ay.offset[oy];
            for (int k = 0; k < ny; ++k) {
                const uint32_t* row = src + size_t(ay.first[oy] + k) * sw;
                const uint32_t wy = ay.weights[ay.offset[oy] + k];
                for (int ox = 0; ox < dw; ++ox) {
                    const uint32_t* p = row + ax.first[ox];
                    const uint32_t* w = &ax.weights[ax.offset[ox]];
                    const int nx = ax.offset[ox + 1] - ax.offset[ox];
                    uint32_t b = 0, g = 0, r = 0;
                    for (int i = 0; i < nx; ++i) {
                        const uint32_t c = p[i], wi = w[i];
                        b += (c & 0xFF) * wi;
                        g += ((c >> 8) & 0xFF) * wi;
                        r += ((c >> 16) & 0xFF) * wi;
                    }
                    uint64_t* a = &acc[size_t(ox) * 3];
                    a[0] += uint64_t(b) * wy;
                    a[1] += uint64_t(g) * wy;
                    a[2] += uint64_t(r) * wy;
                }
            }
            uint32_t* out = dst + size_t(oy) * dw;
            for (int ox = 0; ox < dw; ++ox) {
                const uint64_t* a = &acc[size_t(ox) * 3];
                const uint32_t b = uint32_t((a[0] + half) / total);
                const uint32_t g = uint32_t((a[1] + half) / total);
                const uint32_t r = uint32_t((a[2] + half) / total);
                out[ox] = (r << 16) | (g << 8) | b;
            }
        }
    }
};

// ------------------------------------------------------------------ colour histogram (exact colours)
struct Histogram {
    static const uint32_t kCap  = 1u << 20;
    static const uint32_t kMaxN = 700000;
    std::vector<uint32_t> keys;   // colour + 1, 0 = empty
    std::vector<uint32_t> vals;   // pixel count; later the palette index
    uint32_t n = 0;
    void init() { keys.assign(kCap, 0); vals.assign(kCap, 0); n = 0; }
    static uint32_t hash(uint32_t c) { return (c * 2654435761u) >> 12; }
    // returns slot or -1 if absent
    int find(uint32_t c) const {
        uint32_t h = hash(c) & (kCap - 1);
        const uint32_t k = c + 1;
        for (;;) {
            if (keys[h] == k) return int(h);
            if (!keys[h]) return -1;
            h = (h + 1) & (kCap - 1);
        }
    }
    void add(uint32_t c, uint32_t count) {
        uint32_t h = hash(c) & (kCap - 1);
        const uint32_t k = c + 1;
        for (;;) {
            if (keys[h] == k) {
                const uint32_t v = vals[h] + count;
                vals[h] = v < vals[h] ? 0xFFFFFFFFu : v;
                return;
            }
            if (!keys[h]) {
                if (n >= kMaxN) return;   // table full: such colours get nearest-matched later
                keys[h] = k; vals[h] = count; ++n;
                return;
            }
            h = (h + 1) & (kCap - 1);
        }
    }
};

// ------------------------------------------------------------------ stored (delta + RLE) frames
// Token stream: varint(n << 2 | type); type 0 = n pixels unchanged, 1 = run of n pixels of one
// colour (3 bytes follow), 2 = n literal pixels (3n bytes follow). Colours are B,G,R.
struct StoredFrame {
    double t = 0;                 // capture time, seconds from the start
    std::vector<uint8_t> data;
};

inline void putVar(std::vector<uint8_t>& v, uint64_t x) {
    while (x >= 0x80) { v.push_back(uint8_t(x) | 0x80); x >>= 7; }
    v.push_back(uint8_t(x));
}
inline uint64_t getVar(const uint8_t*& p) {
    uint64_t x = 0; int s = 0;
    for (;;) { const uint8_t b = *p++; x |= uint64_t(b & 0x7F) << s; if (!(b & 0x80)) break; s += 7; }
    return x;
}
inline void putColour(std::vector<uint8_t>& v, uint32_t c) {
    v.push_back(uint8_t(c)); v.push_back(uint8_t(c >> 8)); v.push_back(uint8_t(c >> 16));
}

// prev == nullptr for the first frame
void packFrame(const uint32_t* cur, const uint32_t* prev, size_t n, std::vector<uint8_t>& out, Histogram& hist) {
    auto changed = [&](size_t i) { return !prev || cur[i] != prev[i]; };
    size_t i = 0;
    while (i < n) {
        if (!changed(i)) {
            size_t j = i + 1;
            while (j < n && cur[j] == prev[j]) ++j;
            putVar(out, uint64_t(j - i) << 2);
            i = j;
            continue;
        }
        size_t j = i + 1;
        while (j < n && cur[j] == cur[i] && changed(j)) ++j;
        if (j - i >= 3) {
            putVar(out, (uint64_t(j - i) << 2) | 1);
            putColour(out, cur[i]);
            hist.add(cur[i], uint32_t(std::min<size_t>(j - i, 0x7FFFFFFF)));
            i = j;
            continue;
        }
        const size_t ls = i;
        while (i < n && changed(i)) {
            if (i + 2 < n && cur[i + 1] == cur[i] && cur[i + 2] == cur[i] && changed(i + 1) && changed(i + 2)) break;
            ++i;
        }
        putVar(out, (uint64_t(i - ls) << 2) | 2);
        for (size_t k = ls; k < i; ++k) { putColour(out, cur[k]); hist.add(cur[k], 1); }
    }
}

// ------------------------------------------------------------------ palette (variance-split median cut + k-means)
struct ColourEntry { uint8_t r, g, b, idx; uint32_t count; uint32_t slot; };
struct Rgb { uint8_t r, g, b; };

struct Box {
    int lo = 0, hi = 0;           // entry range [lo, hi)
    double sse = 0;               // weighted squared error -> split priority
    int axis = 0;
    double mean = 0;              // mean on the split axis
};

void measureBox(const std::vector<ColourEntry>& e, Box& b) {
    double w = 0, s[3] = {0, 0, 0}, q[3] = {0, 0, 0};
    for (int i = b.lo; i < b.hi; ++i) {
        const double c = e[i].count;
        const double v[3] = {double(e[i].r), double(e[i].g), double(e[i].b)};
        w += c;
        for (int k = 0; k < 3; ++k) { s[k] += c * v[k]; q[k] += c * v[k] * v[k]; }
    }
    b.sse = 0; b.axis = 0; b.mean = 0;
    if (w <= 0 || b.hi - b.lo < 2) return;
    double best = -1;
    for (int k = 0; k < 3; ++k) {
        const double var = q[k] - s[k] * s[k] / w;
        b.sse += var > 0 ? var : 0;
        if (var > best) { best = var; b.axis = k; b.mean = s[k] / w; }
    }
}

Rgb boxColour(const std::vector<ColourEntry>& e, const Box& b) {
    double w = 0, s[3] = {0, 0, 0};
    for (int i = b.lo; i < b.hi; ++i) {
        const double c = e[i].count;
        w += c; s[0] += c * e[i].r; s[1] += c * e[i].g; s[2] += c * e[i].b;
    }
    if (w <= 0) w = 1;
    Rgb o;
    o.r = uint8_t(s[0] / w + 0.5); o.g = uint8_t(s[1] / w + 0.5); o.b = uint8_t(s[2] / w + 0.5);
    return o;
}

inline int nearestColour(const std::vector<Rgb>& pal, int r, int g, int b) {
    int best = 0, bestD = 0x7FFFFFFF;
    const int n = int(pal.size());
    for (int i = 0; i < n; ++i) {
        const int dr = r - pal[i].r, dg = g - pal[i].g, db = b - pal[i].b;
        const int d = dr * dr * 2 + dg * dg * 4 + db * db;   // rough luminance weighting
        if (d < bestD) { bestD = d; best = i; }
    }
    return best;
}

// Builds a palette of at most maxColours and assigns e[i].idx.
void buildPalette(std::vector<ColourEntry>& e, int maxColours, std::vector<Rgb>& pal) {
    pal.clear();
    const int n = int(e.size());
    if (n == 0) { Rgb z = {0, 0, 0}; pal.push_back(z); return; }
    if (n <= maxColours) {                       // every colour fits: lossless
        for (int i = 0; i < n; ++i) { Rgb c = {e[i].r, e[i].g, e[i].b}; pal.push_back(c); e[i].idx = uint8_t(i); }
        return;
    }
    std::vector<Box> boxes;
    Box first; first.lo = 0; first.hi = n;
    measureBox(e, first);
    boxes.push_back(first);
    while (int(boxes.size()) < maxColours) {
        int bi = -1; double best = 0;
        for (int i = 0; i < int(boxes.size()); ++i)
            if (boxes[i].sse > best) { best = boxes[i].sse; bi = i; }
        if (bi < 0) break;
        Box b = boxes[bi];
        const int axis = b.axis; const double mean = b.mean;
        auto mid = std::partition(e.begin() + b.lo, e.begin() + b.hi, [axis, mean](const ColourEntry& c) {
            const int v = axis == 0 ? c.r : axis == 1 ? c.g : c.b;
            return double(v) <= mean;
        });
        const int m = int(mid - e.begin());
        if (m == b.lo || m == b.hi) { boxes[bi].sse = 0; continue; }
        Box l, r; l.lo = b.lo; l.hi = m; r.lo = m; r.hi = b.hi;
        measureBox(e, l); measureBox(e, r);
        boxes[bi] = l; boxes.push_back(r);
    }
    for (const Box& b : boxes) pal.push_back(boxColour(e, b));

    // A few k-means rounds tighten the palette (skipped when it would take long).
    const int k = int(pal.size());
    int rounds = (double(n) * k <= 4.0e7) ? 3 : 0;
    std::vector<double> sum;
    while (rounds-- > 0) {
        sum.assign(size_t(k) * 4, 0.0);
        for (int i = 0; i < n; ++i) {
            const int p = nearestColour(pal, e[i].r, e[i].g, e[i].b);
            const double c = e[i].count;
            double* s = &sum[size_t(p) * 4];
            s[0] += c * e[i].r; s[1] += c * e[i].g; s[2] += c * e[i].b; s[3] += c;
        }
        for (int p = 0; p < k; ++p) {
            const double* s = &sum[size_t(p) * 4];
            if (s[3] > 0) {
                pal[p].r = uint8_t(s[0] / s[3] + 0.5); pal[p].g = uint8_t(s[1] / s[3] + 0.5); pal[p].b = uint8_t(s[2] / s[3] + 0.5);
            }
        }
    }
    for (int i = 0; i < n; ++i) e[i].idx = uint8_t(nearestColour(pal, e[i].r, e[i].g, e[i].b));
}

// ------------------------------------------------------------------ buffered file output
struct FileOut {
    HANDLE h = INVALID_HANDLE_VALUE;
    std::vector<uint8_t> buf;
    bool ok = true;
    bool open(const wchar_t* path) {
        h = CreateFileW(path, GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
        buf.reserve(1 << 16);
        ok = h != INVALID_HANDLE_VALUE;
        return ok;
    }
    void flush() {
        size_t off = 0;
        while (ok && off < buf.size()) {
            DWORD wrote = 0;
            if (!WriteFile(h, buf.data() + off, DWORD(buf.size() - off), &wrote, nullptr) || !wrote) ok = false;
            off += wrote;
        }
        buf.clear();
    }
    void put(uint8_t b) { buf.push_back(b); if (buf.size() >= (1 << 16)) flush(); }
    void put16(int v) { put(uint8_t(v & 0xFF)); put(uint8_t((v >> 8) & 0xFF)); }
    void write(const void* p, size_t n) { const uint8_t* s = static_cast<const uint8_t*>(p); for (size_t i = 0; i < n; ++i) put(s[i]); }
    bool close() {
        if (h == INVALID_HANDLE_VALUE) return false;
        flush();
        CloseHandle(h);
        h = INVALID_HANDLE_VALUE;
        return ok;
    }
};

// ------------------------------------------------------------------ GIF LZW
struct Lzw {
    FileOut* out = nullptr;
    uint8_t block[255];
    int blockLen = 0;
    uint32_t bits = 0;
    int bitCount = 0;
    int32_t hkey[8192];
    int16_t hval[8192];

    void emitByte(uint8_t b) {
        block[blockLen++] = b;
        if (blockLen == 255) { out->put(255); out->write(block, 255); blockLen = 0; }
    }
    void emit(int code, int size) {
        bits |= uint32_t(code) << bitCount;
        bitCount += size;
        while (bitCount >= 8) { emitByte(uint8_t(bits & 0xFF)); bits >>= 8; bitCount -= 8; }
    }
    void resetTable() { std::memset(hkey, 0xFF, sizeof(hkey)); }

    void encode(FileOut& o, const uint8_t* px, size_t n, int minCodeSize) {
        out = &o; blockLen = 0; bits = 0; bitCount = 0;
        o.put(uint8_t(minCodeSize));
        const int clear = 1 << minCodeSize, eoi = clear + 1;
        int next = eoi, size = minCodeSize + 1;   // 'next' = last assigned code
        resetTable();
        emit(clear, size);
        if (n) {
            int cur = px[0];
            for (size_t i = 1; i < n; ++i) {
                const int c = px[i];
                const int32_t key = (cur << 8) | c;
                uint32_t h = (uint32_t(key) * 2654435761u) >> 19;   // 13 bits
                int found = -1;
                while (hkey[h] != -1) {
                    if (hkey[h] == key) { found = hval[h]; break; }
                    h = (h + 1) & 8191;
                }
                if (found >= 0) { cur = found; continue; }
                emit(cur, size);
                ++next;
                hkey[h] = key; hval[h] = int16_t(next);
                if (next >= (1 << size)) ++size;
                if (next == 4095) {
                    emit(clear, size);
                    resetTable();
                    next = eoi; size = minCodeSize + 1;
                }
                cur = c;
            }
            emit(cur, size);
        }
        emit(eoi, size);
        if (bitCount > 0) emitByte(uint8_t(bits & 0xFF));
        if (blockLen) { o.put(uint8_t(blockLen)); o.write(block, size_t(blockLen)); blockLen = 0; }
        o.put(0);
    }
};

// ------------------------------------------------------------------ session
struct Session {
    // --- set by the UI thread before the worker starts, read-only afterwards
    HWND    hwnd = nullptr;
    HMODULE module = nullptr;     // keeps the DLL loaded while the worker runs
    int     sw = 0, sh = 0, dw = 0, dh = 0;
    double  duration = 0;
    SYSTEMTIME started = {};
    LARGE_INTEGER t0 = {};
    // --- UI thread only
    double  nextCapture = 0;
    // --- shared, guarded by m
    std::mutex m;
    std::condition_variable cv;
    bool    request = false;      // UI asks for one frame
    bool    busy = false;         // worker is capturing / processing a frame
    bool    captureDone = false;
    double  endT = 0;
    std::atomic<bool> stopEarly{false};
    // --- worker only
    int     sx = 0, sy = 0;       // current top-left of the captured rectangle
    HDC     screenDC = nullptr, memDC = nullptr;
    HBITMAP bmp = nullptr;
    HGDIOBJ oldBmp = nullptr;
    uint32_t* bits = nullptr;
    std::vector<StoredFrame> frames;
    size_t  storedBytes = 0;
    Histogram hist;
};

std::atomic<int> g_state{ST_IDLE};
Session*  g_cap = nullptr;                 // UI thread only, valid while ST_CAPTURING
SRWLOCK   g_pathLock = SRWLOCK_INIT;
wchar_t   g_finishedPath[MAX_PATH * 2] = {};
bool      g_finishedReady = false;
wchar_t   g_returnedPath[MAX_PATH * 2] = {};

// ------------------------------------------------------------------ output path
bool dirExists(const wchar_t* p) {
    const DWORD a = GetFileAttributesW(p);
    return a != INVALID_FILE_ATTRIBUTES && (a & FILE_ATTRIBUTE_DIRECTORY);
}

bool makeOutputPath(const SYSTEMTIME& st, wchar_t* out, size_t cap) {
    wchar_t base[MAX_PATH] = {};
    PWSTR pics = nullptr;
    if (SUCCEEDED(SHGetKnownFolderPath(FOLDERID_Pictures, KF_FLAG_CREATE, nullptr, &pics)) && pics && lstrlenW(pics) < MAX_PATH - 40)
        lstrcpynW(base, pics, MAX_PATH);
    if (pics) CoTaskMemFree(pics);
    if (!base[0]) {
        wchar_t prof[MAX_PATH] = {};
        const DWORD n = GetEnvironmentVariableW(L"USERPROFILE", prof, MAX_PATH);
        if (n > 0 && n < MAX_PATH - 60) {
            wsprintfW(base, L"%s\\Pictures", prof);
            CreateDirectoryW(base, nullptr);
            if (!dirExists(base)) base[0] = 0;
        }
    }
    if (!base[0]) {
        const DWORD n = GetTempPathW(MAX_PATH, base);
        if (!n || n >= MAX_PATH - 60) return false;
        if (base[n - 1] == L'\\') base[n - 1] = 0;
    }
    wchar_t dir[MAX_PATH + 32];
    wsprintfW(dir, L"%s\\Critters", base);
    CreateDirectoryW(dir, nullptr);
    if (!dirExists(dir)) return false;
    wchar_t path[MAX_PATH * 2];
    {   // sweep temporaries left behind by a process that exited in the middle of an encode
        wsprintfW(path, L"%s\\clip_*.gif.tmp", dir);
        WIN32_FIND_DATAW fd;
        const HANDLE h = FindFirstFileW(path, &fd);
        if (h != INVALID_HANDLE_VALUE) {
            FILETIME nowFt;
            GetSystemTimeAsFileTime(&nowFt);
            ULARGE_INTEGER now64; now64.LowPart = nowFt.dwLowDateTime; now64.HighPart = nowFt.dwHighDateTime;
            do {
                ULARGE_INTEGER t; t.LowPart = fd.ftLastWriteTime.dwLowDateTime; t.HighPart = fd.ftLastWriteTime.dwHighDateTime;
                if (now64.QuadPart > t.QuadPart && now64.QuadPart - t.QuadPart > 10ull * 60 * 10000000) {   // older than 10 minutes
                    wchar_t stale[MAX_PATH * 2];
                    if (lstrlenW(dir) + lstrlenW(fd.cFileName) + 2 < MAX_PATH * 2) {
                        wsprintfW(stale, L"%s\\%s", dir, fd.cFileName);
                        DeleteFileW(stale);
                    }
                }
            } while (FindNextFileW(h, &fd));
            FindClose(h);
        }
    }
    for (int i = 1; i < 100; ++i) {
        if (i == 1)
            wsprintfW(path, L"%s\\clip_%04d%02d%02d_%02d%02d%02d.gif", dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
        else
            wsprintfW(path, L"%s\\clip_%04d%02d%02d_%02d%02d%02d_%d.gif", dir, st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond, i);
        if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) break;
    }
    if (size_t(lstrlenW(path)) + 8 >= cap) return false;
    lstrcpyW(out, path);
    return true;
}

// ------------------------------------------------------------------ encoding (worker)
struct PendingFrame {
    bool valid = false;
    int x = 0, y = 0, w = 0, h = 0;
    int delay = 0;                 // centiseconds
    bool transparent = false;
    std::vector<uint8_t> px;
};

void writeFrame(FileOut& f, Lzw& lzw, const PendingFrame& p, int transIdx, int minCodeSize) {
    int delay = p.delay;
    if (delay < 2) delay = 2;
    if (delay > 65535) delay = 65535;
    f.put(0x21); f.put(0xF9); f.put(4);
    f.put(uint8_t(0x04 | (p.transparent ? 1 : 0)));     // disposal 1 (leave in place)
    f.put16(delay);
    f.put(uint8_t(p.transparent ? transIdx : 0));
    f.put(0);
    f.put(0x2C);
    f.put16(p.x); f.put16(p.y); f.put16(p.w); f.put16(p.h);
    f.put(0);
    lzw.encode(f, p.px.data(), p.px.size(), minCodeSize);
}

bool encodeGif(Session& s, const wchar_t* path) {
    const int W = s.dw, H = s.dh;
    const size_t N = size_t(W) * H;
    const size_t nFrames = s.frames.size();
    if (!nFrames) return false;

    // palette from the histogram
    std::vector<ColourEntry> entries;
    entries.reserve(s.hist.n);
    for (uint32_t i = 0; i < Histogram::kCap; ++i) {
        if (!s.hist.keys[i]) continue;
        const uint32_t c = s.hist.keys[i] - 1;
        ColourEntry e;
        e.r = uint8_t(c >> 16); e.g = uint8_t(c >> 8); e.b = uint8_t(c); e.idx = 0;
        e.count = s.hist.vals[i]; e.slot = i;
        entries.push_back(e);
    }
    std::vector<Rgb> pal;
    buildPalette(entries, 255, pal);
    for (const ColourEntry& e : entries) s.hist.vals[e.slot] = e.idx;
    entries.clear(); entries.shrink_to_fit();

    const int transIdx = int(pal.size());                 // <= 255
    int bitsPP = 1;
    while ((1 << bitsPP) < transIdx + 1) ++bitsPP;
    const int minCodeSize = bitsPP < 2 ? 2 : bitsPP;

    // frame delays (centiseconds) from the real capture times, without accumulating rounding error
    std::vector<int> delays(nFrames);
    for (size_t i = 0; i < nFrames; ++i) {
        const double a = s.frames[i].t;
        double b = (i + 1 < nFrames) ? s.frames[i + 1].t : s.endT;
        if (i + 1 == nFrames && b < a + 0.02) b = a + kFrameInterval;
        const long long ca = (long long)(a * 100.0 + 0.5), cb = (long long)(b * 100.0 + 0.5);
        delays[i] = int(std::max<long long>(1, cb - ca));
    }

    FileOut f;
    if (!f.open(path)) return false;
    f.write("GIF89a", 6);
    f.put16(W); f.put16(H);
    f.put(uint8_t(0x80 | 0x70 | (bitsPP - 1)));
    f.put(0); f.put(0);
    for (int i = 0; i < (1 << bitsPP); ++i) {
        if (i < int(pal.size())) { f.put(pal[i].r); f.put(pal[i].g); f.put(pal[i].b); }
        else { f.put(0); f.put(0); f.put(0); }
    }
    static const uint8_t loopExt[] = {0x21, 0xFF, 0x0B, 'N', 'E', 'T', 'S', 'C', 'A', 'P', 'E', '2', '.', '0', 0x03, 0x01, 0x00, 0x00, 0x00};
    f.write(loopExt, sizeof(loopExt));

    std::vector<uint8_t> canvas(N, 0);      // palette index currently shown at each pixel
    std::vector<uint8_t> frame(N, 0);       // this frame: index or transIdx
    Lzw* lzw = new Lzw;
    PendingFrame pend;
    // Colours that did not fit in the histogram (only possible with photographic content) are
    // matched through a lazily filled 5-6-5 lookup so the encode stays fast.
    std::vector<uint16_t> coarse;
    uint32_t lastColour = 0xFFFFFFFFu; uint8_t lastIdx = 0;
    auto mapColour = [&](uint32_t c) -> uint8_t {
        if (c == lastColour) return lastIdx;
        const int slot = s.hist.find(c);
        uint8_t idx;
        if (slot >= 0) idx = uint8_t(s.hist.vals[slot]);
        else {
            if (coarse.empty()) coarse.assign(65536, 0xFFFF);
            const uint32_t key = ((c >> 19) & 31) << 11 | ((c >> 10) & 63) << 5 | ((c >> 3) & 31);
            if (coarse[key] == 0xFFFF)
                coarse[key] = uint16_t(nearestColour(pal, int((c >> 16) & 255), int((c >> 8) & 255), int(c & 255)));
            idx = uint8_t(coarse[key]);
        }
        lastColour = c; lastIdx = idx;
        return idx;
    };

    for (size_t fi = 0; fi < nFrames && f.ok; ++fi) {
        const bool first = fi == 0;
        std::vector<uint8_t>& data = s.frames[fi].data;
        const uint8_t* p = data.data();
        const uint8_t* end = p + data.size();
        const uint8_t tr = uint8_t(transIdx);
        if (!first) std::memset(frame.data(), tr, N);
        int x0 = W, y0 = H, x1 = -1, y1 = -1;
        size_t pos = 0;
        auto setPixel = [&](size_t i, uint8_t idx) {
            if (!first && canvas[i] == idx) return;      // quantises to what is already there
            canvas[i] = idx; frame[i] = idx;
            const int x = int(i % size_t(W)), y = int(i / size_t(W));
            if (x < x0) x0 = x;
            if (x > x1) x1 = x;
            if (y < y0) y0 = y;
            if (y > y1) y1 = y;
        };
        while (p < end && pos < N) {
            const uint64_t tok = getVar(p);
            const int type = int(tok & 3);
            size_t cnt = size_t(tok >> 2);
            if (cnt > N - pos) cnt = N - pos;
            if (type == 0) { pos += cnt; }
            else if (type == 1) {
                const uint32_t c = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16);
                p += 3;
                const uint8_t idx = mapColour(c);
                for (size_t k = 0; k < cnt; ++k) setPixel(pos + k, idx);
                pos += cnt;
            } else {
                for (size_t k = 0; k < cnt; ++k) {
                    const uint32_t c = uint32_t(p[0]) | (uint32_t(p[1]) << 8) | (uint32_t(p[2]) << 16);
                    p += 3;
                    setPixel(pos + k, mapColour(c));
                }
                pos += cnt;
            }
        }
        std::vector<uint8_t>().swap(data);               // release as we go

        if (first) { x0 = 0; y0 = 0; x1 = W - 1; y1 = H - 1; }
        if (x1 < x0) {                                   // nothing visible changed: lengthen the previous frame
            if (pend.valid) pend.delay += delays[fi];
            continue;
        }
        if (pend.valid) writeFrame(f, *lzw, pend, transIdx, minCodeSize);
        pend.valid = true;
        pend.x = x0; pend.y = y0; pend.w = x1 - x0 + 1; pend.h = y1 - y0 + 1;
        pend.delay = delays[fi];
        pend.transparent = !first;
        pend.px.resize(size_t(pend.w) * pend.h);
        for (int y = 0; y < pend.h; ++y)
            std::memcpy(&pend.px[size_t(y) * pend.w], &frame[size_t(y0 + y) * W + x0], size_t(pend.w));
    }
    if (pend.valid) writeFrame(f, *lzw, pend, transIdx, minCodeSize);
    delete lzw;
    f.put(0x3B);
    return f.close();
}

// ------------------------------------------------------------------ worker thread
bool openCapture(Session& s) {
    s.screenDC = GetDC(nullptr);
    if (!s.screenDC) return false;
    s.memDC = CreateCompatibleDC(s.screenDC);
    if (!s.memDC) return false;
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof(bi.bmiHeader);
    bi.bmiHeader.biWidth = s.sw;
    bi.bmiHeader.biHeight = -s.sh;                       // top-down
    bi.bmiHeader.biPlanes = 1;
    bi.bmiHeader.biBitCount = 32;
    bi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    s.bmp = CreateDIBSection(s.screenDC, &bi, DIB_RGB_COLORS, &bits, nullptr, 0);
    s.bits = static_cast<uint32_t*>(bits);
    if (!s.bmp || !s.bits) return false;
    s.oldBmp = SelectObject(s.memDC, s.bmp);
    return true;
}

void closeCapture(Session& s) {
    if (s.memDC) {
        if (s.oldBmp) SelectObject(s.memDC, s.oldBmp);
        DeleteDC(s.memDC);
    }
    if (s.bmp) DeleteObject(s.bmp);
    if (s.screenDC) ReleaseDC(nullptr, s.screenDC);
    s.memDC = nullptr; s.oldBmp = nullptr; s.bmp = nullptr; s.bits = nullptr; s.screenDC = nullptr;
}

// One screen grab of the window rectangle into s.bits.
bool grabFrame(Session& s) {
    // Follow the window if it moved; the captured size stays what it was at the start.
    if (!IsIconic(s.hwnd)) {
        RECT r;
        if (windowBounds(s.hwnd, r)) { s.sx = r.left; s.sy = r.top; }
    }
    const int vx = GetSystemMetrics(SM_XVIRTUALSCREEN), vy = GetSystemMetrics(SM_YVIRTUALSCREEN);
    const int vw = GetSystemMetrics(SM_CXVIRTUALSCREEN), vh = GetSystemMetrics(SM_CYVIRTUALSCREEN);
    int x = s.sx, y = s.sy;
    if (x + s.sw > vx + vw) x = vx + vw - s.sw;
    if (y + s.sh > vy + vh) y = vy + vh - s.sh;
    if (x < vx) x = vx;
    if (y < vy) y = vy;
    const BOOL ok = BitBlt(s.memDC, 0, 0, s.sw, s.sh, s.screenDC, x, y, SRCCOPY | CAPTUREBLT);
    GdiFlush();
    return ok != FALSE;
}

void workerBody(Session* s) {
    bool ok = false;
    wchar_t path[MAX_PATH * 2] = {};
    try {
        const size_t N = size_t(s->dw) * s->dh;
        Scaler scaler;
        scaler.init(s->sw, s->sh, s->dw, s->dh);
        std::vector<uint32_t> cur(N), prev(N);
        s->hist.init();
        bool havePrev = false;
        if (!openCapture(*s)) s->stopEarly.store(true);

        for (;;) {
            {
                std::unique_lock<std::mutex> lk(s->m);
                s->busy = false;
                while (!s->request && !s->captureDone) s->cv.wait(lk);
                if (s->captureDone) break;
                s->request = false;
                s->busy = true;
            }
            if (s->stopEarly.load()) continue;
            const double t = qpcSeconds(s->t0);
            if (!grabFrame(*s)) continue;
            scaler.run(s->bits, cur.data());
            if (!havePrev || std::memcmp(cur.data(), prev.data(), N * sizeof(uint32_t)) != 0) {
                StoredFrame fr;
                fr.t = t;
                packFrame(cur.data(), havePrev ? prev.data() : nullptr, N, fr.data, s->hist);
                fr.data.shrink_to_fit();
                s->storedBytes += fr.data.capacity();
                s->frames.push_back(std::move(fr));
                cur.swap(prev);
                havePrev = true;
                if (s->storedBytes > kMemoryBudget) s->stopEarly.store(true);
            }
        }
        closeCapture(*s);
        std::vector<uint32_t>().swap(cur);
        std::vector<uint32_t>().swap(prev);
        SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);   // encoding must not disturb the editor

        if (!s->frames.empty() && makeOutputPath(s->started, path, MAX_PATH * 2 - 8)) {
            // Write to a temporary name first so a half-written file never looks like a clip.
            wchar_t tmp[MAX_PATH * 2];
            lstrcpyW(tmp, path);
            lstrcatW(tmp, L".tmp");
            if (encodeGif(*s, tmp) && MoveFileExW(tmp, path, MOVEFILE_REPLACE_EXISTING)) ok = true;
            else DeleteFileW(tmp);
        }
    } catch (...) {
        ok = false;
    }
    // If we got here through a failure while the UI thread is still capturing, ask it to stop and
    // wait until it has let go of the session (it owns it until captureDone is set).
    try {
        s->stopEarly.store(true);
        std::unique_lock<std::mutex> lk(s->m);
        while (!s->captureDone) { s->request = false; s->busy = false; s->cv.wait(lk); }
    } catch (...) {
    }
    closeCapture(*s);
    if (ok) {
        AcquireSRWLockExclusive(&g_pathLock);
        lstrcpynW(g_finishedPath, path, MAX_PATH * 2);
        g_finishedReady = true;
        ReleaseSRWLockExclusive(&g_pathLock);
    }
}

DWORD WINAPI workerThread(LPVOID param) {
    Session* s = static_cast<Session*>(param);
    const HMODULE mod = s->module;
    enterPhysicalPixels();
    workerBody(s);
    delete s;
    g_state.store(ST_IDLE);
    // The worker holds a reference on this module so an unloading host cannot pull the code away
    // mid-encode; drop it and leave in one step.
    if (mod) FreeLibraryAndExitThread(mod, 0);
    return 0;
}

// UI thread: stop capturing and hand everything to the worker.
void finishCapture(Session* s, double now) {
    g_cap = nullptr;
    g_state.store(ST_ENCODING);
    {
        std::lock_guard<std::mutex> lk(s->m);
        s->captureDone = true;
        s->endT = now;
    }
    s->cv.notify_all();                                  // 's' now belongs to the worker
}

} // namespace

// ==================================================================== public interface
void recorderStart(HWND nppWindow, float seconds) {
    int expected = ST_IDLE;
    if (!nppWindow || !IsWindow(nppWindow) || IsIconic(nppWindow)) return;
    if (!g_state.compare_exchange_strong(expected, ST_CAPTURING)) return;

    Session* s = nullptr;
    bool ok = false;
    try {
        s = new Session;
        RECT r;
        const HANDLE oldDpi = enterPhysicalPixels();
        const bool haveRect = windowBounds(nppWindow, r);
        if (oldDpi) setThreadDpiContext(oldDpi);
        if (haveRect && r.right - r.left >= 16 && r.bottom - r.top >= 16) {
            s->hwnd = nppWindow;
            s->sx = r.left; s->sy = r.top;
            s->sw = r.right - r.left; s->sh = r.bottom - r.top;
            double scale = 1.0;
            if (s->sw > kMaxWidth) scale = double(kMaxWidth) / s->sw;
            if (s->sh * scale > kMaxHeight) scale = double(kMaxHeight) / s->sh;
            s->dw = std::max(1, std::min(s->sw, int(s->sw * scale + 0.5)));
            s->dh = std::max(1, std::min(s->sh, int(s->sh * scale + 0.5)));
            if (!(seconds >= kMinSeconds)) seconds = kMinSeconds;   // also catches NaN
            if (seconds > kMaxSeconds) seconds = kMaxSeconds;
            s->duration = seconds;
            GetLocalTime(&s->started);

            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, reinterpret_cast<LPCWSTR>(&workerThread), &s->module);
            QueryPerformanceCounter(&s->t0);
            s->nextCapture = 0;
            const HANDLE th = CreateThread(nullptr, 0, workerThread, s, 0, nullptr);
            if (th) { CloseHandle(th); ok = true; }
            else if (s->module) { FreeLibrary(s->module); s->module = nullptr; }
        }
    } catch (...) {
        ok = false;
    }
    if (!ok) {
        delete s;
        g_state.store(ST_IDLE);
        return;
    }
    g_cap = s;
}

bool recorderActive() {
    return g_state.load() == ST_CAPTURING;
}

void recorderTick(float dt) {
    (void)dt;   // timing uses the performance counter so GIF delays match real time even if dt is clamped
    Session* s = g_cap;
    if (!s || g_state.load() != ST_CAPTURING) return;

    const double now = qpcSeconds(s->t0);
    if (now >= s->duration || s->stopEarly.load() || !IsWindow(s->hwnd)) {
        finishCapture(s, now);
        return;
    }
    if (now < s->nextCapture) return;

    bool issued = false;
    {
        std::lock_guard<std::mutex> lk(s->m);
        if (!s->request && !s->busy) { s->request = true; issued = true; }
    }
    if (!issued) return;                                 // worker still on the previous frame: retry next tick
    s->cv.notify_one();
    s->nextCapture += kFrameInterval;
    if (s->nextCapture <= now) s->nextCapture = now + kFrameInterval * 0.5;   // fell behind: drop, don't burst
}

const wchar_t* recorderTakeFinished() {
    bool got = false;
    AcquireSRWLockExclusive(&g_pathLock);
    if (g_finishedReady) {
        g_finishedReady = false;
        lstrcpynW(g_returnedPath, g_finishedPath, MAX_PATH * 2);
        got = true;
    }
    ReleaseSRWLockExclusive(&g_pathLock);
    return got ? g_returnedPath : nullptr;
}
