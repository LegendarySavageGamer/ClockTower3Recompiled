// PC overlay (see overlay.h). Text is rasterised with GDI (grayscale anti-aliasing) into a
// scratch bitmap whose coverage is then composited into the canvas.
#include "overlay.h"
#include "settings.h"
#include "ct3_version.h"
#include <vector>
#include <cstring>
#include <cmath>
#include <algorithm>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

namespace {
struct Cmd { int kind, x, y, w, h, px, font, align, t; u32 rgba; bool shadow; std::string s;
    bool operator==(const Cmd& o) const {
        return kind == o.kind && x == o.x && y == o.y && w == o.w && h == o.h && px == o.px && font == o.font &&
               align == o.align && t == o.t && rgba == o.rgba && shadow == o.shadow && s == o.s;
    }
};
std::vector<Cmd> g_cmds, g_last;
std::vector<u32> g_canvas;
int g_cw = 0, g_ch = 0;
std::string g_notice; u64 g_notice_until = 0;

// premultiplied "src over dst" of a straight-alpha colour scaled by coverage c (0..255)
inline void blend(u32& d, u32 rgba, u32 c) {
    u32 a = ((rgba >> 24) * c + 127) / 255;
    if (!a) return;
    u32 r = (rgba & 255) * a / 255, g = ((rgba >> 8) & 255) * a / 255, b = ((rgba >> 16) & 255) * a / 255;
    u32 ia = 255 - a;
    u32 dr = d & 255, dg = (d >> 8) & 255, db = (d >> 16) & 255, da = d >> 24;
    d = (r + dr * ia / 255) | ((g + dg * ia / 255) << 8) | ((b + db * ia / 255) << 16) | ((a + da * ia / 255) << 24);
}
void fill_canvas(int x, int y, int w, int h, u32 rgba) {
    int x0 = std::max(0, x), y0 = std::max(0, y), x1 = std::min(g_cw, x + w), y1 = std::min(g_ch, y + h);
    for (int j = y0; j < y1; j++) for (int i = x0; i < x1; i++) blend(g_canvas[(size_t)j * g_cw + i], rgba, 255);
}

#ifdef _WIN32
HDC g_dc = nullptr; HBITMAP g_bmp = nullptr; u32* g_bits = nullptr; int g_bw = 0, g_bh = 0;
struct FontKey { int px, font; HFONT f; };
std::vector<FontKey> g_fonts;
HFONT font_for(int px, int font) {
    for (auto& k : g_fonts) if (k.px == px && k.font == font) return k.f;
    const wchar_t* face = font == OV_SANS ? L"Segoe UI" : L"Palatino Linotype";
    HFONT f = CreateFontW(-px, 0, 0, 0, font == OV_SERIF_BOLD ? FW_BOLD : FW_NORMAL, FALSE, FALSE, FALSE, DEFAULT_CHARSET,
                          OUT_TT_PRECIS, CLIP_DEFAULT_PRECIS, ANTIALIASED_QUALITY, DEFAULT_PITCH, face);
    g_fonts.push_back({px, font, f});
    return f;
}
std::wstring wide(const std::string& s) {
    std::wstring w(s.size() + 1, L'\0');
    int n = MultiByteToWideChar(CP_UTF8, 0, s.c_str(), (int)s.size(), &w[0], (int)w.size());
    w.resize(std::max(0, n));
    return w;
}
bool scratch(int w, int h) {
    if (g_bmp && w <= g_bw && h <= g_bh) return true;
    if (!g_dc) g_dc = CreateCompatibleDC(nullptr);
    if (g_bmp) DeleteObject(g_bmp);
    BITMAPINFO bi = {};
    bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = w; bi.bmiHeader.biHeight = -h;
    bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
    g_bmp = CreateDIBSection(g_dc, &bi, DIB_RGB_COLORS, (void**)&g_bits, nullptr, 0);
    if (!g_bmp) return false;
    SelectObject(g_dc, g_bmp);
    g_bw = w; g_bh = h;
    return true;
}
// coverage of the text in the scratch bitmap (white on black), composited at (ox, oy)
void text_canvas(const Cmd& c, int ox, int oy, u32 rgba) {
    if (!scratch(g_cw, g_ch)) return;
    RECT r = {0, 0, c.w, c.h};
    for (int j = 0; j < c.h; j++) memset(g_bits + (size_t)j * g_bw, 0, (size_t)c.w * 4);
    SelectObject(g_dc, font_for(c.px, c.font));
    SetBkMode(g_dc, TRANSPARENT); SetTextColor(g_dc, RGB(255, 255, 255));
    UINT fmt = DT_SINGLELINE | DT_VCENTER | DT_NOPREFIX | (c.align == OV_CENTER ? DT_CENTER : c.align == OV_RIGHT ? DT_RIGHT : DT_LEFT);
    std::wstring ws = wide(c.s);
    DrawTextW(g_dc, ws.c_str(), (int)ws.size(), &r, fmt);
    GdiFlush();
    for (int j = 0; j < c.h; j++) {
        int y = oy + j; if (y < 0 || y >= g_ch) continue;
        for (int i = 0; i < c.w; i++) {
            int x = ox + i; if (x < 0 || x >= g_cw) continue;
            u32 cov = (g_bits[(size_t)j * g_bw + i] >> 8) & 255;
            if (cov) blend(g_canvas[(size_t)y * g_cw + x], rgba, cov);
        }
    }
}
#endif

void render_cmds() {
    g_canvas.assign((size_t)g_cw * g_ch, 0);
    for (const Cmd& c : g_cmds) {
        if (c.kind == 0) fill_canvas(c.x, c.y, c.w, c.h, c.rgba);
        else if (c.kind == 1) {
            fill_canvas(c.x, c.y, c.w, c.t, c.rgba); fill_canvas(c.x, c.y + c.h - c.t, c.w, c.t, c.rgba);
            fill_canvas(c.x, c.y, c.t, c.h, c.rgba); fill_canvas(c.x + c.w - c.t, c.y, c.t, c.h, c.rgba);
        }
#ifdef _WIN32
        else if (c.kind == 2) {
            int off = std::max(1, c.px / 14);
            if (c.shadow) text_canvas(c, c.x + off, c.y + off, (c.rgba & 0xFF000000u) | 0x000000);
            text_canvas(c, c.x, c.y, c.rgba);
        }
#endif
    }
}

// ---------------------------------------------------------------- diagnostics
struct Diag {
    u64 last_us = 0, sec_start = 0, win_start = 0;
    double sec_max = 0, sec_sum = 0; int sec_n = 0;
    double gpu_sum = 0, gpu_max = 0; int gpu_n = 0;
    u64 game_frames_at_sec = 0;
    std::string text;
    // 30 s window: histogram of frame intervals
    u32 over33 = 0, over50 = 0, over100 = 0, n = 0; double worst = 0, sum = 0; double gpu_worst = 0;
} g_d;
} // namespace

