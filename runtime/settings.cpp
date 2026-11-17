// PC settings persistence and the PC SETTINGS menu (see settings.h).
#include "settings.h"
void gsgpu_set_texture_filter(int mode);   // gsgpu.cpp
#include "overlay.h"
#include "ct3_version.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <algorithm>
#include <functional>
#ifdef _WIN32
#include <direct.h>
#define MKDIR(p) _mkdir(p)
#else
#include <sys/stat.h>
#define MKDIR(p) mkdir(p, 0755)
#endif

PcSettings g_pc;
std::vector<std::pair<std::string, bool*>> mods_toggles();   // mod_api.cpp

bool PcSettings::operator==(const PcSettings& o) const {
    return renderer == o.renderer && adapter == o.adapter && display_mode == o.display_mode && fs_w == o.fs_w && fs_h == o.fs_h &&
           fs_hz_num == o.fs_hz_num && fs_hz_den == o.fs_hz_den && win_w == o.win_w && win_h == o.win_h && vsync == o.vsync && render_scale == o.render_scale && tex_filter == o.tex_filter && sharpen == o.sharpen &&
           filter == o.filter && scaling == o.scaling && volume == o.volume && perf_overlay == o.perf_overlay;
}

// ---------------------------------------------------------------- persistence
static bool g_safe = false;

std::string settings_dir() {
#ifdef _WIN32
    if (const char* a = getenv("APPDATA")) {
        std::string d = std::string(a) + "\\ClockTower3Recomp";
        MKDIR(d.c_str());
        return d;
    }
#endif
    return ".";
}
static std::string path_of(const char* name) {
#ifdef _WIN32
    return settings_dir() + "\\" + name;
#else
    return settings_dir() + "/" + name;
#endif
}

void settings_save() {
    std::string p = path_of("settings.ini");
    FILE* f = fopen((p + ".tmp").c_str(), "w");
    if (!f) { LOG("settings: cannot write %s", p.c_str()); return; }
    fprintf(f, "; Clock Tower 3 PC Recomp settings (written by v%s). Delete this file to restore defaults.\n[pc]\n", CT3_VERSION);
    fprintf(f, "renderer=%d\nadapter=%s\ndisplay_mode=%d\nfullscreen_width=%d\nfullscreen_height=%d\n", g_pc.renderer, g_pc.adapter.c_str(),
            g_pc.display_mode, g_pc.fs_w, g_pc.fs_h);
    fprintf(f, "fullscreen_refresh_num=%d\nfullscreen_refresh_den=%d\nwindow_width=%d\nwindow_height=%d\n", g_pc.fs_hz_num, g_pc.fs_hz_den,
            g_pc.win_w, g_pc.win_h);
    fprintf(f, "vsync=%d\nfilter=%d\nscaling=%d\nvolume=%d\nperf_overlay=%d\n", g_pc.vsync, g_pc.filter, g_pc.scaling, g_pc.volume,
            g_pc.perf_overlay);
    fprintf(f, "render_scale=%d\ntexture_filter=%d\nsharpening=%d\n", g_pc.render_scale, g_pc.tex_filter, g_pc.sharpen);
    void mods_save_options(FILE*); mods_save_options(f);
    fclose(f);
    remove(p.c_str());                         // atomic-ish replace: a crash never leaves half a file
    rename((p + ".tmp").c_str(), p.c_str());
}

