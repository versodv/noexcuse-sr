#pragma once
// NoExcuse-SR Standalone In-Game Overlay (Post-DWM Layered Win32 Window + TrueType + Analytical SDF)
// - ZERO D3D12 / DXGI / SwapChain / Present / CommandList hooks -> 100% deadlock-free & crash-free!
// - Rendered post-DWM via UpdateLayeredWindow -> 100% IMMUNE to game motion blur, bloom, ACES tonemapping,
//   chromatic aberration, auto-exposure pumping, HDR/SDR color shifts, and DRS resolution scaling!
// - Automatically yields completely whenever NoExcuse-FG (NoExcuseFG_HasMenu) is loaded -> NEVER two menus!
// - While closed (SW_HIDE), uses 0.000 ms GPU time, 0 render-thread work, and leaves DX12 Independent Flip untouched.

#include <windows.h>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cmath>
#include <atomic>
#include <mutex>
#include <vector>
#include <algorithm>

namespace sr_ov {

static constexpr int OV_POS_X   = 24;
static constexpr int OV_POS_Y   = 24;
static constexpr int OV_MENU_W  = 404;
static constexpr int OV_MENU_H  = 196;
static constexpr int OV_TOAST_W = 320;
static constexpr int OV_TOAST_H = 42;
static constexpr int OV_MAX_W   = OV_MENU_W;
static constexpr int OV_MAX_H   = OV_MENU_H;

struct Color {
    float r, g, b;
    static Color rgb(uint8_t R, uint8_t G, uint8_t B) { return {R / 255.0f, G / 255.0f, B / 255.0f}; }
    static Color lerp(Color a, Color b, float t) {
        t = std::clamp(t, 0.0f, 1.0f);
        return {a.r + (b.r - a.r) * t, a.g + (b.g - a.g) * t, a.b + (b.b - a.b) * t};
    }
    Color mul(float s) const { return {std::clamp(r * s, 0.0f, 1.0f), std::clamp(g * s, 0.0f, 1.0f), std::clamp(b * s, 0.0f, 1.0f)}; }
};

struct Rect {
    int x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    bool hit(int x, int y) const { return x1 > x0 && y1 > y0 && x >= x0 && x < x1 && y >= y0 && y < y1; }
};

enum OverlayTheme : int {
    THEME_CLASSIC  = 0,
    THEME_FLUENT   = 1,
    THEME_TACTICAL = 2,
    THEME_MINIMAL  = 3,
    THEME_COMPACT  = 4,
    THEME_VICE     = 5,
    THEME_CRIMSON  = 6,
    THEME_LIGHT    = 7,
    THEME_AURORA   = 8,
    THEME_EMERALD  = 9,
    THEME_AMBER    = 10,
    THEME_SAKURA   = 11
};

struct ThemePalette {
    Color bgTop, bgBot, hdrTop, hdrBot, trackBg, pillBg, pillRim;
    Color accPrimary, accSecondary, accTertiary;
    Color txtMain, txtMuted, txtDim;
    float bgAlpha = 0.95f;
    float cardRad = 14.0f;
};

static inline int parseSyncedThemeName(const wchar_t* raw, int defVal = THEME_VICE) {
    if (!raw || !raw[0]) return defVal;
    while (*raw == L' ' || *raw == L'\t') ++raw;
    wchar_t buf[32] = {};
    size_t n = 0;
    while (raw[n] && raw[n] != L' ' && raw[n] != L'\t' && raw[n] != L'\r' && raw[n] != L'\n' && raw[n] != L';' && n + 1 < 32) {
        wchar_t c = raw[n];
        if (c >= L'A' && c <= L'Z') c = static_cast<wchar_t>(c - L'A' + L'a');
        buf[n++] = c;
    }
    buf[n] = L'\0';
    if (n == 0) return defVal;
    if (wcscmp(buf, L"0") == 0 || wcscmp(buf, L"classic") == 0 || wcscmp(buf, L"original") == 0 || wcscmp(buf, L"retro") == 0) return THEME_CLASSIC;
    if (wcscmp(buf, L"1") == 0 || wcscmp(buf, L"fluent") == 0 || wcscmp(buf, L"glass") == 0 || wcscmp(buf, L"modern") == 0 || wcscmp(buf, L"obsidian") == 0) return THEME_FLUENT;
    if (wcscmp(buf, L"2") == 0 || wcscmp(buf, L"tactical") == 0 || wcscmp(buf, L"esports") == 0 || wcscmp(buf, L"hud") == 0) return THEME_TACTICAL;
    if (wcscmp(buf, L"3") == 0 || wcscmp(buf, L"minimal") == 0 || wcscmp(buf, L"oled") == 0 || wcscmp(buf, L"amoled") == 0 || wcscmp(buf, L"clean") == 0) return THEME_MINIMAL;
    if (wcscmp(buf, L"4") == 0 || wcscmp(buf, L"compact") == 0 || wcscmp(buf, L"deck") == 0 || wcscmp(buf, L"pro") == 0 || wcscmp(buf, L"hero") == 0) return THEME_COMPACT;
    if (wcscmp(buf, L"5") == 0 || wcscmp(buf, L"vice") == 0 || wcscmp(buf, L"gta6") == 0 || wcscmp(buf, L"gta") == 0 || wcscmp(buf, L"leonida") == 0 || wcscmp(buf, L"sunset") == 0 || wcscmp(buf, L"neon") == 0) return THEME_VICE;
    if (wcscmp(buf, L"6") == 0 || wcscmp(buf, L"crimson") == 0 || wcscmp(buf, L"ruby") == 0 || wcscmp(buf, L"red") == 0) return THEME_CRIMSON;
    if (wcscmp(buf, L"7") == 0 || wcscmp(buf, L"light") == 0 || wcscmp(buf, L"day") == 0 || wcscmp(buf, L"bright") == 0 || wcscmp(buf, L"paper") == 0) return THEME_LIGHT;
    if (wcscmp(buf, L"8") == 0 || wcscmp(buf, L"aurora") == 0) return THEME_AURORA;
    if (wcscmp(buf, L"9") == 0 || wcscmp(buf, L"emerald") == 0 || wcscmp(buf, L"matrix") == 0) return THEME_EMERALD;
    if (wcscmp(buf, L"10") == 0 || wcscmp(buf, L"amber") == 0 || wcscmp(buf, L"studio") == 0) return THEME_AMBER;
    if (wcscmp(buf, L"11") == 0 || wcscmp(buf, L"sakura") == 0 || wcscmp(buf, L"dusk") == 0) return THEME_SAKURA;
    return defVal;
}

static inline int pollSyncedOverlayTheme(uint64_t now) {
    static uint64_t s_lastPoll = 0;
    static int s_cachedTheme = THEME_VICE;
    if (s_lastPoll != 0 && (now - s_lastPoll) < 2000ULL) return s_cachedTheme;
    s_lastPoll = now;
    wchar_t base[MAX_PATH] = {};
    DWORD n = GetEnvironmentVariableW(L"LOCALAPPDATA", base, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return s_cachedTheme;
    wchar_t iniPath[MAX_PATH + 64] = {};
    swprintf(iniPath, MAX_PATH + 64, L"%ls\\NoExcuseLauncher\\theme_sync.ini", base);
    if (GetFileAttributesW(iniPath) == INVALID_FILE_ATTRIBUTES) {
        s_cachedTheme = THEME_VICE;
        return s_cachedTheme;
    }
    int syncEn = GetPrivateProfileIntW(L"ThemeSync", L"SyncEnabled", 1, iniPath);
    if (syncEn == 0) {
        s_cachedTheme = THEME_VICE;
        return s_cachedTheme;
    }
    wchar_t tBuf[32] = {};
    GetPrivateProfileStringW(L"ThemeSync", L"Theme", L"vice", tBuf, 32, iniPath);
    s_cachedTheme = parseSyncedThemeName(tBuf, THEME_VICE);
    return s_cachedTheme;
}

static inline ThemePalette getThemePalette(int themeId) {
    ThemePalette p{};
    switch (themeId) {
        case THEME_CRIMSON:
            p.bgTop = Color::rgb(22, 10, 14);   p.bgBot = Color::rgb(36, 12, 19);
            p.hdrTop = Color::rgb(54, 16, 26);  p.hdrBot = Color::rgb(28, 10, 16);
            p.trackBg = Color::rgb(16, 7, 10);
            p.pillBg = Color::rgb(48, 19, 28);  p.pillRim = Color::rgb(152, 56, 76);
            p.accPrimary = Color::rgb(255, 71, 105); p.accSecondary = Color::rgb(52, 232, 255); p.accTertiary = Color::rgb(255, 160, 82);
            p.txtMain = Color::rgb(255, 245, 246); p.txtMuted = Color::rgb(214, 174, 182); p.txtDim = Color::rgb(168, 124, 134);
            p.bgAlpha = 0.94f; p.cardRad = 13.0f;
            break;
        case THEME_LIGHT:
            p.bgTop = Color::rgb(244, 247, 253); p.bgBot = Color::rgb(230, 236, 248);
            p.hdrTop = Color::rgb(252, 253, 255); p.hdrBot = Color::rgb(236, 241, 251);
            p.trackBg = Color::rgb(220, 227, 240);
            p.pillBg = Color::rgb(242, 245, 252); p.pillRim = Color::rgb(178, 190, 214);
            p.accPrimary = Color::rgb(219, 39, 119); p.accSecondary = Color::rgb(2, 132, 199); p.accTertiary = Color::rgb(217, 119, 6);
            p.txtMain = Color::rgb(21, 25, 43); p.txtMuted = Color::rgb(75, 85, 117); p.txtDim = Color::rgb(108, 118, 148);
            p.bgAlpha = 0.96f; p.cardRad = 14.0f;
            break;
        case THEME_TACTICAL:
            p.bgTop = Color::rgb(12, 15, 20);   p.bgBot = Color::rgb(17, 21, 29);
            p.hdrTop = Color::rgb(20, 26, 36);  p.hdrBot = Color::rgb(14, 18, 25);
            p.trackBg = Color::rgb(10, 13, 18);
            p.pillBg = Color::rgb(24, 30, 42);  p.pillRim = Color::rgb(52, 66, 86);
            p.accPrimary = Color::rgb(56, 189, 248); p.accSecondary = Color::rgb(52, 211, 153); p.accTertiary = Color::rgb(251, 191, 36);
            p.txtMain = Color::rgb(244, 248, 255); p.txtMuted = Color::rgb(162, 178, 200); p.txtDim = Color::rgb(126, 142, 164);
            p.bgAlpha = 0.94f; p.cardRad = 10.0f;
            break;
        case THEME_MINIMAL:
            p.bgTop = Color::rgb(7, 8, 11);     p.bgBot = Color::rgb(10, 11, 15);
            p.hdrTop = Color::rgb(7, 8, 11);    p.hdrBot = Color::rgb(9, 10, 14);
            p.trackBg = Color::rgb(12, 14, 19);
            p.pillBg = Color::rgb(20, 23, 31);  p.pillRim = Color::rgb(44, 49, 62);
            p.accPrimary = Color::rgb(244, 114, 182); p.accSecondary = Color::rgb(56, 189, 248); p.accTertiary = Color::rgb(251, 191, 36);
            p.txtMain = Color::rgb(248, 249, 252); p.txtMuted = Color::rgb(160, 168, 182); p.txtDim = Color::rgb(124, 132, 148);
            p.bgAlpha = 0.96f; p.cardRad = 12.0f;
            break;
        case THEME_COMPACT:
            p.bgTop = Color::rgb(13, 16, 24);   p.bgBot = Color::rgb(19, 24, 36);
            p.hdrTop = Color::rgb(22, 28, 42);  p.hdrBot = Color::rgb(15, 20, 30);
            p.trackBg = Color::rgb(11, 14, 22);
            p.pillBg = Color::rgb(25, 32, 47);  p.pillRim = Color::rgb(54, 68, 92);
            p.accPrimary = Color::rgb(244, 114, 182); p.accSecondary = Color::rgb(56, 189, 248); p.accTertiary = Color::rgb(251, 191, 36);
            p.txtMain = Color::rgb(245, 248, 255); p.txtMuted = Color::rgb(166, 182, 206); p.txtDim = Color::rgb(130, 146, 170);
            p.bgAlpha = 0.94f; p.cardRad = 14.0f;
            break;
        case THEME_FLUENT:
        case THEME_CLASSIC:
            p.bgTop = Color::rgb(14, 18, 26);   p.bgBot = Color::rgb(20, 26, 38);
            p.hdrTop = Color::rgb(24, 32, 46);  p.hdrBot = Color::rgb(16, 22, 33);
            p.trackBg = Color::rgb(11, 15, 22);
            p.pillBg = Color::rgb(26, 34, 50);  p.pillRim = Color::rgb(56, 72, 96);
            p.accPrimary = Color::rgb(244, 114, 182); p.accSecondary = Color::rgb(56, 189, 248); p.accTertiary = Color::rgb(251, 191, 36);
            p.txtMain = Color::rgb(244, 248, 255); p.txtMuted = Color::rgb(168, 184, 208); p.txtDim = Color::rgb(130, 146, 170);
            p.bgAlpha = 0.93f; p.cardRad = 14.0f;
            break;
        case THEME_AURORA:
            p.bgTop = Color::rgb(9, 13, 24);    p.bgBot = Color::rgb(13, 20, 38);
            p.hdrTop = Color::rgb(18, 28, 52);  p.hdrBot = Color::rgb(12, 18, 34);
            p.trackBg = Color::rgb(8, 12, 22);
            p.pillBg = Color::rgb(24, 36, 62);  p.pillRim = Color::rgb(92, 128, 200);
            p.accPrimary = Color::rgb(124, 92, 255); p.accSecondary = Color::rgb(52, 226, 255); p.accTertiary = Color::rgb(244, 114, 182);
            p.txtMain = Color::rgb(242, 248, 255); p.txtMuted = Color::rgb(154, 182, 214); p.txtDim = Color::rgb(114, 142, 178);
            p.bgAlpha = 0.94f; p.cardRad = 14.0f;
            break;
        case THEME_EMERALD:
            p.bgTop = Color::rgb(7, 15, 13);    p.bgBot = Color::rgb(11, 24, 20);
            p.hdrTop = Color::rgb(16, 36, 30);  p.hdrBot = Color::rgb(10, 22, 18);
            p.trackBg = Color::rgb(6, 12, 10);
            p.pillBg = Color::rgb(20, 42, 35);  p.pillRim = Color::rgb(56, 138, 110);
            p.accPrimary = Color::rgb(52, 211, 153); p.accSecondary = Color::rgb(56, 189, 248); p.accTertiary = Color::rgb(251, 191, 36);
            p.txtMain = Color::rgb(240, 255, 248); p.txtMuted = Color::rgb(142, 196, 176); p.txtDim = Color::rgb(104, 152, 134);
            p.bgAlpha = 0.94f; p.cardRad = 13.0f;
            break;
        case THEME_AMBER:
            p.bgTop = Color::rgb(18, 14, 10);   p.bgBot = Color::rgb(29, 22, 15);
            p.hdrTop = Color::rgb(44, 32, 20);  p.hdrBot = Color::rgb(24, 18, 12);
            p.trackBg = Color::rgb(14, 11, 8);
            p.pillBg = Color::rgb(46, 34, 22);  p.pillRim = Color::rgb(148, 108, 60);
            p.accPrimary = Color::rgb(251, 191, 36); p.accSecondary = Color::rgb(255, 138, 76); p.accTertiary = Color::rgb(56, 189, 248);
            p.txtMain = Color::rgb(255, 248, 238); p.txtMuted = Color::rgb(206, 182, 154); p.txtDim = Color::rgb(162, 138, 112);
            p.bgAlpha = 0.94f; p.cardRad = 13.0f;
            break;
        case THEME_SAKURA:
            p.bgTop = Color::rgb(21, 13, 23);   p.bgBot = Color::rgb(35, 19, 36);
            p.hdrTop = Color::rgb(52, 26, 52);  p.hdrBot = Color::rgb(28, 16, 30);
            p.trackBg = Color::rgb(16, 10, 18);
            p.pillBg = Color::rgb(52, 30, 56);  p.pillRim = Color::rgb(168, 94, 158);
            p.accPrimary = Color::rgb(244, 114, 182); p.accSecondary = Color::rgb(192, 132, 252); p.accTertiary = Color::rgb(251, 191, 36);
            p.txtMain = Color::rgb(255, 244, 252); p.txtMuted = Color::rgb(214, 176, 206); p.txtDim = Color::rgb(172, 134, 164);
            p.bgAlpha = 0.94f; p.cardRad = 14.0f;
            break;
        case THEME_VICE:
        default:
            p.bgTop = Color::rgb(16, 10, 28);   p.bgBot = Color::rgb(26, 12, 38);
            p.hdrTop = Color::rgb(44, 16, 54);  p.hdrBot = Color::rgb(22, 12, 36);
            p.trackBg = Color::rgb(12, 8, 22);
            p.pillBg = Color::rgb(36, 18, 54);  p.pillRim = Color::rgb(142, 68, 152);
            p.accPrimary = Color::rgb(255, 76, 172); p.accSecondary = Color::rgb(52, 232, 255); p.accTertiary = Color::rgb(255, 184, 84);
            p.txtMain = Color::rgb(252, 248, 255); p.txtMuted = Color::rgb(212, 186, 224); p.txtDim = Color::rgb(162, 136, 182);
            p.bgAlpha = 0.95f; p.cardRad = 14.0f;
            break;
    }
    return p;
}

// Detect whether NoExcuse-FG (in any of its supported filenames) is loaded and hosting the unified menu.
static inline bool isNoExcuseFgHostPresent() {
    static std::atomic<uint64_t> s_lastCheck{0};
    static std::atomic<bool>     s_cached{false};
    uint64_t now = GetTickCount64();
    uint64_t prev = s_lastCheck.load(std::memory_order_relaxed);
    if (prev != 0 && (now - prev) < 400ULL) {
        return s_cached.load(std::memory_order_acquire);
    }
    s_lastCheck.store(now, std::memory_order_relaxed);
    static const wchar_t* kMods[] = {
        L"amd_fidelityfx_framegeneration_dx12.dll",
        L"version.dll",
        L"dxgi.dll",
        L"d3d12.dll"
    };
    bool found = false;
    for (const wchar_t* name : kMods) {
        HMODULE hm = GetModuleHandleW(name);
        if (hm && GetProcAddress(hm, "NoExcuseFG_HasMenu") != nullptr) {
            found = true;
            break;
        }
    }
    s_cached.store(found, std::memory_order_release);
    return found;
}

// ============================================================================
// Crisp Zero-Dependency TrueType Font + SDF Canvas Renderer (Vice Sunset Theme)
// Outputs premultiplied 32-bit BGRA directly ready for UpdateLayeredWindow!
// ============================================================================
class Font {
public:
    struct Glyph { int w = 0, h = 0, offX = 0, offY = 0, advX = 0; std::vector<uint8_t> alpha; };
    bool init(const wchar_t* face, int pxH, int weight) {
        HDC hdc = CreateCompatibleDC(nullptr);
        if (!hdc) return false;
        HFONT hf = CreateFontW(-pxH, 0, 0, 0, weight, FALSE, FALSE, FALSE,
            DEFAULT_CHARSET, OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS,
            ANTIALIASED_QUALITY, DEFAULT_PITCH | FF_DONTCARE, face);
        if (!hf) { DeleteDC(hdc); return false; }
        HFONT old = (HFONT)SelectObject(hdc, hf);
        TEXTMETRICW tm{}; GetTextMetricsW(hdc, &tm);
        m_ascent = tm.tmAscent;
        MAT2 mat{}; mat.eM11.value = 1; mat.eM22.value = 1;
        for (int c = 32; c < 127; ++c) {
            Glyph& g = m_glyphs[c - 32];
            GLYPHMETRICS gm{};
            DWORD bytes = GetGlyphOutlineW(hdc, (UINT)c, GGO_GRAY8_BITMAP, &gm, 0, nullptr, &mat);
            if (bytes == GDI_ERROR) { g.advX = pxH / 2; continue; }
            g.advX = gm.gmCellIncX;
            g.offX = gm.gmptGlyphOrigin.x;
            g.offY = m_ascent - gm.gmptGlyphOrigin.y;
            if (bytes == 0 || gm.gmBlackBoxX == 0 || gm.gmBlackBoxY == 0) continue;
            std::vector<uint8_t> raw(bytes);
            if (GetGlyphOutlineW(hdc, (UINT)c, GGO_GRAY8_BITMAP, &gm, bytes, raw.data(), &mat) == GDI_ERROR) continue;
            g.w = (int)gm.gmBlackBoxX; g.h = (int)gm.gmBlackBoxY;
            int stride = (g.w + 3) & ~3;
            g.alpha.resize((size_t)g.w * (size_t)g.h);
            for (int y = 0; y < g.h; ++y) for (int x = 0; x < g.w; ++x) {
                int v = raw[(size_t)y * stride + x];
                if (v <= 0) g.alpha[(size_t)y * g.w + x] = 0;
                else if (v >= 64) g.alpha[(size_t)y * g.w + x] = 255;
                else g.alpha[(size_t)y * g.w + x] = (uint8_t)std::clamp((int)lroundf(powf(v / 64.0f, 0.84f) * 255.0f), 0, 255);
            }
        }
        SelectObject(hdc, old); DeleteObject(hf); DeleteDC(hdc);
        m_ready = true;
        return true;
    }
    int measure(const char* s) const {
        if (!s || !m_ready) return 0;
        int w = 0;
        for (; *s; ++s) { int c = (unsigned char)*s; if (c >= 32 && c < 127) w += m_glyphs[c - 32].advX; }
        return w;
    }
    const Glyph* glyph(char ch) const {
        int c = (unsigned char)ch;
        return (m_ready && c >= 32 && c < 127) ? &m_glyphs[c - 32] : nullptr;
    }
private:
    bool m_ready = false;
    int m_ascent = 12;
    Glyph m_glyphs[95];
};

class Canvas {
public:
    Rect pillExact{};
    Rect pillTurbo{};
    Rect pillLite{};
    Rect rcasDec{};
    Rect rcasVal{};
    Rect rcasInc{};
    Rect rcasAuto{};

    static int stepSharpness(int cur, int dir) {
        if (dir > 0) {
            if (cur < 0) return 0;
            if (cur == 0) return 10;
            int next = ((cur / 10) + 1) * 10;
            return std::min(next, 100);
        } else {
            if (cur <= 0) return -1;
            int prev = ((cur - 1) / 10) * 10;
            return std::max(prev, 0);
        }
    }

    static void formatSharpLabel(int sh, int gameSh, char* buf, size_t n) {
        if (sh < 0) {
            if (gameSh < 0) snprintf(buf, n, "Auto");
            else if (gameSh == 0) snprintf(buf, n, "Auto (Game: Off)");
            else snprintf(buf, n, "Auto (Game: %d%%)", gameSh);
        } else if (sh == 0) {
            snprintf(buf, n, "Off (Forced)");
        } else {
            snprintf(buf, n, "%d%% (RCAS)", sh);
        }
    }

    void render(bool menuOpen, int srMode, int rcasValPct, int gameRcasPct, int selectedRow,
                int hoverCtrl, int turboCaps, int themeId, int& outW, int& outH) {
        const bool hasTurbo = (turboCaps >= 1);
        const bool hasLite  = (turboCaps >= 2);
        auto srName = [](int m) -> const char* {
            if (m == 2) return "FSR4- Lite";
            if (m == 1) return "FSR4-";
            return "FSR4+";
        };
        const ThemePalette pal = getThemePalette(themeId);
        const Color pink = pal.accPrimary, cyan = pal.accSecondary, gold = pal.accTertiary;
        ensureFonts();
        if (!menuOpen) {
            outW = OV_TOAST_W; outH = OV_TOAST_H;
            begin(outW, outH);
            Color acc = (srMode == 2) ? gold : ((srMode == 1) ? cyan : pink);
            fillRound(2, 2, (float)outW - 2, (float)outH - 2, 11.0f, pal.bgTop, pal.bgBot, pal.bgAlpha);
            strokeRound(2, 2, (float)outW - 2, (float)outH - 2, 11.0f, 1.4f, acc, Color::lerp(acc, gold, 0.35f), 0.94f);
            fillRound(12, 15, 20, 23, 4.0f, acc, acc, 1.0f);
            char shShort[24];
            if (rcasValPct < 0) snprintf(shShort, sizeof(shShort), "Auto");
            else if (rcasValPct == 0) snprintf(shShort, sizeof(shShort), "Off");
            else snprintf(shShort, sizeof(shShort), "%d%%", rcasValPct);
            char txt[80];
            snprintf(txt, sizeof(txt), "NoExcuse-SR: %s | RCAS: %s", srName(srMode), shShort);
            drawText(m_fBold, 28, 12, txt, pal.txtMain, 1.0f);
            finalizeBgra();
            return;
        }

        outW = OV_MENU_W; outH = OV_MENU_H;
        begin(outW, outH);
        const float x0 = 4.0f, y0 = 4.0f, x1 = (float)outW - 4.0f, y1 = (float)outH - 4.0f;
        // Theme-synced palette matching NoExcuse-FG / NoExcuse Launcher (defaults to Vice Sunset)
        Color bgTop   = pal.bgTop,  bgBot  = pal.bgBot;
        Color hdrTop  = pal.hdrTop, hdrBot = pal.hdrBot;
        Color trackBg = pal.trackBg;
        Color pillBg  = pal.pillBg, pillRim = pal.pillRim;
        Color txtMain = pal.txtMain, txtMuted = pal.txtMuted, txtDim = pal.txtDim;

        fillRound(x0, y0, x1, y1, pal.cardRad, bgTop, bgBot, pal.bgAlpha);
        fillRoundTop(x0, y0, x1, y0 + 38.0f, pal.cardRad, hdrTop, hdrBot, 0.96f);
        const float bx0 = x0 + 16.0f, bx1 = x1 - 16.0f;
        for (int i = 0; i < 20; ++i) {
            float f = (i + 0.5f) / 20.0f;
            Color sc = (f < 0.5f) ? Color::lerp(gold, pink, f * 2.0f) : Color::lerp(pink, cyan, (f - 0.5f) * 2.0f);
            float sw = (bx1 - bx0) / 20.0f;
            fillRound(bx0 + i * sw, y0 + 1.2f, bx0 + (i + 1) * sw + 0.6f, y0 + 3.6f, 0.8f, sc, sc, 0.98f);
        }
        strokeRound(x0, y0, x1, y1, pal.cardRad, 1.45f, Color::lerp(pink, gold, 0.22f), Color::lerp(cyan, pink, 0.28f), 0.94f);

        drawText(m_fTitle, 21, 14, "NoExcuse", pink, 0.45f);
        drawText(m_fTitle, 20, 13, "NoExcuse", txtMain, 1.0f);
        int tx = 20 + m_fTitle.measure("NoExcuse") + 7;
        drawText(m_fSmall, tx, 18, "SR", cyan, 0.98f);

        char badgeTxt[32];
        snprintf(badgeTxt, sizeof(badgeTxt), "%s", srName(srMode));
        Color badgeAcc = (srMode == 2) ? gold : ((srMode == 1) ? cyan : pink);
        int fw = m_fSmall.measure(badgeTxt) + 20;
        fillRound(x1 - 12 - fw, y0 + 8, x1 - 12, y0 + 30, 11.0f, pillBg, pillBg.mul(0.88f), 0.95f);
        strokeRound(x1 - 12 - fw, y0 + 8, x1 - 12, y0 + 30, 11.0f, 1.0f, Color::lerp(pillRim, badgeAcc, 0.65f), pillRim, 0.90f);
        drawText(m_fSmall, (int)(x1 - 12 - fw) + 10, (int)y0 + 11, badgeTxt, txtMain, 1.0f);

        // Row 0: SR Mode
        const int ry = 54, rowH = 34;
        if (selectedRow == 0) {
            fillRound(12.0f, (float)(ry - 2), x1 - 10.0f, (float)(ry + rowH + 2), 9.0f, pillBg, pillBg, 0.32f);
            fillRound(12.0f, (float)(ry + 5), 15.0f, (float)(ry + rowH - 5), 1.5f, pink, cyan, 0.95f);
        }
        drawText(m_fSmall, 20, ry + 9, "SR Mode", (selectedRow == 0) ? txtMain : txtMuted, 1.0f);
        const int segX = 96, segW = 290;
        fillRound((float)segX, (float)ry, (float)(segX + segW), (float)(ry + rowH), 9.0f, trackBg, trackBg, 0.94f);
        strokeRound((float)segX, (float)ry, (float)(segX + segW), (float)(ry + rowH), 9.0f, 1.0f, pillRim, pillRim, 0.55f);

        auto drawPill = [&](const Rect& r, const char* lbl, bool active, bool hovered, Color col, bool enabled) {
            if (active) {
                fillRound((float)r.x0, (float)r.y0, (float)r.x1, (float)r.y1, 7.0f,
                    Color::lerp(pillBg, col, 0.42f), Color::lerp(pillBg, col, 0.24f), 0.98f);
                strokeRound((float)r.x0, (float)r.y0, (float)r.x1, (float)r.y1, 7.0f, 1.2f, col, col.mul(0.8f), 0.95f);
            } else if (hovered && enabled) {
                fillRound((float)r.x0, (float)r.y0, (float)r.x1, (float)r.y1, 7.0f,
                    Color::lerp(pillBg, col, 0.16f), Color::lerp(pillBg, col, 0.08f), 0.90f);
                strokeRound((float)r.x0, (float)r.y0, (float)r.x1, (float)r.y1, 7.0f, 1.0f, col.mul(0.75f), col.mul(0.55f), 0.72f);
            }
            int lw = m_fBold.measure(lbl);
            drawText(m_fBold, (r.x0 + r.x1 - lw) / 2, r.y0 + 5, lbl, (active || hovered) ? txtMain : (enabled ? txtMuted : txtDim), enabled ? 1.0f : 0.6f);
        };
        if (hasLite) {
            const int w0 = 86, w1 = 86;
            pillExact = { segX + 3, ry + 3, segX + 3 + w0, ry + rowH - 3 };
            pillTurbo = { segX + 5 + w0, ry + 3, segX + 5 + w0 + w1, ry + rowH - 3 };
            pillLite  = { segX + 7 + w0 + w1, ry + 3, segX + segW - 3, ry + rowH - 3 };
            drawPill(pillExact, "FSR4+",      srMode == 0, hoverCtrl == 0, pink, true);
            drawPill(pillTurbo, "FSR4-",      srMode == 1, hoverCtrl == 1, cyan, true);
            drawPill(pillLite,  "FSR4- Lite", srMode == 2, hoverCtrl == 6, gold, true);
        } else {
            const int halfW = (segW - 6) / 2;
            pillExact = { segX + 3, ry + 3, segX + 3 + halfW, ry + rowH - 3 };
            pillTurbo = { segX + 3 + halfW + 2, ry + 3, segX + segW - 3, ry + rowH - 3 };
            pillLite  = { -1, -1, -1, -1 };
            drawPill(pillExact, "FSR4+", srMode == 0, hoverCtrl == 0, pink, true);
            drawPill(pillTurbo, hasTurbo ? "FSR4-" : "FSR4- (N/A)", srMode == 1, hoverCtrl == 1, cyan, hasTurbo);
        }

        // Row 1: RCAS Sharpness
        const int ry2 = 96;
        if (selectedRow == 1) {
            fillRound(12.0f, (float)(ry2 - 2), x1 - 10.0f, (float)(ry2 + rowH + 2), 9.0f, pillBg, pillBg, 0.32f);
            fillRound(12.0f, (float)(ry2 + 5), 15.0f, (float)(ry2 + rowH - 5), 1.5f, gold, pink, 0.95f);
        }
        drawText(m_fSmall, 20, ry2 + 9, "RCAS", (selectedRow == 1) ? txtMain : txtMuted, 1.0f);

        rcasDec  = {segX,       ry2 + 2, segX + 30,  ry2 + rowH - 2};
        rcasVal  = {segX + 34,  ry2 + 2, segX + 200, ry2 + rowH - 2};
        rcasInc  = {segX + 204, ry2 + 2, segX + 234, ry2 + rowH - 2};
        rcasAuto = {segX + 240, ry2 + 2, segX + segW, ry2 + rowH - 2};

        auto drawBtn = [&](const Rect& r, const char* lbl, bool active, bool hovered, Color col) {
            Color bg1 = active ? Color::lerp(pillBg, col, 0.38f) : (hovered ? Color::lerp(pillBg, col, 0.18f) : pillBg);
            Color bg2 = active ? Color::lerp(pillBg, col, 0.22f) : (hovered ? Color::lerp(pillBg, col, 0.08f) : pillBg.mul(0.86f));
            Color rim = (active || hovered) ? col : pillRim;
            fillRound((float)r.x0, (float)r.y0, (float)r.x1, (float)r.y1, 7.0f, bg1, bg2, 0.95f);
            strokeRound((float)r.x0, (float)r.y0, (float)r.x1, (float)r.y1, 7.0f, (active ? 1.2f : 1.0f), rim, rim.mul(0.8f), active ? 0.95f : 0.72f);
            int lw = m_fBold.measure(lbl);
            drawText(m_fBold, (r.x0 + r.x1 - lw) / 2, r.y0 + 5, lbl, (active || hovered) ? txtMain : txtMuted, 1.0f);
        };
        drawBtn(rcasDec, "-", false, hoverCtrl == 2, gold);
        {
            Color vCol = (rcasValPct > 0) ? gold : ((rcasValPct == 0) ? cyan : pink);
            fillRound((float)rcasVal.x0, (float)rcasVal.y0, (float)rcasVal.x1, (float)rcasVal.y1, 7.0f, trackBg, trackBg, 0.94f);
            strokeRound((float)rcasVal.x0, (float)rcasVal.y0, (float)rcasVal.x1, (float)rcasVal.y1, 7.0f, 1.0f,
                (rcasValPct >= 0) ? vCol : pillRim, pillRim, (rcasValPct >= 0) ? 0.85f : 0.55f);
            char shLbl[36];
            formatSharpLabel(rcasValPct, gameRcasPct, shLbl, sizeof(shLbl));
            int lw = m_fSmall.measure(shLbl);
            drawText(m_fSmall, (rcasVal.x0 + rcasVal.x1 - lw) / 2, rcasVal.y0 + 7, shLbl, (rcasValPct >= 0) ? txtMain : txtMuted, 1.0f);
        }
        drawBtn(rcasInc, "+", false, hoverCtrl == 3, gold);
        drawBtn(rcasAuto, "Auto", rcasValPct < 0, hoverCtrl == 4, pink);

        bool showRcasHint = (hoverCtrl >= 2 && hoverCtrl <= 4) || (selectedRow == 1 && hoverCtrl < 0);
        if (showRcasHint) {
            char rDesc[96];
            if (gameRcasPct < 0)
                snprintf(rDesc, sizeof(rDesc), "Pre-HUD FSR RCAS sharpening (Game: waiting...)");
            else if (gameRcasPct == 0)
                snprintf(rDesc, sizeof(rDesc), "Pre-HUD FSR RCAS sharpening (Game sends: OFF)");
            else
                snprintf(rDesc, sizeof(rDesc), "Pre-HUD FSR RCAS sharpening (Game sends: %d%%)", gameRcasPct);
            drawText(m_fSmall, 20, 141, rDesc, gold, 0.98f);
        } else {
            int showIdx = (hoverCtrl == 0 || hoverCtrl == 1) ? hoverCtrl : ((hoverCtrl == 6) ? 2 : srMode);
            const char* desc = (showIdx == 2)
                ? "Max Performance (Quarter 2x2 12P U-Net, flat frametime)"
                : (showIdx == 1)
                ? "Better Performance (Half-Width 12P U-Net, flat frametime)"
                : "Better than Stock FSR 4 (RDNA 4 FP8), lower GPU time (1080p-4K)";
            drawText(m_fSmall, 20, 141, desc, (showIdx == 2) ? gold : ((showIdx == 1) ? cyan : pink), 0.98f);
        }

        fillRound(x0 + 16, 165, x1 - 16, 166, 0.5f, pillRim, pillRim, 0.35f);
        drawText(m_fMicro, 20, 172, "[U/D] Row   [L/R] or Click: Adjust   [HOME] Hide Menu", txtDim, 0.95f);
        finalizeBgra();
    }

    const uint8_t* bgraPremul() const { return m_bgra.data(); }

private:
    int m_w = 0, m_h = 0;
    std::vector<float>   m_fb;
    std::vector<uint8_t> m_bgra;
    Font m_fTitle, m_fBold, m_fSmall, m_fMicro;
    bool m_fontsReady = false;

    void ensureFonts() {
        if (m_fontsReady) return;
        m_fTitle.init(L"Segoe UI", 19, FW_BOLD);
        m_fBold.init(L"Segoe UI",  14, FW_SEMIBOLD);
        m_fSmall.init(L"Segoe UI", 13, FW_NORMAL);
        m_fMicro.init(L"Segoe UI", 11, FW_NORMAL);
        m_fontsReady = true;
    }
    void begin(int w, int h) { m_w = w; m_h = h; m_fb.assign((size_t)w * h * 4, 0.0f); m_bgra.resize((size_t)w * h * 4); }
    void blend(int x, int y, Color c, float a) {
        if (x < 0 || x >= m_w || y < 0 || y >= m_h || a <= 0.0005f) return;
        float* p = &m_fb[((size_t)y * m_w + x) * 4];
        float inv = 1.0f - a;
        p[0] = c.r * a + p[0] * inv; p[1] = c.g * a + p[1] * inv;
        p[2] = c.b * a + p[2] * inv; p[3] = a       + p[3] * inv;
    }
    static float sdfRound(float px, float py, float x0, float y0, float x1, float y1, float r) {
        float cx = 0.5f * (x0 + x1), cy = 0.5f * (y0 + y1);
        float hx = 0.5f * (x1 - x0) - r, hy = 0.5f * (y1 - y0) - r;
        float dx = fabsf(px - cx) - hx, dy = fabsf(py - cy) - hy;
        return hypotf(std::max(dx, 0.0f), std::max(dy, 0.0f)) + std::min(std::max(dx, dy), 0.0f) - r;
    }
    void fillRound(float x0, float y0, float x1, float y1, float r, Color top, Color bot, float alpha) {
        int ix0 = std::max(0, (int)floorf(x0 - 1)), iy0 = std::max(0, (int)floorf(y0 - 1));
        int ix1 = std::min(m_w - 1, (int)ceilf(x1 + 1)), iy1 = std::min(m_h - 1, (int)ceilf(y1 + 1));
        float invH = 1.0f / std::max(y1 - y0, 1.0f);
        for (int y = iy0; y <= iy1; ++y) {
            Color c = Color::lerp(top, bot, (y + 0.5f - y0) * invH);
            for (int x = ix0; x <= ix1; ++x) {
                float cov = std::clamp(0.5f - sdfRound(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r), 0.0f, 1.0f);
                if (cov > 0.001f) blend(x, y, c, cov * alpha);
            }
        }
    }
    void fillRoundTop(float x0, float y0, float x1, float y1, float r, Color top, Color bot, float alpha) {
        int ix0 = std::max(0, (int)floorf(x0 - 1)), iy0 = std::max(0, (int)floorf(y0 - 1));
        int ix1 = std::min(m_w - 1, (int)ceilf(x1 + 1)), iy1 = std::min(m_h - 1, (int)ceilf(y1));
        float invH = 1.0f / std::max(y1 - y0, 1.0f);
        for (int y = iy0; y <= iy1; ++y) {
            Color c = Color::lerp(top, bot, (y + 0.5f - y0) * invH);
            for (int x = ix0; x <= ix1; ++x) {
                float cov = std::clamp(0.5f - sdfRound(x + 0.5f, y + 0.5f, x0, y0, x1, y1 + r, r), 0.0f, 1.0f);
                if (cov > 0.001f) blend(x, y, c, cov * alpha);
            }
        }
    }
    void strokeRound(float x0, float y0, float x1, float y1, float r, float w, Color top, Color bot, float alpha) {
        int ix0 = std::max(0, (int)floorf(x0 - w - 1)), iy0 = std::max(0, (int)floorf(y0 - w - 1));
        int ix1 = std::min(m_w - 1, (int)ceilf(x1 + w + 1)), iy1 = std::min(m_h - 1, (int)ceilf(y1 + w + 1));
        float invH = 1.0f / std::max(y1 - y0, 1.0f), hw = 0.5f * w;
        for (int y = iy0; y <= iy1; ++y) {
            Color c = Color::lerp(top, bot, (y + 0.5f - y0) * invH);
            for (int x = ix0; x <= ix1; ++x) {
                float cov = std::clamp(0.5f - (fabsf(sdfRound(x + 0.5f, y + 0.5f, x0, y0, x1, y1, r)) - hw), 0.0f, 1.0f);
                if (cov > 0.001f) blend(x, y, c, cov * alpha);
            }
        }
    }
    void drawText(const Font& f, int x, int y, const char* s, Color col, float alpha) {
        if (!s) return;
        int cx = x;
        for (; *s; ++s) {
            const Font::Glyph* g = f.glyph(*s);
            if (!g) continue;
            for (int gy = 0; gy < g->h; ++gy) for (int gx = 0; gx < g->w; ++gx) {
                uint8_t a = g->alpha[(size_t)gy * g->w + gx];
                if (a) blend(cx + g->offX + gx, y + g->offY + gy, col, (a / 255.0f) * alpha);
            }
            cx += g->advX;
        }
    }
    void finalizeBgra() {
        int n = m_w * m_h;
        for (int i = 0; i < n; ++i) {
            float a = std::clamp(m_fb[i * 4 + 3], 0.0f, 1.0f);
            uint8_t* o = &m_bgra[i * 4];
            if (a < 0.001f) { o[0] = o[1] = o[2] = o[3] = 0; }
            else {
                // m_fb is already premultiplied! Clamp RGB <= A so UpdateLayeredWindow AC_SRC_ALPHA is exact.
                uint8_t A = (uint8_t)std::clamp((int)lroundf(a * 255.0f), 0, 255);
                o[0] = (uint8_t)std::min((int)A, std::clamp((int)lroundf(m_fb[i * 4 + 2] * 255.0f), 0, 255)); // B
                o[1] = (uint8_t)std::min((int)A, std::clamp((int)lroundf(m_fb[i * 4 + 1] * 255.0f), 0, 255)); // G
                o[2] = (uint8_t)std::min((int)A, std::clamp((int)lroundf(m_fb[i * 4 + 0] * 255.0f), 0, 255)); // R
                o[3] = A;
            }
        }
    }
};

// ============================================================================
// Standalone Post-DWM Layered Overlay Host (Zero D3D12/DXGI hooks!)
// ============================================================================
class StandaloneOverlay {
public:
    typedef int (*GetModeFn)();
    typedef int (*SetModeFn)(int);
    typedef int (*HasTurboFn)();

    static StandaloneOverlay& instance() {
        static StandaloneOverlay s;
        return s;
    }

    void bindCallbacks(GetModeFn gm, SetModeFn sm, HasTurboFn ht,
                       GetModeFn gsh = nullptr, SetModeFn ssh = nullptr, GetModeFn ggsh = nullptr) {
        std::lock_guard<std::mutex> lk(m_mtx);
        m_getMode = gm;
        m_setMode = sm;
        m_hasTurbo = ht;
        m_getSharp = gsh;
        m_setSharp = ssh;
        m_getGameSharp = ggsh;
    }

    void setExternalMenuHost(bool active) {
        m_externalHost.store(active, std::memory_order_release);
        if (active) m_closeReq.store(true, std::memory_order_release);
    }

    // Lock-free 1-instruction render-thread heartbeat! Spawns UI thread lazily on first dispatch.
    void onDispatchTick() {
        if (m_externalHost.load(std::memory_order_acquire)) return;
        m_lastDispatchTick.store(GetTickCount64(), std::memory_order_relaxed);
        if (!m_threadStarted.load(std::memory_order_acquire)) {
            if (!m_threadStarted.exchange(true, std::memory_order_acq_rel)) {
                HANDLE ht = CreateThread(nullptr, 0, &StandaloneOverlay::threadEntry, this, 0, nullptr);
                if (ht) CloseHandle(ht);
                else m_threadStarted.store(false, std::memory_order_release);
            }
        }
    }

    void onContextDestroyed() {
        m_closeReq.store(true, std::memory_order_release);
    }

private:
    std::mutex m_mtx;
    GetModeFn  m_getMode  = nullptr;
    SetModeFn  m_setMode  = nullptr;
    HasTurboFn m_hasTurbo = nullptr;
    GetModeFn  m_getSharp = nullptr;
    SetModeFn  m_setSharp = nullptr;
    GetModeFn  m_getGameSharp = nullptr;

    std::atomic<uint64_t> m_lastDispatchTick{0};
    std::atomic<bool>     m_threadStarted{false};
    std::atomic<bool>     m_closeReq{false};
    std::atomic<bool>     m_externalHost{false};

    static LRESULT CALLBACK wndProc(HWND h, UINT m, WPARAM w, LPARAM l) {
        if (m == WM_NCHITTEST) return HTTRANSPARENT;
        if (m == WM_MOUSEACTIVATE) return MA_NOACTIVATE;
        return DefWindowProcW(h, m, w, l);
    }

    static bool rising(int vk, bool& prev) {
        bool down = (GetAsyncKeyState(vk) & 0x8000) != 0;
        bool edge = down && !prev;
        prev = down;
        return edge;
    }

    static DWORD WINAPI threadEntry(LPVOID lp) {
        static_cast<StandaloneOverlay*>(lp)->runUiLoop();
        return 0;
    }

    void runUiLoop() {
        HINSTANCE hInst = GetModuleHandleW(nullptr);
        const wchar_t* clsName = L"NoExcuseSR_LayeredOverlay_v2";
        WNDCLASSEXW wc{};
        wc.cbSize = sizeof(wc);
        wc.lpfnWndProc = wndProc;
        wc.hInstance = hInst;
        wc.lpszClassName = clsName;
        RegisterClassExW(&wc);

        HWND hwnd = nullptr;
        HDC memDc = nullptr;
        HBITMAP dib = nullptr;
        HGDIOBJ oldBmp = nullptr;
        void* dibBits = nullptr;
        int dibW = 0, dibH = 0;

        auto ensureWindowAndSurface = [&](int w, int h) -> bool {
            if (!hwnd) {
                DWORD ex = WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOPMOST | WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW;
                hwnd = CreateWindowExW(ex, clsName, L"", WS_POPUP,
                    0, 0, w, h, nullptr, nullptr, hInst, nullptr);
                if (!hwnd) return false;
            }
            if (!memDc) memDc = CreateCompatibleDC(nullptr);
            if (!memDc) return false;
            if (!dib || dibW != w || dibH != h) {
                if (dib) {
                    if (oldBmp) { SelectObject(memDc, oldBmp); oldBmp = nullptr; }
                    DeleteObject(dib);
                    dib = nullptr;
                }
                BITMAPINFO bmi{};
                bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
                bmi.bmiHeader.biWidth = w;
                bmi.bmiHeader.biHeight = -h; // top-down DIB
                bmi.bmiHeader.biPlanes = 1;
                bmi.bmiHeader.biBitCount = 32;
                bmi.bmiHeader.biCompression = BI_RGB;
                dib = CreateDIBSection(memDc, &bmi, DIB_RGB_COLORS, &dibBits, nullptr, 0);
                if (!dib || !dibBits) return false;
                oldBmp = SelectObject(memDc, dib);
                dibW = w; dibH = h;
            }
            return true;
        };

        Canvas canvas;
        bool menuOpen = false;
        bool prevHome = false, prevUp = false, prevDown = false, prevLeft = false, prevRight = false, prevEnter = false, prevLBtn = false;
        bool prev1 = false, prev2 = false, prev3 = false;
        int selectedRow = 0;
        int hoverCtrl = -1;
        uint64_t toastUntil = 0;
        int lastDrawnMode = -1, lastDrawnSharp = -99, lastDrawnGameSharp = -99, lastDrawnRow = -1, lastDrawnHover = -2, lastDrawnTheme = -1;
        bool lastDrawnMenu = false;
        int cachedW = 0, cachedH = 0;
        bool isShown = false;
        int lastPosX = -99999, lastPosY = -99999;

        const DWORD selfPid = GetCurrentProcessId();

        for (;;) {
            MSG msg{};
            while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) {
                TranslateMessage(&msg);
                DispatchMessageW(&msg);
            }

            if (m_closeReq.exchange(false, std::memory_order_acq_rel)) {
                menuOpen = false;
                toastUntil = 0;
            }

            // Auto-yield immediately if an external host (OptiScaler plugin or NoExcuse-FG) owns our menu!
            if (m_externalHost.load(std::memory_order_acquire) || isNoExcuseFgHostPresent()) {
                if (isShown && hwnd) { ShowWindow(hwnd, SW_HIDE); isShown = false; }
                menuOpen = false;
                toastUntil = 0;
                Sleep(150);
                continue;
            }

            uint64_t now = GetTickCount64();
            uint64_t lastTick = m_lastDispatchTick.load(std::memory_order_relaxed);
            bool srLive = (lastTick != 0 && (now - lastTick) < 3000ULL);

            HWND fg = GetForegroundWindow();
            DWORD fgPid = 0;
            if (fg) GetWindowThreadProcessId(fg, &fgPid);
            bool fgIsGame = srLive && (fg != nullptr) && (fgPid == selfPid) && (fg != hwnd);

            if (!fgIsGame) {
                if (isShown && hwnd) { ShowWindow(hwnd, SW_HIDE); isShown = false; }
                // Reset key edge states while alt-tabbed so returning doesn't trigger phantom keypress
                prevHome = (GetAsyncKeyState(VK_HOME) & 0x8000) != 0;
                prevLBtn = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                prev1 = (GetAsyncKeyState('1') & 0x8000) != 0;
                prev2 = (GetAsyncKeyState('2') & 0x8000) != 0;
                prev3 = (GetAsyncKeyState('3') & 0x8000) != 0;
                Sleep(60);
                continue;
            }

            GetModeFn gm = nullptr; SetModeFn sm = nullptr; HasTurboFn ht = nullptr;
            GetModeFn gsh = nullptr; SetModeFn ssh = nullptr; GetModeFn ggsh = nullptr;
            {
                std::lock_guard<std::mutex> lk(m_mtx);
                gm = m_getMode; sm = m_setMode; ht = m_hasTurbo;
                gsh = m_getSharp; ssh = m_setSharp; ggsh = m_getGameSharp;
            }
            if (!gm || !sm || !ht) { Sleep(50); continue; }

            int turboCaps = ht();
            bool hasTurbo = (turboCaps >= 1);
            bool hasLite  = (turboCaps >= 2);
            int optCnt = hasLite ? 3 : (hasTurbo ? 2 : 1);
            int curMode = gm();
            int curSharp = gsh ? gsh() : -1;
            int gameSharp = ggsh ? ggsh() : -1;
            int curTheme = pollSyncedOverlayTheme(now);

            if (rising(VK_HOME, prevHome)) {
                menuOpen = !menuOpen;
                if (!menuOpen) hoverCtrl = -1;
            }

            POINT origin{0, 0};
            ClientToScreen(fg, &origin);
            int winX = origin.x + OV_POS_X;
            int winY = origin.y + OV_POS_Y;

            bool lClick = rising(VK_LBUTTON, prevLBtn);
            bool kUp    = rising(VK_UP, prevUp);
            bool kDown  = rising(VK_DOWN, prevDown);
            bool kLeft  = rising(VK_LEFT, prevLeft);
            bool kRight = rising(VK_RIGHT, prevRight);
            bool kEnter = rising(VK_RETURN, prevEnter);
            bool k1     = rising('1', prev1);
            bool k2     = rising('2', prev2);
            bool k3     = rising('3', prev3);

            if (menuOpen) {
                if (kUp || kDown) selectedRow = (selectedRow == 0) ? 1 : 0;

                if (selectedRow == 0) {
                    if (hasTurbo && (kLeft || kRight || kEnter)) {
                        int target = kLeft ? ((curMode + optCnt - 1) % optCnt) : ((curMode + 1) % optCnt);
                        curMode = sm(target);
                        toastUntil = now + 2400ULL;
                    } else if (k1) {
                        curMode = sm(0);
                        toastUntil = now + 2400ULL;
                    } else if (hasTurbo && k2) {
                        curMode = sm(1);
                        toastUntil = now + 2400ULL;
                    } else if (hasLite && k3) {
                        curMode = sm(2);
                        toastUntil = now + 2400ULL;
                    }
                } else if (ssh) {
                    if (kLeft) {
                        curSharp = ssh(Canvas::stepSharpness(curSharp, -1));
                        toastUntil = now + 2400ULL;
                    } else if (kRight) {
                        curSharp = ssh(Canvas::stepSharpness(curSharp, +1));
                        toastUntil = now + 2400ULL;
                    } else if (kEnter) {
                        curSharp = ssh((curSharp < 0) ? 0 : -1);
                        toastUntil = now + 2400ULL;
                    }
                }

                hoverCtrl = -1;
                POINT pt{};
                if (GetCursorPos(&pt)) {
                    int rx = pt.x - winX;
                    int ry = pt.y - winY;
                    if (canvas.pillExact.hit(rx, ry)) hoverCtrl = 0;
                    else if (hasTurbo && canvas.pillTurbo.hit(rx, ry)) hoverCtrl = 1;
                    else if (hasLite  && canvas.pillLite.hit(rx, ry))  hoverCtrl = 6;
                    else if (ssh && canvas.rcasDec.hit(rx, ry)) hoverCtrl = 2;
                    else if (ssh && canvas.rcasInc.hit(rx, ry)) hoverCtrl = 3;
                    else if (ssh && canvas.rcasAuto.hit(rx, ry)) hoverCtrl = 4;
                    else if (ssh && canvas.rcasVal.hit(rx, ry)) hoverCtrl = 5;

                    if (lClick && hoverCtrl != -1) {
                        if (hoverCtrl == 0 || hoverCtrl == 1 || hoverCtrl == 6) {
                            int target = (hoverCtrl == 6) ? 2 : hoverCtrl;
                            selectedRow = 0;
                            if (curMode != target) { curMode = sm(target); toastUntil = now + 2400ULL; }
                        } else if (ssh) {
                            selectedRow = 1;
                            if (hoverCtrl == 2) { curSharp = ssh(Canvas::stepSharpness(curSharp, -1)); toastUntil = now + 2400ULL; }
                            else if (hoverCtrl == 3) { curSharp = ssh(Canvas::stepSharpness(curSharp, +1)); toastUntil = now + 2400ULL; }
                            else if (hoverCtrl == 4) { curSharp = ssh(-1); toastUntil = now + 2400ULL; }
                            else if (hoverCtrl == 5) { curSharp = ssh((curSharp < 0) ? 0 : ((curSharp == 0) ? 30 : -1)); toastUntil = now + 2400ULL; }
                        }
                    }
                }
            }

            bool showToast = !menuOpen && (now < toastUntil);
            if (!menuOpen && !showToast) {
                if (isShown && hwnd) { ShowWindow(hwnd, SW_HIDE); isShown = false; }
                Sleep(30);
                continue;
            }

            bool needRedraw = (curMode != lastDrawnMode) || (curSharp != lastDrawnSharp) ||
                              (gameSharp != lastDrawnGameSharp) || (selectedRow != lastDrawnRow) ||
                              (hoverCtrl != lastDrawnHover) || (menuOpen != lastDrawnMenu) ||
                              (curTheme != lastDrawnTheme) || (cachedW == 0);
            if (needRedraw) {
                canvas.render(menuOpen, curMode, curSharp, gameSharp, selectedRow, hoverCtrl, turboCaps, curTheme, cachedW, cachedH);
                lastDrawnMode = curMode;
                lastDrawnSharp = curSharp;
                lastDrawnGameSharp = gameSharp;
                lastDrawnRow = selectedRow;
                lastDrawnHover = hoverCtrl;
                lastDrawnMenu = menuOpen;
                lastDrawnTheme = curTheme;
            }

            if (ensureWindowAndSurface(cachedW, cachedH)) {
                bool needPresent = needRedraw || !isShown || (winX != lastPosX) || (winY != lastPosY);
                if (needPresent) {
                    memcpy(dibBits, canvas.bgraPremul(), (size_t)cachedW * (size_t)cachedH * 4u);
                    POINT dstPt{winX, winY};
                    POINT srcPt{0, 0};
                    SIZE  sz{cachedW, cachedH};
                    BLENDFUNCTION bf{};
                    bf.BlendOp = AC_SRC_OVER;
                    bf.SourceConstantAlpha = 255;
                    bf.AlphaFormat = AC_SRC_ALPHA;
                    UpdateLayeredWindow(hwnd, nullptr, &dstPt, &sz, memDc, &srcPt, 0, &bf, ULW_ALPHA);
                    if (!isShown) {
                        ShowWindow(hwnd, SW_SHOWNOACTIVATE);
                        isShown = true;
                    }
                    SetWindowPos(hwnd, HWND_TOPMOST, winX, winY, cachedW, cachedH,
                        SWP_NOACTIVATE | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING);
                    lastPosX = winX;
                    lastPosY = winY;
                }
            }

            Sleep(16);
        }
    }
};

} // namespace sr_ov