void ov_fill(int x, int y, int w, int h, u32 rgba) { g_cmds.push_back({0, x, y, w, h, 0, 0, 0, 0, rgba, false, {}}); }
void ov_frame(int x, int y, int w, int h, int t, u32 rgba) { g_cmds.push_back({1, x, y, w, h, 0, 0, 0, t, rgba, false, {}}); }
void ov_text(int x, int y, int w, int h, const std::string& s, int px, int font, u32 rgba, int align, bool shadow) {
    g_cmds.push_back({2, x, y, w, h, px, font, align, 0, rgba, shadow, s});
}
int ov_text_width(const std::string& s, int px, int font) {
#ifdef _WIN32
    if (!g_dc) g_dc = CreateCompatibleDC(nullptr);
    SelectObject(g_dc, font_for(px, font));
    std::wstring ws = wide(s);
    SIZE sz = {0, 0}; GetTextExtentPoint32W(g_dc, ws.c_str(), (int)ws.size(), &sz);
    return sz.cx;
#else
    (void)font; return (int)s.size() * px / 2;
#endif
}

void overlay_notice(const std::string& s, int seconds) { g_notice = s; g_notice_until = rt_time_us() + (u64)seconds * 1000000; }

const u32* overlay_render(int cw, int ch, bool* changed) {
    *changed = false;
    if (cw <= 0 || ch <= 0) return nullptr;
    g_cmds.clear();
    // version and credit: two small lines in the bottom-left corner (always shown)
    {
        int px = std::max(12, ch / 62), m = std::max(6, ch / 120), lh = px + px / 4;
        u32 col = 0xC0C8D2DCu;   // pale bone, slightly transparent
        ov_text(m, ch - m - 2 * lh, cw / 2, lh, CT3_TITLE, px, OV_SERIF, col, OV_LEFT);
        ov_text(m, ch - m - lh, cw / 2, lh, CT3_CREDIT, px, OV_SERIF, col, OV_LEFT);
    }
    if (g_pc.perf_overlay && !g_d.text.empty()) {
        int px = std::max(12, ch / 60), m = std::max(6, ch / 120);
        ov_text(m, m, cw - 2 * m, px + px / 3, g_d.text, px, OV_SANS, 0xFFB0FFB0u, OV_LEFT);
    }
    if (!g_notice.empty() && rt_time_us() < g_notice_until) {
        int px = std::max(14, ch / 40), w = std::min(cw - 20, ov_text_width(g_notice, px, OV_SERIF) + px * 2), h = px * 2;
        int x = (cw - w) / 2, y = std::max(6, ch / 30);
        ov_fill(x, y, w, h, 0xC8000000u); ov_frame(x, y, w, h, 1, 0xFF201080u);
        ov_text(x, y, w, h, g_notice, px, OV_SERIF, 0xFFDCE6F0u, OV_CENTER, false);
    }
    void mods_draw_panel(int, int); mods_draw_panel(cw, ch);
    if (pcmenu_open()) pcmenu_draw(cw, ch);
    if (cw != g_cw || ch != g_ch || !(g_cmds == g_last)) {
        g_cw = cw; g_ch = ch;
        render_cmds();
        g_last = g_cmds;
        *changed = true;
    }
    return g_canvas.empty() ? nullptr : g_canvas.data();
}