void settings_load() {
    std::string p = path_of("settings.ini");
    if (FILE* f = fopen(p.c_str(), "r")) {
        char line[512];
        while (fgets(line, sizeof line, f)) {
            char* eq = strchr(line, '='); if (!eq || line[0] == ';' || line[0] == '[') continue;
            *eq = 0; std::string k = line, v = eq + 1;
            while (!v.empty() && (v.back() == '\n' || v.back() == '\r')) v.pop_back();
            int n = atoi(v.c_str());
            if (k == "renderer") g_pc.renderer = std::clamp(n, 0, 1);
            else if (k == "adapter") g_pc.adapter = v;
            else if (k == "display_mode") g_pc.display_mode = std::clamp(n, 0, 2);
            else if (k == "fullscreen_width") g_pc.fs_w = std::max(0, n);
            else if (k == "fullscreen_height") g_pc.fs_h = std::max(0, n);
            else if (k == "fullscreen_refresh_num") g_pc.fs_hz_num = std::max(0, n);
            else if (k == "fullscreen_refresh_den") g_pc.fs_hz_den = std::max(1, n);
            else if (k == "window_width") g_pc.win_w = std::clamp(n, 320, 16384);
            else if (k == "window_height") g_pc.win_h = std::clamp(n, 240, 16384);
            else if (k == "vsync") g_pc.vsync = n ? 1 : 0;
            else if (k == "filter") g_pc.filter = n ? 1 : 0;
            else if (k == "scaling") g_pc.scaling = n ? 1 : 0;
            else if (k == "volume") g_pc.volume = std::clamp(n, 0, 100);
            else if (k == "perf_overlay") g_pc.perf_overlay = n ? 1 : 0;
            else if (k == "render_scale") g_pc.render_scale = std::clamp(n, 0, 4);
            else if (k == "texture_filter") g_pc.tex_filter = n ? 1 : 0;
            else if (k == "sharpening") g_pc.sharpen = std::clamp(n, 0, 3);
            else if (k.compare(0, 4, "mod.") == 0) { void mods_load_option(const std::string&, int); mods_load_option(k.substr(4), n); }
        }
        fclose(f);
        LOG("settings: loaded %s", p.c_str());
    }
    // Safe start: the lock file exists while the game is starting up. If it is still there,
    // the previous start never reached the running game (for example a display mode or
    // graphics adapter that does not work): start with safe display settings this time.
    std::string lock = path_of("startup.lock");
    if (FILE* f = fopen(lock.c_str(), "r")) {
        fclose(f);
        PcSettings def;
        g_pc.renderer = def.renderer; g_pc.adapter = def.adapter; g_pc.display_mode = def.display_mode;
        g_pc.fs_w = g_pc.fs_h = g_pc.fs_hz_num = 0; g_pc.fs_hz_den = 1;
        g_pc.win_w = def.win_w; g_pc.win_h = def.win_h;
        g_pc.render_scale = 1;                     // PS2 resolution: the cheapest, surest start
        g_safe = true;
        LOG("settings: the previous start did not complete - using safe display settings");
    }
    if (FILE* f = fopen(lock.c_str(), "w")) fclose(f);
}

bool settings_safe_mode() { return g_safe; }
void settings_mark_running() {
    static bool done = false;
    if (done) return;
    done = true;
    remove(path_of("startup.lock").c_str());
    if (g_safe) { settings_save(); overlay_notice("Display settings were reset after a failed start", 6); }
}

