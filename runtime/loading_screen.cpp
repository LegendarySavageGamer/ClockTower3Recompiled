// "Preparing Graphics Shaders" loading screen, shown while the GPU renderer compiles its
// shaders on the first start. Drawn on the CPU (no shaders exist yet) into a 0xAABBGGRR
// picture that the Direct3D 11 backend copies into the window's back buffer.
//
// Layers (runtime/res, made by tools/make_loading_assets.py, embedded into the executable):
//   loading_bg.png      background, scaled to cover the window
//   loading_ui.png      1100 x 840: logo, title, ornaments, "First start only" (centred, fitted)
//   loading_rows.png    the 5 step rows x 3 states (pending / active / done), 640 x 36 each
//   loading_glyphs.png  digits and "%() of" for the percentage line (+ loading_glyphs.txt)
//   loading_fog.png     drifting fog (two layers, as in the launcher)
// The bar, its fill, the moving highlight, the fog and distant lightning are drawn here; the
// caller plays the thunder (loading_screen_render returns when).
#include "loading_screen.h"
#include <vector>
#include <string>
#include <cstring>
#include <cstdio>
#include <cmath>
#include <algorithm>

bool png_decode(const uint8_t* data, size_t size, std::vector<uint32_t>& rgba, int& w, int& h);   // png_read.cpp