// Called once per presented frame (every vblank). Keeps a one-line readout for the overlay and
// logs a summary of frame-time spikes every 30 s.
void diag_frame(double gpu_ms) {
    u64 now = rt_time_us();
    Diag& d = g_d;
    if (!d.last_us) { d.last_us = d.sec_start = d.win_start = now; return; }
    double ms = (now - d.last_us) / 1000.0;
    d.last_us = now;
    d.sec_sum += ms; d.sec_n++; d.sec_max = std::max(d.sec_max, ms);
    d.n++; d.sum += ms; d.worst = std::max(d.worst, ms);
    if (ms > 33.4) d.over33++;
    if (ms > 50) d.over50++;
    if (ms > 100) d.over100++;
    if (gpu_ms >= 0) { d.gpu_sum += gpu_ms; d.gpu_n++; d.gpu_max = std::max(d.gpu_max, gpu_ms); d.gpu_worst = std::max(d.gpu_worst, gpu_ms); }
    if (now - d.sec_start >= 1000000) {
        extern u64 g_game_frames;
        double secs = (now - d.sec_start) / 1e6;
        char b[200];
        int n = snprintf(b, sizeof b, "game %.1f fps | refresh %.1f Hz | frame %.1f ms (worst %.1f)",
                         (g_game_frames - d.game_frames_at_sec) / secs, d.sec_n / secs, d.sec_sum / std::max(1, d.sec_n), d.sec_max);
        if (d.gpu_n) snprintf(b + n, sizeof b - n, " | GPU %.1f ms (worst %.1f)", d.gpu_sum / d.gpu_n, d.gpu_max);
        d.text = b;
        d.game_frames_at_sec = g_game_frames;
        d.sec_start = now; d.sec_sum = d.sec_max = 0; d.sec_n = 0; d.gpu_sum = d.gpu_max = 0; d.gpu_n = 0;
    }
    if (now - d.win_start >= 30000000) {
        LOG("frame timing (30 s): %u frames, average %.1f ms, worst %.1f ms; over 33 ms: %u, over 50 ms: %u, over 100 ms: %u; worst GPU frame %.1f ms",
            d.n, d.sum / std::max<u32>(1, d.n), d.worst, d.over33, d.over50, d.over100, d.gpu_worst);
        d.win_start = now; d.n = d.over33 = d.over50 = d.over100 = 0; d.sum = d.worst = d.gpu_worst = 0;
    }
}
std::string diag_text() { return g_d.text; }