// ---------------------------------------------------------------- menu
namespace {
struct Item {
    std::string label;
    std::function<std::vector<std::string>()> choices;
    std::function<int()> get;
    std::function<void(int)> set;
    bool restart = false;
    bool section = false;      // header row, not selectable
};
enum { B_APPLY, B_CANCEL, B_DEFAULTS, B_BACK, B_EXIT, B_COUNT };
const char* k_buttons[B_COUNT] = {"APPLY", "CANCEL", "RESTORE DEFAULTS", "BACK", "EXIT GAME"};

bool g_open = false;
PcSettings P;                  // edited copy
int g_sel = 0, g_btn = 0;      // selected row (rows.size() = button row)
std::vector<Item> g_rows;
// display-change confirmation
bool g_confirm = false; u64 g_confirm_until = 0; PcSettings g_revert; int g_confirm_btn = 0;
struct Hit { int x, y, w, h, row, btn, mid = 0; };   // mid: centre of a value (left of it: previous, right: next)
std::vector<Hit> g_hits;
std::vector<DisplayModeInfo> g_modes;
std::vector<std::string> g_adapters;

std::string res_str(int w, int h) { return std::to_string(w) + " x " + std::to_string(h); }

std::vector<std::pair<int, int>> mode_sizes() {
    std::vector<std::pair<int, int>> v;
    for (auto& m : g_modes) if (std::find(v.begin(), v.end(), std::make_pair(m.w, m.h)) == v.end()) v.push_back({m.w, m.h});
    std::sort(v.begin(), v.end());
    return v;
}
std::vector<DisplayModeInfo> rates_for(int w, int h) {
    std::vector<DisplayModeInfo> v;
    for (auto& m : g_modes) if (m.w == w && m.h == h) {
        bool dup = false;
        for (auto& o : v) if ((long long)o.hz_num * m.hz_den == (long long)m.hz_num * o.hz_den) dup = true;
        if (!dup) v.push_back(m);
    }
    std::sort(v.begin(), v.end(), [](auto& a, auto& b) { return (double)a.hz_num / a.hz_den < (double)b.hz_num / b.hz_den; });
    return v;
}
std::vector<std::pair<int, int>> window_sizes() {
    int dw = 1920, dh = 1080; platform_desktop_size(&dw, &dh);
    std::vector<std::pair<int, int>> v;
    for (int k = 1; k <= 8; k++) if (640 * k / 1 <= dw && 480 * k <= dh) v.push_back({640 * k, 480 * k});
    for (auto s : {std::make_pair(960, 720), std::make_pair(1440, 1080)}) if (s.first <= dw && s.second <= dh) v.push_back(s);
    std::sort(v.begin(), v.end()); v.erase(std::unique(v.begin(), v.end()), v.end());
    if (std::find(v.begin(), v.end(), std::make_pair(P.win_w, P.win_h)) == v.end()) v.push_back({P.win_w, P.win_h});
    std::sort(v.begin(), v.end());
    return v;
}

void build_rows() {
    g_rows.clear();
    auto onoff = [] { return std::vector<std::string>{"Off", "On"}; };
    g_rows.push_back({"DISPLAY", {}, {}, {}, false, true});
    g_rows.push_back({"Display Mode",
        [] { std::vector<std::string> v{"Windowed", "Borderless Fullscreen"}; if (platform_exclusive_supported()) v.push_back("Exclusive Fullscreen"); return v; },
        [] { return P.display_mode; }, [](int i) { P.display_mode = i; }});
    if (P.display_mode == 2) {
        g_rows.push_back({"Resolution",
            [] { std::vector<std::string> v{"Desktop"}; for (auto s : mode_sizes()) v.push_back(res_str(s.first, s.second)); return v; },
            [] { auto s = mode_sizes(); for (size_t i = 0; i < s.size(); i++) if (s[i].first == P.fs_w && s[i].second == P.fs_h) return (int)i + 1; return 0; },
            [](int i) { auto s = mode_sizes(); if (i == 0 || i > (int)s.size()) { P.fs_w = P.fs_h = 0; } else { P.fs_w = s[i - 1].first; P.fs_h = s[i - 1].second; }
                        P.fs_hz_num = 0; P.fs_hz_den = 1; }});
        if (P.fs_w) g_rows.push_back({"Refresh Rate",
            [] { std::vector<std::string> v{"Highest"}; for (auto& m : rates_for(P.fs_w, P.fs_h)) { char b[32]; snprintf(b, sizeof b, "%.2f Hz", (double)m.hz_num / m.hz_den); v.push_back(b); } return v; },
            [] { auto r = rates_for(P.fs_w, P.fs_h); for (size_t i = 0; i < r.size(); i++) if (r[i].hz_num == P.fs_hz_num && r[i].hz_den == P.fs_hz_den) return (int)i + 1; return 0; },
            [](int i) { auto r = rates_for(P.fs_w, P.fs_h); if (i == 0 || i > (int)r.size()) { P.fs_hz_num = 0; P.fs_hz_den = 1; } else { P.fs_hz_num = r[i - 1].hz_num; P.fs_hz_den = r[i - 1].hz_den; } }});
    }
    if (P.display_mode == 0) g_rows.push_back({"Window Size",
        [] { std::vector<std::string> v; for (auto s : window_sizes()) v.push_back(res_str(s.first, s.second)); return v; },
        [] { auto s = window_sizes(); for (size_t i = 0; i < s.size(); i++) if (s[i].first == P.win_w && s[i].second == P.win_h) return (int)i; return 0; },
        [](int i) { auto s = window_sizes(); if (i >= 0 && i < (int)s.size()) { P.win_w = s[i].first; P.win_h = s[i].second; } }});
    g_rows.push_back({"VSync", onoff, [] { return P.vsync; }, [](int i) { P.vsync = i; }});
    g_rows.push_back({"Scaling", [] { return std::vector<std::string>{"Fit to screen (4:3)", "Integer (pixel-perfect)"}; },
                      [] { return P.scaling; }, [](int i) { P.scaling = i; }});
    g_rows.push_back({"Image Filter", [] { return std::vector<std::string>{"Sharp", "Smooth"}; }, [] { return P.filter; }, [](int i) { P.filter = i; }});
    g_rows.push_back({"Sharpening", [] { return std::vector<std::string>{"Off", "Low", "Medium", "High"}; }, [] { return P.sharpen; }, [](int i) { P.sharpen = i; }});
    g_rows.push_back({"GRAPHICS", {}, {}, {}, false, true});
    g_rows.push_back({"Renderer", [] { return std::vector<std::string>{"Direct3D 11 (GPU)", "Software (CPU)"}; },
                      [] { return P.renderer; }, [](int i) { P.renderer = i; }, true});
    // Internal resolution of the GPU renderer: the game is drawn at N times the PS2's 512x448
    // (not stretched). Auto follows the display resolution. Takes effect after a restart.
    g_rows.push_back({"Render Resolution",
        [] { return std::vector<std::string>{"Auto (match display)", "Native PS2 (512 x 448)", "Up to 2x (1024 x 896)", "Up to 3x (1536 x 1344)", "Up to 4x (2048 x 1792)"}; },
        [] { return P.render_scale; }, [](int i) { P.render_scale = i; }});
    // Bilinear texturing for 3D geometry (GPU renderer); sprites keep the game's filtering.
    g_rows.push_back({"Texture Filtering", [] { return std::vector<std::string>{"Original", "Smooth (bilinear)"}; },
                      [] { return P.tex_filter; }, [](int i) { P.tex_filter = i; }});
    g_rows.push_back({"Graphics Adapter",
        [] { std::vector<std::string> v{"Automatic"}; for (auto& a : g_adapters) v.push_back(a); return v; },
        [] { for (size_t i = 0; i < g_adapters.size(); i++) if (g_adapters[i] == P.adapter) return (int)i + 1; return 0; },
        [](int i) { P.adapter = (i <= 0 || i > (int)g_adapters.size()) ? std::string() : g_adapters[i - 1]; }, true});
    g_rows.push_back({"AUDIO", {}, {}, {}, false, true});
    g_rows.push_back({"Master Volume",
        [] { std::vector<std::string> v; for (int i = 0; i <= 100; i += 5) v.push_back(std::to_string(i) + "%"); return v; },
        [] { return P.volume / 5; }, [](int i) { P.volume = std::clamp(i * 5, 0, 100); }});
    g_rows.push_back({"INTERFACE", {}, {}, {}, false, true});
    g_rows.push_back({"Performance Overlay", onoff, [] { return P.perf_overlay; }, [](int i) { P.perf_overlay = i; }});
    // options registered by mods (mods/*.cpp); they take effect immediately
    auto mt = mods_toggles();
    if (!mt.empty()) g_rows.push_back({"MODS", {}, {}, {}, false, true});
    for (auto& t : mt) {
        bool* v = t.second;
        g_rows.push_back({t.first, onoff, [v] { return *v ? 1 : 0; }, [v](int i) { *v = i != 0; }});
    }
}

bool selectable(int r) { return r >= (int)g_rows.size() || !g_rows[r].section; }
void move_sel(int d) {
    int n = (int)g_rows.size() + 1;
    for (int k = 0; k < n; k++) { g_sel = (g_sel + d + n) % n; if (selectable(g_sel)) break; }
}
bool display_differs(const PcSettings& a, const PcSettings& b) {
    return a.display_mode != b.display_mode || a.fs_w != b.fs_w || a.fs_h != b.fs_h || a.fs_hz_num != b.fs_hz_num ||
           a.fs_hz_den != b.fs_hz_den || (a.display_mode == 0 && (a.win_w != b.win_w || a.win_h != b.win_h)) ||
           a.render_scale != b.render_scale;   // render resolution: applied at once, then Keep / Revert
}
void change(int row, int d) {
    if (row < 0 || row >= (int)g_rows.size() || g_rows[row].section) return;
    Item& it = g_rows[row];
    int n = (int)it.choices().size(); if (n <= 0) return;
    int i = std::clamp(it.get() + d, 0, n - 1);
    it.set(i);
    std::string label = it.label;
    build_rows();                                  // rows depend on the display mode / resolution
    for (size_t r = 0; r < g_rows.size(); r++) if (g_rows[r].label == label) g_sel = (int)r;
}
void apply() {
    PcSettings old = g_pc;
    bool restart = P.renderer != old.renderer || P.adapter != old.adapter;
    bool disp = display_differs(P, old);
    g_pc = P;
    gsgpu_set_texture_filter(g_pc.tex_filter);
    platform_apply_display();
    if (disp) {                                    // ask before keeping a risky display change
        g_confirm = true; g_confirm_btn = 0; g_revert = old;
        g_confirm_until = rt_time_us() + 15000000;
    } else settings_save();
    if (restart) overlay_notice("Renderer and graphics adapter changes apply after restarting the game", 6);
}
void confirm_result(bool keep) {
    g_confirm = false;
    if (keep) { settings_save(); return; }
    g_pc = g_revert; P = g_revert;
    gsgpu_set_texture_filter(g_pc.tex_filter);
    platform_apply_display();
    build_rows();
    overlay_notice("Display settings reverted", 3);
}
void press_button(int b) {
    switch (b) {
    case B_APPLY: apply(); break;
    case B_CANCEL: P = g_pc; build_rows(); break;
    case B_DEFAULTS: { PcSettings def; def.adapter = P.adapter; def.renderer = P.renderer; P = def; P.adapter = ""; P.renderer = 0; build_rows(); break; }
    case B_BACK: pcmenu_close(); break;
    case B_EXIT: platform_quit(); break;
    }
}
} // namespace

