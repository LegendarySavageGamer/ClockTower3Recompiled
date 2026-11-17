// Platform layer: window + keyboard on Windows (plain Win32/GDI, no extra libraries),
// headless elsewhere. Also writes optional PNG frame dumps for debugging.
#include "runtime.h"
#include <cstring>
#include <vector>
#include <string>
#include <cstdio>
#include <filesystem>
#include <algorithm>
#include <cstdlib>
#include "settings.h"
#include "overlay.h"

extern u16 g_pad_buttons;     // hle_iop.cpp, active-low DualShock bits
extern u8  g_pad_axes[4];

// ------------------------------------------------------------------ PNG writer (uncompressed deflate)
static u32 crc_table[256];
static u32 crc32_buf(u32 crc, const u8* p, size_t n) {
    if (!crc_table[1]) for (u32 i = 0; i < 256; i++) { u32 c = i; for (int k = 0; k < 8; k++) c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1; crc_table[i] = c; }
    crc = ~crc; for (size_t i = 0; i < n; i++) crc = crc_table[(crc ^ p[i]) & 255] ^ (crc >> 8); return ~crc;
}
static void be32(std::vector<u8>& v, u32 x) { v.push_back(x >> 24); v.push_back(x >> 16); v.push_back(x >> 8); v.push_back((u8)x); }
static void chunk(std::vector<u8>& out, const char* type, const std::vector<u8>& data) {
    be32(out, (u32)data.size());
    std::vector<u8> td(type, type + 4); td.insert(td.end(), data.begin(), data.end());
    out.insert(out.end(), td.begin(), td.end());
    be32(out, crc32_buf(0, td.data(), td.size()));
}
static bool write_png(const std::string& path, const u32* rgba, int w, int h) {
    std::vector<u8> raw; raw.reserve((size_t)(w * 3 + 1) * h);
    for (int y = 0; y < h; y++) {
        raw.push_back(0);
        for (int x = 0; x < w; x++) { u32 c = rgba[(size_t)y * w + x]; raw.push_back(c & 255); raw.push_back((c >> 8) & 255); raw.push_back((c >> 16) & 255); }
    }
    std::vector<u8> z = {0x78, 0x01};
    size_t pos = 0;
    while (pos < raw.size()) {
        size_t n = std::min<size_t>(65535, raw.size() - pos);
        z.push_back(pos + n == raw.size() ? 1 : 0);
        z.push_back(n & 255); z.push_back(n >> 8); z.push_back(~n & 255); z.push_back((~n >> 8) & 255);
        z.insert(z.end(), raw.begin() + pos, raw.begin() + pos + n);
        pos += n;
    }
    u32 a = 1, b = 0; for (u8 c : raw) { a = (a + c) % 65521; b = (b + a) % 65521; }
    be32(z, (b << 16) | a);
    std::vector<u8> png = {0x89, 'P', 'N', 'G', 13, 10, 26, 10};
    std::vector<u8> ihdr; be32(ihdr, w); be32(ihdr, h); ihdr.push_back(8); ihdr.push_back(2); ihdr.push_back(0); ihdr.push_back(0); ihdr.push_back(0);
    chunk(png, "IHDR", ihdr); chunk(png, "IDAT", z); chunk(png, "IEND", {});
    FILE* f = fopen(path.c_str(), "wb"); if (!f) return false;
    fwrite(png.data(), 1, png.size(), f); fclose(f); return true;
}

void png_write(const char* path, const u32* rgba, int w, int h) { write_png(path, rgba, w, h); }

void frame_dump(const u32* rgba, int w, int h) {
    if (g_cfg.dump_every <= 0 || (g_frame_count % g_cfg.dump_every) != 0) return;
    std::filesystem::create_directories(g_cfg.dump_dir);
    char name[64]; snprintf(name, sizeof name, "/frame_%06u.png", g_frame_count);
    write_png(g_cfg.dump_dir + name, rgba, w, h);
}

// ------------------------------------------------------------------ window
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <mmsystem.h>   // timeBeginPeriod
#include <dxgi.h>
#include "settings.h"
#include "overlay.h"
#include "gsgpu.h"
#include "ct3_version.h"