namespace {
struct Img { std::vector<uint32_t> px; int w = 0, h = 0; };
Img g_bg, g_ui, g_rows, g_glyphs, g_fog;
std::vector<uint32_t> g_bgbuf, g_uibuf;   // background (cover) and UI layer at window size
std::vector<uint8_t> g_fogbuf; int g_fw = 1;   // fog density, tileable horizontally
// lightning: strikes every 9-25 s, 1-3 flicker pulses, thunder 0.6-2.5 s later
struct Strike { uint32_t at = 0, thunder_at = 0; int pulses = 1; float pt[3] = {}, ps[3] = {}; bool thunder_done = true, init = false; };
Strike g_st; uint32_t g_rng = 0x2545F491u;
float rnd() { g_rng ^= g_rng << 13; g_rng ^= g_rng >> 17; g_rng ^= g_rng << 5; return (g_rng & 0xFFFFFF) / 16777216.0f; }
struct Glyph { int x, w, adv; };
Glyph g_gl[128];
bool g_ok = false;
std::vector<uint32_t> g_static;         // background + UI at the current window size
int g_sw = 0, g_sh = 0;
float g_scale = 1; int g_ox = 0, g_oy = 0;   // UI layer placement in the window

const int UIW = 1100, UIH = 840, RW = 640, RH = 36;

inline uint32_t sample(const Img& im, float x, float y) {     // bilinear, straight alpha
    x -= 0.5f; y -= 0.5f;
    int x0 = (int)std::floor(x), y0 = (int)std::floor(y);
    float fx = x - x0, fy = y - y0;
    auto at = [&](int xx, int yy) { xx = std::clamp(xx, 0, im.w - 1); yy = std::clamp(yy, 0, im.h - 1); return im.px[(size_t)yy * im.w + xx]; };
    uint32_t c[4] = {at(x0, y0), at(x0 + 1, y0), at(x0, y0 + 1), at(x0 + 1, y0 + 1)};
    float wt[4] = {(1 - fx) * (1 - fy), fx * (1 - fy), (1 - fx) * fy, fx * fy};
    float a = 0, ch[3] = {0, 0, 0};
    for (int k = 0; k < 4; k++) {
        float ak = (float)(c[k] >> 24) * wt[k];
        a += ak;
        for (int j = 0; j < 3; j++) ch[j] += (float)((c[k] >> (8 * j)) & 255) * ak;
    }
    if (a <= 0.001f) return 0;
    uint32_t o = (uint32_t)std::min(255.0f, a + 0.5f) << 24;
    for (int j = 0; j < 3; j++) o |= (uint32_t)std::min(255.0f, ch[j] / a + 0.5f) << (8 * j);
    return o;
}
inline void over(uint32_t& d, uint32_t s, float op = 1.0f) {
    float a = (float)(s >> 24) / 255.0f * op;
    if (a <= 0) return;
    uint32_t o = 0xFF000000u;
    for (int j = 0; j < 3; j++) {
        float dv = (float)((d >> (8 * j)) & 255), sv = (float)((s >> (8 * j)) & 255);
        o |= (uint32_t)(dv + (sv - dv) * a + 0.5f) << (8 * j);
    }
    d = o;
}
// Draws the source rectangle (sx, sy, sw, sh) of an image at UI coordinates (ux, uy) (UI pixels).
void blit_ui(uint32_t* dst, int W, int H, const Img& im, int sx, int sy, int sw, int sh, float ux, float uy, float op = 1.0f) {
    float s = g_scale;
    int x0 = (int)std::floor(g_ox + ux * s), y0 = (int)std::floor(g_oy + uy * s);
    int x1 = (int)std::ceil(g_ox + (ux + sw) * s), y1 = (int)std::ceil(g_oy + (uy + sh) * s);
    x0 = std::max(0, x0); y0 = std::max(0, y0); x1 = std::min(W, x1); y1 = std::min(H, y1);
    Img sub; sub.w = im.w; sub.h = im.h;
    for (int y = y0; y < y1; y++) {
        float v = ((y + 0.5f) - g_oy) / s - uy;
        if (v < 0 || v >= sh) continue;
        for (int x = x0; x < x1; x++) {
            float u = ((x + 0.5f) - g_ox) / s - ux;
            if (u < 0 || u >= sw) continue;
            // sample inside the cell only (clamp to its edges)
            float px = std::clamp(u, 0.5f, sw - 0.5f) + sx, py = std::clamp(v, 0.5f, sh - 0.5f) + sy;
            over(dst[(size_t)y * W + x], sample(im, px, py), op);
        }
    }
}
void fill_ui(uint32_t* dst, int W, int H, float ux0, float uy0, float ux1, float uy1, uint32_t col, float op) {
    int x0 = std::max(0, (int)std::lround(g_ox + ux0 * g_scale)), y0 = std::max(0, (int)std::lround(g_oy + uy0 * g_scale));
    int x1 = std::min(W, (int)std::lround(g_ox + ux1 * g_scale)), y1 = std::min(H, (int)std::lround(g_oy + uy1 * g_scale));
    for (int y = y0; y < y1; y++) for (int x = x0; x < x1; x++) over(dst[(size_t)y * W + x], col | 0xFF000000u, op);
}

void build_static(int W, int H) {
    g_sw = W; g_sh = H;
    g_static.assign((size_t)W * H, 0xFF050103u);
    g_uibuf.assign((size_t)W * H, 0);
    // background: cover
    float bs = std::max((float)W / g_bg.w, (float)H / g_bg.h);
    float bx = (W - g_bg.w * bs) * 0.5f, by = (H - g_bg.h * bs) * 0.5f;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++)
        g_static[(size_t)y * W + x] = sample(g_bg, (x + 0.5f - bx) / bs, (y + 0.5f - by) / bs) | 0xFF000000u;
    g_bgbuf = g_static;
    // UI layer: fitted, centred, kept with its alpha (composited over fog every frame)
    g_scale = std::min((float)W / UIW, (float)H / UIH) * 0.95f;   // small margins
    g_ox = (int)((W - UIW * g_scale) * 0.5f); g_oy = (int)((H - UIH * g_scale) * 0.5f);
    {
        float s = g_scale;
        for (int y = 0; y < H; y++) {
            float v = ((y + 0.5f) - g_oy) / s; if (v < 0 || v >= UIH) continue;
            for (int x = 0; x < W; x++) {
                float u = ((x + 0.5f) - g_ox) / s; if (u < 0 || u >= UIW) continue;
                g_uibuf[(size_t)y * W + x] = sample(g_ui, u, v);
            }
        }
    }
    // fog: the tile scaled to 70% of the window height, sitting in the lower part, density from
    // its alpha x brightness, fading out towards the top
    if (g_fog.w > 0) {
        float fs = H * 0.7f / g_fog.h;
        g_fw = std::max(1, (int)(g_fog.w * fs));
        g_fogbuf.assign((size_t)g_fw * H, 0);
        int top = H - (int)(g_fog.h * fs);
        for (int y = 0; y < H; y++) {
            float fade = y < top ? 0.0f : std::min(1.0f, (y - top) / (H * 0.25f));
            if (fade <= 0) continue;
            for (int x = 0; x < g_fw; x++) {
                uint32_t c = sample(g_fog, (x + 0.5f) / fs, (y - top + 0.5f) / fs);
                float lum = ((c & 255) + ((c >> 8) & 255) + ((c >> 16) & 255)) / 765.0f;
                g_fogbuf[(size_t)y * g_fw + x] = (uint8_t)std::min(255.0f, (c >> 24) * lum * fade * 1.4f);
            }
        }
    }
}