bool pcmenu_open() { return g_open; }
void pcmenu_show() {
    g_open = true; P = g_pc; g_sel = 1; g_btn = 0; g_confirm = false;
    g_modes = platform_fullscreen_modes();
    g_adapters = platform_adapters();
    build_rows();
}
void pcmenu_close() {
    if (g_confirm) confirm_result(false);
    g_open = false;
    settings_save();                               // keeps mod options changed in the menu
}
void pcmenu_tick() {
    if (g_confirm && rt_time_us() >= g_confirm_until) confirm_result(false);
}
void pcmenu_key(MenuKey k) {
    if (!g_open) return;
    if (g_confirm) {
        if (k == MK_LEFT || k == MK_RIGHT || k == MK_UP || k == MK_DOWN) g_confirm_btn ^= 1;
        else if (k == MK_OK) confirm_result(g_confirm_btn == 0);
        else if (k == MK_BACK) confirm_result(false);
        return;
    }
    bool on_buttons = g_sel >= (int)g_rows.size();
    switch (k) {
    case MK_UP: move_sel(-1); break;
    case MK_DOWN: move_sel(1); break;
    case MK_LEFT: if (on_buttons) g_btn = (g_btn + B_COUNT - 1) % B_COUNT; else change(g_sel, -1); break;
    case MK_RIGHT: if (on_buttons) g_btn = (g_btn + 1) % B_COUNT; else change(g_sel, 1); break;
    case MK_OK: if (on_buttons) press_button(g_btn); else { g_sel = (int)g_rows.size(); g_btn = B_APPLY; } break;
    case MK_BACK: pcmenu_close(); break;
    }
}
void pcmenu_mouse(int x, int y, bool click, int wheel) {
    if (!g_open) return;
    for (const Hit& h : g_hits) {
        if (x < h.x || y < h.y || x >= h.x + h.w || y >= h.y + h.h) continue;
        if (g_confirm) { if (h.btn >= 100) { g_confirm_btn = h.btn - 100; if (click) confirm_result(g_confirm_btn == 0); } return; }
        if (h.btn >= 0) { g_sel = (int)g_rows.size(); g_btn = h.btn; if (click) press_button(h.btn); return; }
        g_sel = h.row;
        if (click) change(h.row, x < h.mid ? -1 : 1);   // left of the value's centre (the ‹ arrow): previous, right (›): next
        if (wheel) change(h.row, wheel > 0 ? 1 : -1);
        return;
    }
}