#ifdef CT3_HAVE_SDL
#define SDL_MAIN_HANDLED
#include <SDL.h>
// Game controllers through SDL2: Xbox (XInput), PlayStation, Switch Pro and most others.
// Buttons are mapped by position, so the bottom face button is always Cross.
static std::vector<SDL_GameController*> g_pads;
static void sdl_init() {
    SDL_SetMainReady();
    SDL_SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");    // our window is not an SDL window
    SDL_SetHint(SDL_HINT_GAMECONTROLLER_USE_BUTTON_LABELS, "0");    // positional layout (Nintendo pads)
    if (SDL_Init(SDL_INIT_GAMECONTROLLER | SDL_INIT_EVENTS) != 0) { LOG("SDL init failed: %s", SDL_GetError()); return; }
    for (int i = 0; i < SDL_NumJoysticks(); i++)
        if (SDL_IsGameController(i)) if (SDL_GameController* gc = SDL_GameControllerOpen(i)) {
            g_pads.push_back(gc); LOG("controller: %s", SDL_GameControllerName(gc));
        }
}
static void sdl_poll(u16& b, u8 axes[4]) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        if (ev.type == SDL_CONTROLLERDEVICEADDED) {
            if (SDL_GameController* gc = SDL_GameControllerOpen(ev.cdevice.which)) {
                bool have = false; for (auto* p : g_pads) if (p == gc) have = true;
                if (!have) { g_pads.push_back(gc); LOG("controller connected: %s", SDL_GameControllerName(gc)); }
            }
        } else if (ev.type == SDL_CONTROLLERDEVICEREMOVED) {
            for (size_t i = 0; i < g_pads.size(); i++)
                if (SDL_JoystickInstanceID(SDL_GameControllerGetJoystick(g_pads[i])) == ev.cdevice.which) {
                    SDL_GameControllerClose(g_pads[i]); g_pads.erase(g_pads.begin() + i); LOG("controller disconnected"); break;
                }
        }
    }
    for (auto* gc : g_pads) {
        auto btn = [&](SDL_GameControllerButton x) { return SDL_GameControllerGetButton(gc, x) != 0; };
        auto ax = [&](SDL_GameControllerAxis x) { return (int)SDL_GameControllerGetAxis(gc, x); };
        if (btn(SDL_CONTROLLER_BUTTON_BACK))          b |= 1 << 0;   // SELECT
        if (btn(SDL_CONTROLLER_BUTTON_LEFTSTICK))     b |= 1 << 1;   // L3
        if (btn(SDL_CONTROLLER_BUTTON_RIGHTSTICK))    b |= 1 << 2;   // R3
        if (btn(SDL_CONTROLLER_BUTTON_START))         b |= 1 << 3;   // START
        if (btn(SDL_CONTROLLER_BUTTON_DPAD_UP))       b |= 1 << 4;
        if (btn(SDL_CONTROLLER_BUTTON_DPAD_RIGHT))    b |= 1 << 5;
        if (btn(SDL_CONTROLLER_BUTTON_DPAD_DOWN))     b |= 1 << 6;
        if (btn(SDL_CONTROLLER_BUTTON_DPAD_LEFT))     b |= 1 << 7;
        if (ax(SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 16000)  b |= 1 << 8;   // L2
        if (ax(SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 16000) b |= 1 << 9;   // R2
        if (btn(SDL_CONTROLLER_BUTTON_LEFTSHOULDER))  b |= 1 << 10;  // L1
        if (btn(SDL_CONTROLLER_BUTTON_RIGHTSHOULDER)) b |= 1 << 11;  // R1
        if (btn(SDL_CONTROLLER_BUTTON_Y))             b |= 1 << 12;  // TRIANGLE (top)
        if (btn(SDL_CONTROLLER_BUTTON_B))             b |= 1 << 13;  // CIRCLE (right)
        if (btn(SDL_CONTROLLER_BUTTON_A))             b |= 1 << 14;  // CROSS (bottom)
        if (btn(SDL_CONTROLLER_BUTTON_X))             b |= 1 << 15;  // SQUARE (left)
        auto stick = [](int v) { return (u8)std::min(255, std::max(0, (v + 32768) >> 8)); };
        int lx = ax(SDL_CONTROLLER_AXIS_LEFTX), ly = ax(SDL_CONTROLLER_AXIS_LEFTY);
        int rx = ax(SDL_CONTROLLER_AXIS_RIGHTX), ry = ax(SDL_CONTROLLER_AXIS_RIGHTY);
        const int dead = 8000;
        if (std::abs(rx) > dead || std::abs(ry) > dead) { axes[0] = stick(rx); axes[1] = stick(ry); }
        if (std::abs(lx) > dead || std::abs(ly) > dead) { axes[2] = stick(lx); axes[3] = stick(ly); }
    }
}
#endif

#ifdef CT3_HAVE_SDL
// Sound output: 48 kHz stereo from the emulated SPU2, queued to the default audio device.
static SDL_AudioDeviceID g_audio = 0;
void audio_push(const s16* p, u32 frames) {
    static bool tried = false;
    if (!g_audio) {
        if (tried) return;
        tried = true;
        if (SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) { LOG("audio: SDL audio init failed: %s", SDL_GetError()); return; }
        SDL_AudioSpec want = {}, have = {};
        want.freq = 48000; want.format = AUDIO_S16SYS; want.channels = 2; want.samples = 1024;
        g_audio = SDL_OpenAudioDevice(nullptr, 0, &want, &have, 0);
        if (!g_audio) { LOG("audio: cannot open the audio device: %s", SDL_GetError()); return; }
        SDL_PauseAudioDevice(g_audio, 0);
        LOG("audio: %s, 48000 Hz stereo", SDL_GetAudioDeviceName(0, 0) ? SDL_GetAudioDeviceName(0, 0) : "default device");
    }
    // diagnostics: report output problems (crackling) every 10 s
    static u32 drops = 0, starves = 0; static u64 last = 0;
    u32 queued = SDL_GetQueuedAudioSize(g_audio);
    u64 now = rt_time_us();
    if (now - last > 10000000) {
        if (last && (drops || starves)) LOG("audio: %u dropped and %u starved buffers in the last 10 s", drops, starves);
        drops = starves = 0; last = now;
    }
    if (queued > 48000 * 4 / 4) { drops++; return; }   // more than 250 ms queued: we are ahead, drop
    if (queued == 0) starves++;                        // the device ran dry before this buffer
    if (g_pc.volume >= 100) { SDL_QueueAudio(g_audio, p, frames * 4); return; }
    static std::vector<s16> scaled;                    // PC setting: master volume
    scaled.resize((size_t)frames * 2);
    int vol = g_pc.volume * 256 / 100;
    for (size_t i = 0; i < scaled.size(); i++) scaled[i] = (s16)((p[i] * vol) >> 8);
    SDL_QueueAudio(g_audio, scaled.data(), frames * 4);
}
#else
void audio_push(const s16*, u32) {}
#endif

static HWND g_hwnd = nullptr;
static BITMAPINFO g_bmi;
static std::vector<u32> g_bgra;
static std::vector<u32> g_last_frame; static int g_last_w = 0, g_last_h = 0;   // for redraws while paused
static bool g_quitting = false;
static const DWORD WINDOWED_STYLE = WS_OVERLAPPEDWINDOW | WS_VISIBLE;

static void menu_toggle() { if (pcmenu_open()) pcmenu_close(); else pcmenu_show(); }

static LRESULT CALLBACK wndproc(HWND h, UINT m, WPARAM w, LPARAM l) {
    switch (m) {
    case WM_CLOSE: platform_quit(); return 0;
    case WM_SYSKEYDOWN:
        if (w == VK_RETURN && (l & (1 << 29))) {          // Alt+Enter: windowed <-> borderless fullscreen
            g_pc.display_mode = g_pc.display_mode == 0 ? 1 : 0;
            platform_apply_display(); settings_save();
            return 0;
        }
        if (w == VK_F4) { platform_quit(); return 0; }
        break;
    case WM_KEYDOWN:
        if (w == VK_ESCAPE || w == VK_F1) {                // PC SETTINGS (Esc closes it again)
            if (pcmenu_open() && w == VK_ESCAPE) pcmenu_key(MK_BACK); else menu_toggle();
            return 0;
        }
        if (w == VK_F9) { void gs_request_capture(); gs_request_capture(); return 0; }   // frame capture (bug reports)
        if (w == VK_F11) { g_pc.display_mode = g_pc.display_mode == 0 ? 1 : 0; platform_apply_display(); settings_save(); return 0; }
        if (pcmenu_open()) {
            switch (w) {
            case VK_UP: pcmenu_key(MK_UP); break;
            case VK_DOWN: pcmenu_key(MK_DOWN); break;
            case VK_LEFT: pcmenu_key(MK_LEFT); break;
            case VK_RIGHT: pcmenu_key(MK_RIGHT); break;
            case VK_RETURN: case VK_SPACE: case 'Z': pcmenu_key(MK_OK); break;
            case VK_BACK: case 'X': pcmenu_key(MK_BACK); break;
            }
        }
        return 0;
    case WM_MOUSEMOVE: if (pcmenu_open()) pcmenu_mouse((short)LOWORD(l), (short)HIWORD(l), false, 0); return 0;
    case WM_LBUTTONDOWN: if (pcmenu_open()) pcmenu_mouse((short)LOWORD(l), (short)HIWORD(l), true, 0); return 0;
    case WM_MOUSEWHEEL:
        if (pcmenu_open()) { POINT pt = {(short)LOWORD(l), (short)HIWORD(l)}; ScreenToClient(h, &pt); pcmenu_mouse(pt.x, pt.y, false, GET_WHEEL_DELTA_WPARAM(w)); }
        return 0;
    case WM_ACTIVATEAPP:
        if (GpuBackend* b = gsgpu_backend()) b->focus_changed(w != 0);
        return 0;
    case WM_SIZE:                                          // remember the size the player dragged the window to
        if (g_pc.display_mode == 0 && w == SIZE_RESTORED && !g_quitting) {
            int cw = LOWORD(l), ch = HIWORD(l);
            if (cw >= 320 && ch >= 240) { g_pc.win_w = cw; g_pc.win_h = ch; }
        }
        break;
    case WM_DPICHANGED: {                                  // moved to a monitor with another scale
        RECT* r = (RECT*)l;
        SetWindowPos(h, nullptr, r->left, r->top, r->right - r->left, r->bottom - r->top, SWP_NOZORDER | SWP_NOACTIVATE);
        return 0; }
    }
    return DefWindowProc(h, m, w, l);
}

// Per-monitor DPI awareness: window sizes are real pixels and the overlay text stays sharp.
static void enable_dpi_awareness() {
    if (HMODULE u = GetModuleHandleA("user32.dll")) {
        typedef BOOL(WINAPI* Fn)(HANDLE);
        if (Fn f = (Fn)(void*)GetProcAddress(u, "SetProcessDpiAwarenessContext")) { if (f((HANDLE)-4)) return; }   // PER_MONITOR_AWARE_V2
        typedef BOOL(WINAPI* Fn2)();
        if (Fn2 f2 = (Fn2)(void*)GetProcAddress(u, "SetProcessDPIAware")) f2();
    }
}

void platform_init() {
    timeBeginPeriod(1);   // 1 ms Sleep() granularity, needed for steady frame pacing
    enable_dpi_awareness();
    settings_load();
    if (!getenv("CT3_RENDERER") && g_pc.renderer == 1) _putenv_s("CT3_RENDERER", "software");
    {   // internal resolution of the GPU renderer (fixed for the session: memory and shaders depend on it)
        int s = g_pc.render_scale;
        if (s <= 0) {                              // auto: as many times 448 lines as the output has
            int oh = g_pc.win_h;
            if (g_pc.display_mode == 2 && g_pc.fs_h) oh = g_pc.fs_h;
            else if (g_pc.display_mode != 0) { oh = GetSystemMetrics(SM_CYSCREEN); }
            // nearest multiple: 960/1080 lines -> 2x, 1440 -> 3x, 2160 -> 4x. Higher output
            // resolutions are drawn with more real detail (cost grows with the square: the GS
            // is drawn by compute shaders, so 3x / 4x is 9x / 16x the raster work)
            // the display's resolution; dynamic resolution lowers it whenever the GPU cannot keep
            // up, so the game's speed never depends on it
            s = std::max(1, std::min(4, (oh + 224) / 448));
        }
        if (!getenv("CT3_HD_SCALE")) { char b[8]; snprintf(b, sizeof b, "%d", s); _putenv_s("CT3_HD_SCALE", b); }
        void gsgpu_set_texture_filter(int); gsgpu_set_texture_filter(g_pc.tex_filter);
    }
    WNDCLASSA wc = {};
    wc.lpfnWndProc = wndproc; wc.hInstance = GetModuleHandle(nullptr);
    wc.lpszClassName = "CT3Window"; wc.hCursor = LoadCursor(nullptr, IDC_ARROW);
    wc.hbrBackground = (HBRUSH)GetStockObject(BLACK_BRUSH);
    wc.hIcon = LoadIconA(GetModuleHandle(nullptr), MAKEINTRESOURCEA(1));   // the Clock Tower 3 logo
    if (!wc.hIcon) wc.hIcon = LoadIcon(nullptr, IDI_APPLICATION);
    RegisterClassA(&wc);
    if (g_cfg.scale > 0) { g_pc.win_w = 640 * g_cfg.scale; g_pc.win_h = 480 * g_cfg.scale; }
    RECT r = {0, 0, g_pc.win_w, g_pc.win_h};
    AdjustWindowRect(&r, WINDOWED_STYLE, FALSE);
    g_hwnd = CreateWindowA("CT3Window", CT3_TITLE " - " CT3_CREDIT, WINDOWED_STYLE,
                           CW_USEDEFAULT, CW_USEDEFAULT, r.right - r.left, r.bottom - r.top, nullptr, nullptr, wc.hInstance, nullptr);
    if (g_hwnd) {   // title bar / taskbar icons at their proper sizes
        HANDLE big = LoadImageA(wc.hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON, GetSystemMetrics(SM_CXICON), GetSystemMetrics(SM_CYICON), 0);
        HANDLE sm = LoadImageA(wc.hInstance, MAKEINTRESOURCEA(1), IMAGE_ICON, GetSystemMetrics(SM_CXSMICON), GetSystemMetrics(SM_CYSMICON), 0);
        if (big) SendMessageA(g_hwnd, WM_SETICON, ICON_BIG, (LPARAM)big);
        if (sm) SendMessageA(g_hwnd, WM_SETICON, ICON_SMALL, (LPARAM)sm);
    }
#ifdef CT3_HAVE_SDL
    sdl_init();
#endif
}

void platform_post_init() {
    platform_apply_display();
    if (settings_safe_mode()) LOG("settings: started in safe mode");
}

// ---- display configuration (PC SETTINGS)
static HMONITOR window_monitor() { return MonitorFromWindow(g_hwnd, MONITOR_DEFAULTTONEAREST); }
void platform_desktop_size(int* w, int* h) {
    MONITORINFO mi = {sizeof mi};
    if (g_hwnd && GetMonitorInfo(window_monitor(), &mi)) { *w = mi.rcWork.right - mi.rcWork.left; *h = mi.rcWork.bottom - mi.rcWork.top; }
}
bool platform_exclusive_supported() { return gsgpu_presents(); }

std::vector<std::string> platform_adapters() {
    std::vector<std::string> v;
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) return v;
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        DXGI_ADAPTER_DESC1 d; a->GetDesc1(&d);
        if (!(d.Flags & DXGI_ADAPTER_FLAG_SOFTWARE)) {     // skip the Basic Render Driver
            char nm[128]; WideCharToMultiByte(CP_UTF8, 0, d.Description, -1, nm, sizeof nm, nullptr, nullptr);
            if (std::find(v.begin(), v.end(), std::string(nm)) == v.end()) v.push_back(nm);
        }
        a->Release();
    }
    f->Release();
    return v;
}

