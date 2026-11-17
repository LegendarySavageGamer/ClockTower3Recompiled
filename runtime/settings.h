// PC settings: persistent configuration (settings.ini) and the in-game PC SETTINGS menu.
#pragma once
#include <string>
#include <vector>

struct PcSettings {
    int renderer = 0;            // 0 Direct3D 11 (GPU), 1 software (CPU)            [restart]
    std::string adapter;         // graphics adapter name, "" = automatic             [restart]
    int display_mode = 0;        // 0 windowed, 1 borderless fullscreen, 2 exclusive fullscreen
    int fs_w = 0, fs_h = 0;      // exclusive fullscreen mode (0 = the desktop's mode)
    int fs_hz_num = 0, fs_hz_den = 1;
    int win_w = 1280, win_h = 960;   // windowed: client area size
    int vsync = 1;
    int filter = 1;              // 0 sharp (nearest), 1 smooth (bilinear)
    int scaling = 0;             // 0 fit 4:3, 1 integer multiples (pixel perfect)
    int volume = 100;            // 0..100
    int perf_overlay = 0;        // frame-time readout in the top-left corner
    int tex_filter = 0;          // 0 as the game draws it, 1 smooth (bilinear) textures on 3D geometry
    int sharpen = 0;             // presentation sharpening 0 off, 1 low, 2 medium, 3 high
    int render_scale = 0;        // internal resolution: 0 auto (from the output size), 1..4 = Nx  [restart]
    bool operator==(const PcSettings& o) const;
    bool operator!=(const PcSettings& o) const { return !(*this == o); }
};
extern PcSettings g_pc;

void settings_load();            // also detects a failed previous start (safe mode)
void settings_save();
std::string settings_dir();      // %APPDATA%\ClockTower3Recomp (Windows) or the working directory
bool settings_safe_mode();       // the previous start never got going: defaults are in use
void settings_mark_running();    // called once the game is presenting frames normally

// Information the menu needs from the display layer (platform.cpp / the D3D11 backend).
struct DisplayModeInfo { int w, h, hz_num, hz_den; };
std::vector<std::string> platform_adapters();          // hardware adapters (DXGI order)
std::vector<DisplayModeInfo> platform_fullscreen_modes(); // modes of the monitor showing the window
void platform_desktop_size(int* w, int* h);           // work area of that monitor
bool platform_exclusive_supported();                  // needs the Direct3D 11 renderer
void platform_apply_display();                         // window style/size, swap chain, vsync, filter
void platform_quit();                                  // save settings, leave fullscreen, exit

// PC SETTINGS menu (drawn by overlay.cpp, driven by platform.cpp's input).
enum MenuKey { MK_UP, MK_DOWN, MK_LEFT, MK_RIGHT, MK_OK, MK_BACK };
bool pcmenu_open();
void pcmenu_show();
void pcmenu_close();
void pcmenu_key(MenuKey k);
void pcmenu_mouse(int x, int y, bool click, int wheel);
void pcmenu_tick();                                    // timers (display-change confirmation)
void pcmenu_draw(int cw, int ch);                      // emits overlay drawing commands