void pcmenu_draw(int cw, int ch) {
    g_hits.clear();
    const u32 bone = 0xFFD2DCE6u, dim = 0xFF8C96A0u, crimson = 0xFF1E1EA8u, dark_red = 0xFF10106Eu, sel_bg = 0xC0141450u;
    ov_fill(0, 0, cw, ch, 0x8C000000u);                                   // dim the game behind the menu
    int px = std::max(14, ch / 38), row_h = px * 3 / 2;
    int rows = 0; for (auto& r : g_rows) rows += r.section ? 1 : 1;
    int pw = std::min(cw - 40, std::max(px * 30, cw * 11 / 20)), ph = row_h * (rows + 5) + px * 3;
    if (ph > ch - 20) { px = std::max(11, px * (ch - 20) / ph); row_h = px * 3 / 2; ph = row_h * (rows + 5) + px * 3; }
    int x0 = (cw - pw) / 2, y0 = std::max(10, (ch - ph) / 2);
    ov_fill(x0, y0, pw, ph, 0xEE06060Au);
    ov_frame(x0, y0, pw, ph, 2, dark_red);
    ov_frame(x0 + 5, y0 + 5, pw - 10, ph - 10, 1, 0x80101060u);
    int y = y0 + px;
    ov_text(x0, y, pw, row_h * 3 / 2, "PC SETTINGS", px * 3 / 2, OV_SERIF_BOLD, bone, OV_CENTER);
    y += row_h * 3 / 2;
    ov_fill(x0 + pw / 4, y, pw / 2, 1, crimson);
    y += px / 2;
    int lx = x0 + px * 2, vx = x0 + pw / 2, vw = pw / 2 - px * 2;
    for (size_t r = 0; r < g_rows.size(); r++) {
        const Item& it = g_rows[r];
        if (it.section) {
            ov_text(lx - px, y, pw, row_h, it.label, px * 4 / 5, OV_SERIF_BOLD, 0xFF5050C0u, OV_LEFT, false);
            y += row_h; continue;
        }
        bool sel = (int)r == g_sel && !g_confirm;
        if (sel) ov_fill(x0 + px, y, pw - 2 * px, row_h, sel_bg);
        std::string lab = it.label + (it.restart ? "  *" : "");
        ov_text(lx, y, vx - lx, row_h, lab, px, OV_SERIF, sel ? 0xFFFFFFFFu : bone, OV_LEFT);
        auto ch_ = it.choices(); int i = it.get();
        std::string val = (i >= 0 && i < (int)ch_.size()) ? ch_[i] : "-";
        bool l = i > 0, rr = i + 1 < (int)ch_.size();
        std::string shown = std::string(l ? "\xE2\x80\xB9  " : "   ") + val + (rr ? "  \xE2\x80\xBA" : "   ");
        ov_text(vx, y, vw, row_h, shown, px, OV_SERIF, sel ? 0xFFFFFFFFu : dim, OV_RIGHT);
        {   // the value is right-aligned: split the click area at the centre of the drawn text
            int tw = ov_text_width(shown, px, OV_SERIF);
            Hit hit = {vx - px * 4, y, vw + px * 4, row_h, (int)r, -1};
            hit.mid = vx + vw - tw / 2;
            g_hits.push_back(hit);
        }
        y += row_h;
    }
    y += px / 2;
    // buttons
    int bpx = px * 9 / 10, gap = px;
    std::vector<int> bw; int total = 0;
    for (int b = 0; b < B_COUNT; b++) { bw.push_back(ov_text_width(k_buttons[b], bpx, OV_SERIF_BOLD) + bpx * 2); total += bw.back(); }
    total += gap * (B_COUNT - 1);
    if (total > pw - 2 * px) { bpx = bpx * (pw - 2 * px) / total; total = pw - 2 * px; for (int b = 0; b < B_COUNT; b++) bw[b] = ov_text_width(k_buttons[b], bpx, OV_SERIF_BOLD) + bpx * 2; }
    int bx = x0 + (pw - total) / 2;
    for (int b = 0; b < B_COUNT; b++) {
        bool sel = g_sel >= (int)g_rows.size() && g_btn == b && !g_confirm;
        ov_fill(bx, y, bw[b], row_h, sel ? 0xF02020A0u : 0xC0141420u);
        ov_frame(bx, y, bw[b], row_h, 1, sel ? 0xFF6060E0u : dark_red);
        ov_text(bx, y, bw[b], row_h, k_buttons[b], bpx, OV_SERIF_BOLD, sel ? 0xFFFFFFFFu : bone, OV_CENTER, false);
        g_hits.push_back({bx, y, bw[b], row_h, -1, b});
        bx += bw[b] + gap;
    }
    y += row_h + px / 2;
    ov_text(x0, y, pw, row_h, "Up/Down select    Left/Right change    Enter / A confirm    Esc / B back    * applies after restart",
            std::max(10, px * 2 / 3), OV_SANS, dim, OV_CENTER, false);
    if (g_confirm) {
        int cwid = std::min(cw - 40, px * 26), chh = row_h * 5;
        int cx = (cw - cwid) / 2, cy = (ch - chh) / 2;
        ov_fill(cx, cy, cwid, chh, 0xF8040406u);
        ov_frame(cx, cy, cwid, chh, 2, crimson);
        int left = (int)((g_confirm_until - std::min(g_confirm_until, rt_time_us())) / 1000000) + 1;
        ov_text(cx, cy + row_h / 2, cwid, row_h, "Keep these display settings?", px, OV_SERIF_BOLD, bone, OV_CENTER);
        ov_text(cx, cy + row_h * 3 / 2, cwid, row_h, "Reverting in " + std::to_string(left) + " seconds", px * 4 / 5, OV_SERIF, dim, OV_CENTER);
        const char* lab[2] = {"KEEP", "REVERT"};
        int bwid = px * 7;
        for (int b = 0; b < 2; b++) {
            int bx2 = cx + cwid / 2 + (b == 0 ? -bwid - px / 2 : px / 2), by = cy + row_h * 3;
            bool sel = g_confirm_btn == b;
            ov_fill(bx2, by, bwid, row_h, sel ? 0xF02020A0u : 0xC0141420u);
            ov_frame(bx2, by, bwid, row_h, 1, sel ? 0xFF6060E0u : dark_red);
            ov_text(bx2, by, bwid, row_h, lab[b], px * 9 / 10, OV_SERIF_BOLD, sel ? 0xFFFFFFFFu : bone, OV_CENTER, false);
            g_hits.push_back({bx2, by, bwid, row_h, -1, 100 + b});
        }
    }
}