// Display modes of the monitor the window is on (as reported by the graphics driver).
std::vector<DisplayModeInfo> platform_fullscreen_modes() {
    std::vector<DisplayModeInfo> v;
    IDXGIFactory1* f = nullptr;
    if (FAILED(CreateDXGIFactory1(__uuidof(IDXGIFactory1), (void**)&f))) return v;
    HMONITOR mon = window_monitor();
    IDXGIAdapter1* a = nullptr;
    for (UINT i = 0; v.empty() && f->EnumAdapters1(i, &a) != DXGI_ERROR_NOT_FOUND; i++) {
        IDXGIOutput* o = nullptr;
        for (UINT j = 0; a->EnumOutputs(j, &o) != DXGI_ERROR_NOT_FOUND; j++) {
            DXGI_OUTPUT_DESC od; o->GetDesc(&od);
            if (od.Monitor == mon) {
                UINT n = 0;
                o->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, nullptr);
                std::vector<DXGI_MODE_DESC> modes(n);
                if (n && SUCCEEDED(o->GetDisplayModeList(DXGI_FORMAT_R8G8B8A8_UNORM, 0, &n, modes.data())))
                    for (auto& m : modes)
                        if (m.Width >= 640 && m.Height >= 480 && m.Scaling != DXGI_MODE_SCALING_CENTERED)
                            v.push_back({(int)m.Width, (int)m.Height, (int)m.RefreshRate.Numerator, (int)std::max(1u, m.RefreshRate.Denominator)});
            }
            o->Release();
        }
        a->Release();
    }
    f->Release();
    return v;
}