// Lightning brightness at time ms (0..1), and the thunder cue.
float lightning(uint32_t ms, int* thunder) {
    Strike& s = g_st;
    if (!s.init || ms >= s.at + 3000) {               // schedule the next strike (the first one early)
        s.at = ms + (s.init ? 9000 + (uint32_t)(rnd() * 16000) : 2500 + (uint32_t)(rnd() * 2500));
        s.init = true;
        s.pulses = 1 + (int)(rnd() * 3);
        float t = 0;
        for (int i = 0; i < s.pulses; i++) { s.pt[i] = t; s.ps[i] = 0.25f + rnd() * 0.35f; t += 70 + rnd() * 180; }
        s.thunder_at = s.at + 600 + (uint32_t)(rnd() * 1900); s.thunder_done = false;
    }
    if (!s.thunder_done && ms >= s.thunder_at) { s.thunder_done = true; *thunder = 1 + (int)(rnd() * 2); }
    if (ms < s.at) return 0;
    float t = (float)(ms - s.at), f = 0;
    for (int i = 0; i < s.pulses; i++) {
        float d = t - s.pt[i];
        if (d >= 0) f = std::max(f, s.ps[i] * std::exp(-d / 55.0f));
    }
    if (t >= 0) f = std::max(f, 0.10f * std::exp(-t / 700.0f));   // afterglow
    return f;
}
void compose(uint32_t* out, int W, int H, uint32_t ms, float flash) {
    int o1 = (int)(ms * 0.010f) % g_fw, o2 = (int)(ms * 0.018f + g_fw / 2) % g_fw;
    int fl = (int)(flash * 256);
    for (int y = 0; y < H; y++) {
        const uint32_t* bg = &g_bgbuf[(size_t)y * W];
        const uint32_t* ui = &g_uibuf[(size_t)y * W];
        const uint8_t* fr = g_fogbuf.empty() ? nullptr : &g_fogbuf[(size_t)y * g_fw];
        uint32_t* o = &out[(size_t)y * W];
        for (int x = 0; x < W; x++) {
            uint32_t c = bg[x];
            int r = c & 255, g = (c >> 8) & 255, b = (c >> 16) & 255;
            if (fl) {                                   // cold flash: the scene lights up
                int lr = std::min(255, r * 2 + 18), lg = std::min(255, g * 2 + 22), lb = std::min(255, b * 2 + 40);
                r += ((lr - r) * fl) >> 8; g += ((lg - g) * fl) >> 8; b += ((lb - b) * fl) >> 8;
            }
            if (fr) {                                   // two fog layers drifting at different speeds
                int a = (fr[(x + o1) % g_fw] * 90 + fr[(g_fw - 1) - (x + o2) % g_fw] * 60) >> 8;
                a = std::min(200, a + ((a * fl) >> 9));
                r += ((168 - r) * a) >> 8; g += ((160 - g) * a) >> 8; b += ((178 - b) * a) >> 8;
            }
            uint32_t u = ui[x]; int ua = u >> 24;
            if (ua) {
                r += (((int)(u & 255) - r) * ua) / 255; g += (((int)((u >> 8) & 255) - g) * ua) / 255; b += (((int)((u >> 16) & 255) - b) * ua) / 255;
            }
            o[x] = 0xFF000000u | (uint32_t)r | ((uint32_t)g << 8) | ((uint32_t)b << 16);
        }
    }
}
} // namespace