void platform_apply_display() {
    if (!g_hwnd) return;
    GpuBackend* b = gsgpu_backend();
    if (b) {
        b->set_present(g_pc.vsync != 0, g_pc.filter, g_pc.scaling);
        b->set_sharpen(g_pc.sharpen);
        if (g_pc.display_mode != 2) b->set_fullscreen(false, 0, 0, 0, 0);
    }
    MONITORINFO mi = {sizeof mi}; GetMonitorInfo(window_monitor(), &mi);
    if (g_pc.display_mode == 0) {                          // windowed, centred on the current monitor
        RECT r = {0, 0, g_pc.win_w, g_pc.win_h};
        AdjustWindowRect(&r, WINDOWED_STYLE, FALSE);
        int ww = r.right - r.left, wh = r.bottom - r.top;
        int x = mi.rcWork.left + std::max(0L, (mi.rcWork.right - mi.rcWork.left - ww) / 2);
        int y = mi.rcWork.top + std::max(0L, (mi.rcWork.bottom - mi.rcWork.top - wh) / 2);
        SetWindowLongPtr(g_hwnd, GWL_STYLE, WINDOWED_STYLE);
        SetWindowPos(g_hwnd, HWND_NOTOPMOST, x, y, ww, wh, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
    } else {                                               // borderless (also the base for exclusive)
        SetWindowLongPtr(g_hwnd, GWL_STYLE, WS_POPUP | WS_VISIBLE);
        SetWindowPos(g_hwnd, HWND_TOP, mi.rcMonitor.left, mi.rcMonitor.top, mi.rcMonitor.right - mi.rcMonitor.left,
                     mi.rcMonitor.bottom - mi.rcMonitor.top, SWP_FRAMECHANGED | SWP_SHOWWINDOW);
        if (g_pc.display_mode == 2) {
            if (!b || !b->set_fullscreen(true, g_pc.fs_w, g_pc.fs_h, g_pc.fs_hz_num, g_pc.fs_hz_den)) {
                g_pc.display_mode = 1;                     // fall back to borderless
                overlay_notice("Exclusive fullscreen is not available - using borderless fullscreen", 5);
            }
        }
    }
    if (b) {   // render resolution, applied at once (Auto: as many times 448 lines as the screen now has)
        int s = g_pc.render_scale;
        if (s <= 0) {
            RECT rc; GetClientRect(g_hwnd, &rc);
            s = std::max(1, std::min(4, (int)((rc.bottom - rc.top) + 224) / 448));
        }
        b->set_render_scale(s);
    }
}

void platform_quit() {
    g_quitting = true;
    if (GpuBackend* b = gsgpu_backend()) b->set_fullscreen(false, 0, 0, 0, 0);
    settings_mark_running();     // a normal exit is not a failed start
    settings_save();
    ExitProcess(0);
}

static bool key(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }

static void poll_input() {
    bool fg = GetForegroundWindow() == g_hwnd;
    u16 b = 0;
    if (fg) {
        if (key(VK_BACK))   b |= 1 << 0;   // SELECT
        if (key(VK_RETURN)) b |= 1 << 3;   // START
        if (key(VK_UP))     b |= 1 << 4;
        if (key(VK_RIGHT))  b |= 1 << 5;
        if (key(VK_DOWN))   b |= 1 << 6;
        if (key(VK_LEFT))   b |= 1 << 7;
        if (key('1'))       b |= 1 << 8;   // L2
        if (key('3'))       b |= 1 << 9;   // R2
        if (key('Q'))       b |= 1 << 10;  // L1
        if (key('E'))       b |= 1 << 11;  // R1
        if (key('S'))       b |= 1 << 12;  // TRIANGLE
        if (key('X'))       b |= 1 << 13;  // CIRCLE
        if (key('Z') || key(VK_SPACE)) b |= 1 << 14;  // CROSS
        if (key('A'))       b |= 1 << 15;  // SQUARE
    }
    // left stick on I/J/K/L
    u8 axes[4] = {0x80, 0x80, 0x80, 0x80};
    if (fg) {
        axes[2] = key('J') ? 0x00 : key('L') ? 0xFF : 0x80;
        axes[3] = key('I') ? 0x00 : key('K') ? 0xFF : 0x80;
    }
    u16 kb = b;
#ifdef CT3_HAVE_SDL
    sdl_poll(b, axes);
#endif
    // controller: SELECT + START together opens PC SETTINGS; in the menu the pad drives it
    u16 pad = (u16)(b & ~kb);
    static u16 prev = 0;
    u16 down = (u16)(pad & ~prev);
    prev = pad;
    if (fg && (pad & 0x0009) == 0x0009 && (down & 0x0009)) menu_toggle();
    else if (pcmenu_open()) {
        if (down & (1 << 4)) pcmenu_key(MK_UP);
        if (down & (1 << 6)) pcmenu_key(MK_DOWN);
        if (down & (1 << 7)) pcmenu_key(MK_LEFT);
        if (down & (1 << 5)) pcmenu_key(MK_RIGHT);
        if (down & (1 << 14)) pcmenu_key(MK_OK);
        if (down & ((1 << 13) | (1 << 3))) pcmenu_key(MK_BACK);
    }
    // the game sees an idle pad while the menu is open, and until the buttons that closed it
    // (START / Enter / A) have been released
    static bool hold = false;
    if (pcmenu_open()) hold = true;
    else if (hold && !b) hold = false;
    if (hold || !fg) b = 0;
    g_pad_buttons = (u16)~b;
    memcpy(g_pad_axes, axes, 4);
}

void* platform_hwnd() { return g_hwnd; }

// Software renderer: double-buffered GDI presentation (picture + overlay, no flicker).
static void gdi_present(const u32* rgba, int w, int h) {
    if (!rgba || w <= 0 || h <= 0) return;
    g_bgra.resize((size_t)w * h);
    for (size_t i = 0; i < g_bgra.size(); i++) { u32 c = rgba[i]; g_bgra[i] = ((c & 255) << 16) | (c & 0xFF00) | ((c >> 16) & 255); }
    memset(&g_bmi, 0, sizeof g_bmi);
    g_bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    g_bmi.bmiHeader.biWidth = w; g_bmi.bmiHeader.biHeight = -h;
    g_bmi.bmiHeader.biPlanes = 1; g_bmi.bmiHeader.biBitCount = 32; g_bmi.bmiHeader.biCompression = BI_RGB;
    RECT cr; GetClientRect(g_hwnd, &cr);
    int cw = cr.right, ch = cr.bottom;
    if (cw <= 0 || ch <= 0) return;
    int dw = cw, dh = cw * 3 / 4;                          // keep 4:3, letterbox the rest
    if (dh > ch) { dh = ch; dw = ch * 4 / 3; }
    if (g_pc.scaling == 1) { int k = ch / h; if (k >= 1) { dh = k * h; dw = dh * 4 / 3; if (dw > cw) { dw = cw; dh = cw * 3 / 4; } } }
    int dx = (cw - dw) / 2, dy = (ch - dh) / 2;
    HDC dc = GetDC(g_hwnd);
    static HDC mem = nullptr; static HBITMAP bmp = nullptr; static int bw = 0, bh = 0; static u32* bits = nullptr;
    if (!mem) mem = CreateCompatibleDC(dc);
    if (!bmp || bw != cw || bh != ch) {
        if (bmp) DeleteObject(bmp);
        BITMAPINFO bi = {}; bi.bmiHeader.biSize = sizeof bi.bmiHeader; bi.bmiHeader.biWidth = cw; bi.bmiHeader.biHeight = -ch;
        bi.bmiHeader.biPlanes = 1; bi.bmiHeader.biBitCount = 32; bi.bmiHeader.biCompression = BI_RGB;
        bmp = CreateDIBSection(dc, &bi, DIB_RGB_COLORS, (void**)&bits, nullptr, 0);
        SelectObject(mem, bmp); bw = cw; bh = ch;
    }
    PatBlt(mem, 0, 0, cw, ch, BLACKNESS);
    SetStretchBltMode(mem, g_pc.filter ? HALFTONE : COLORONCOLOR);
    StretchDIBits(mem, dx, dy, dw, dh, 0, 0, w, h, g_bgra.data(), &g_bmi, DIB_RGB_COLORS, SRCCOPY);
    GdiFlush();
    bool changed = false;
    if (const u32* ov = overlay_render(cw, ch, &changed)) {   // premultiplied RGBA over the BGRA picture
        for (size_t i = 0, n = (size_t)cw * ch; i < n; i++) {
            u32 o = ov[i], a = o >> 24;
            if (!a) continue;
            u32 d = bits[i], ia = 255 - a;
            u32 r = (o & 255) + (((d >> 16) & 255) * ia) / 255, g = ((o >> 8) & 255) + (((d >> 8) & 255) * ia) / 255,
                b = ((o >> 16) & 255) + ((d & 255) * ia) / 255;
            bits[i] = (r << 16) | (g << 8) | b;
        }
    }
    BitBlt(dc, 0, 0, cw, ch, mem, 0, 0, SRCCOPY);
    ReleaseDC(g_hwnd, dc);
}

void platform_present(const u32* rgba, int w, int h) {
    MSG msg;
    while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
    poll_input();
    if (!g_hwnd) return;
    GpuBackend* gb = gsgpu_backend();
    diag_frame(gb ? gb->last_gpu_ms() : -1.0);
    {   // the first few seconds of normal frames: the start-up succeeded (see settings_load)
        static int frames = 0;
        if (++frames == 300) settings_mark_running();
    }
    if (!gsgpu_presents()) {
        gdi_present(rgba, w, h);
        g_last_frame.assign(rgba, rgba + (size_t)w * h); g_last_w = w; g_last_h = h;
    }
    // PC SETTINGS open: the game is paused until it closes (the menu keeps redrawing).
    while (pcmenu_open() && !g_quitting) {
        while (PeekMessage(&msg, nullptr, 0, 0, PM_REMOVE)) { TranslateMessage(&msg); DispatchMessage(&msg); }
        poll_input();
        pcmenu_tick();
        if (gsgpu_presents()) { if (gb) gb->represent(); }
        else gdi_present(g_last_frame.data(), g_last_w, g_last_h);
        Sleep(10);
    }
}
#else
// Headless: CT3_WAV=<file> records the sound output for testing.
void audio_push(const s16* p, u32 frames) {
    static FILE* f = nullptr; static bool tried = false; static u32 total = 0;
    if (!f) {
        if (tried) return; tried = true;
        const char* path = getenv("CT3_WAV"); if (!path) return;
        f = fopen(path, "wb"); if (!f) return;
        u8 hdr[44] = {}; fwrite(hdr, 1, 44, f);
    }
    fwrite(p, 4, frames, f);
    total += frames * 4;
    // keep the header valid so the file can be read at any time
    long pos = ftell(f);
    auto put32 = [&](long at, u32 v) { fseek(f, at, SEEK_SET); fwrite(&v, 4, 1, f); };
    fseek(f, 0, SEEK_SET); fwrite("RIFF", 1, 4, f); put32(4, 36 + total); fseek(f, 8, SEEK_SET); fwrite("WAVEfmt ", 1, 8, f);
    u32 fmt[4] = {16, 0x00020001u, 48000, 48000 * 4}; fseek(f, 16, SEEK_SET); fwrite(fmt, 4, 4, f);
    u32 blk = 0x00100004u; fwrite(&blk, 4, 1, f); fwrite("data", 1, 4, f); put32(40, total);
    fseek(f, pos, SEEK_SET);
}
void platform_init() {}
void platform_post_init() {}
std::vector<std::string> platform_adapters() { return {}; }
std::vector<DisplayModeInfo> platform_fullscreen_modes() { return {}; }
void platform_desktop_size(int* w, int* h) { *w = 1920; *h = 1080; }
bool platform_exclusive_supported() { return false; }
void platform_apply_display() {}
void platform_quit() { exit(0); }
void platform_present(const u32*, int, int) {
    diag_frame(-1.0);
    // Headless testing aid: CT3_PRESS="300:start,900:cross,..." holds a button for 4 game
    // frames at each listed game frame (deterministic, unlike wall-clock timing).
    static const char* ps = getenv("CT3_PRESS");
    if (ps) {
        extern u64 g_game_frames;
        u16 b = 0;
        u8 ax[4] = {0x80, 0x80, 0x80, 0x80};
        for (const char* p = ps; *p;) {
            unsigned long f = strtoul(p, (char**)&p, 10);
            if (*p == ':') p++;
            const char* name = p; while (*p && *p != ',') p++;
            size_t len = (size_t)(p - name); if (*p == ',') p++;
            if (g_game_frames >= f && g_game_frames < f + 4) {
                if (!strncmp(name, "start", len)) b |= 1 << 3;
                else if (!strncmp(name, "cross", len)) b |= 1 << 14;
                else if (!strncmp(name, "circle", len)) b |= 1 << 13;
                else if (!strncmp(name, "up", len)) b |= 1 << 4;
                else if (!strncmp(name, "down", len)) b |= 1 << 6;
                else if (!strncmp(name, "lup", len)) ax[3] = 0x00;       // left stick
                else if (!strncmp(name, "ldown", len)) ax[3] = 0xFF;
                else if (!strncmp(name, "lleft", len)) ax[2] = 0x00;
                else if (!strncmp(name, "lright", len)) ax[2] = 0xFF;
            }
        }
        g_pad_buttons = (u16)~b;
        memcpy(g_pad_axes, ax, 4);
        return;
    }
    // CT3_AUTOPRESS=1 taps START / CROSS every 2 seconds.
    static const char* ap = getenv("CT3_AUTOPRESS");
    if (!ap) return;
    u32 f = g_frame_count % 120;
    u16 b = 0;
    if (f < 6) b = ((g_frame_count / 120) & 1) ? (1 << 14) : (1 << 3);
    g_pad_buttons = (u16)~b;
}
#endif