bool loading_screen_load(const LoadingAsset assets[6]) {
    Img* dst[4] = {&g_bg, &g_ui, &g_rows, &g_glyphs};
    for (int i = 0; i < 4; i++)
        if (!assets[i].data || !png_decode((const uint8_t*)assets[i].data, assets[i].size, dst[i]->px, dst[i]->w, dst[i]->h)) return g_ok = false;
    if (!assets[5].data || !png_decode((const uint8_t*)assets[5].data, assets[5].size, g_fog.px, g_fog.w, g_fog.h)) g_fog = Img();   // fog is optional
    memset(g_gl, 0, sizeof g_gl);
    std::string meta((const char*)assets[4].data, assets[4].size);
    for (size_t p = 0; p < meta.size();) {
        size_t e = meta.find('\n', p); if (e == std::string::npos) e = meta.size();
        int ch, x, w, adv;
        if (sscanf(meta.substr(p, e - p).c_str(), "%d %d %d %d", &ch, &x, &w, &adv) == 4 && ch > 0 && ch < 128) g_gl[ch] = {x, w, adv};
        p = e + 1;
    }
    g_sw = g_sh = 0;
    return g_ok = true;
}
bool loading_screen_ready() { return g_ok; }

int loading_screen_render(uint32_t* out, int W, int H, int step, float frac, int item, int items, uint32_t ms, bool effects) {
    if (!g_ok || W <= 0 || H <= 0) return 0;
    if (W != g_sw || H != g_sh) build_static(W, H);
    int thunder = 0;
    float flash = effects ? lightning(ms, &thunder) : 0.0f;
    if (effects || flash > 0) compose(out, W, H, effects ? ms : 0, flash);
    else compose(out, W, H, 0, 0);
    frac = std::clamp(frac, 0.0f, 1.0f);
    // the bar (UI coordinates)
    const float bx0 = 60, bx1 = 1040, by0 = 526, by1 = 554;
    fill_ui(out, W, H, bx0 - 3, by0 - 3, bx1 + 3, by1 + 3, 0x201AB4, 0.35f);          // outer glow
    fill_ui(out, W, H, bx0 - 1.5f, by0 - 1.5f, bx1 + 1.5f, by1 + 1.5f, 0x2420D2, 1.0f);   // red frame
    fill_ui(out, W, H, bx0, by0, bx1, by1, 0x060305, 0.92f);                            // dark track
    float fx1 = bx0 + (bx1 - bx0) * frac;
    for (int i = 0; i < 14; i++) {                                                     // fill: vertical gradient
        float t = i / 13.0f, y0 = by0 + (by1 - by0) * i / 14.0f, y1 = by0 + (by1 - by0) * (i + 1) / 14.0f;
        float k = 1.0f - std::fabs(t - 0.35f) * 1.2f;
        uint32_t r = (uint32_t)(150 + 95 * k), g = (uint32_t)(12 + 40 * k), b = (uint32_t)(16 + 40 * k);
        fill_ui(out, W, H, bx0, y0, fx1, y1, r | (g << 8) | (b << 16), 1.0f);
    }
    {   // a soft light travelling along the filled part
        float span = std::max(1.0f, fx1 - bx0), pos = bx0 + std::fmod(ms * 0.25f, span + 120.0f) - 60.0f;
        for (int k = -30; k < 30; k++) {
            float x0 = pos + k * 2.0f, a = 0.28f * (1.0f - std::fabs((float)k) / 30.0f);
            if (x0 < bx0 || x0 + 2 > fx1) continue;
            fill_ui(out, W, H, x0, by0 + 2, x0 + 2, by1 - 2, 0xC8C8FF, a);
        }
    }
    // "40% (3 of 5)"
    char txt[48];
    if (items > 0) snprintf(txt, sizeof txt, "%d%% (%d of %d)", (int)(frac * 100.0f), std::min(item, items), items);
    else snprintf(txt, sizeof txt, "%d%%", (int)(frac * 100.0f));
    float tw = 0; for (const char* c = txt; *c; c++) tw += g_gl[(int)*c & 127].adv;
    float tx = UIW * 0.5f - tw * 0.5f;
    for (const char* c = txt; *c; c++) {
        const Glyph& gl = g_gl[(int)*c & 127];
        if (gl.w) blit_ui(out, W, H, g_glyphs, gl.x, 0, gl.w, g_glyphs.h, tx - 4, 584 - g_glyphs.h * 0.5f);
        tx += gl.adv;
    }
    // the step list
    for (int r = 0; r < 5; r++) {
        int st = r < step ? 2 : (r == step ? 1 : 0);
        blit_ui(out, W, H, g_rows, st * RW, r * RH, RW, RH, 290, 656 + r * 35.0f);
    }
    return thunder;
}
