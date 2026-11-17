// Mod API implementation (see ct3_mod.h).
#include "ct3_mod.h"
#include "runtime.h"
#include "ee.h"
#include "overlay.h"
#include "settings.h"
#include <map>
#include <cstdarg>
#include <cstdio>
#include <algorithm>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#endif

#ifndef CT3_NO_SYMBOLS
struct Ct3Symbol { unsigned addr, size; unsigned char is_func; const char* name; };
extern const Ct3Symbol g_ct3_symbols[]; extern const unsigned g_ct3_symbol_count;
#endif

namespace {
struct ModInfo { const char* name; void (*init)(); };
std::vector<ModInfo>& mods() { static std::vector<ModInfo> v; return v; }
std::vector<std::function<void()>> g_frame_fns;
std::vector<std::function<void(int, int)>> g_scene_fns;
std::vector<std::string> g_lines, g_shown_lines;
bool g_panel = false;
int g_last_scene = -1;
u8 g_keys_prev[256], g_keys_now[256];

struct Toggle { std::string key, label; bool* value; };
std::vector<Toggle> g_toggles;
std::map<std::string, int> g_saved_options;   // mod.<key> values read from settings.ini

// host functions callable from the game at fake addresses 0x0FF00000 + 8*i
const u32 HOST_BASE = 0x0FF00000u;
std::vector<std::function<void(Ctx*)>> g_host_fns;
template <int I> void host_tramp(Ctx* c) { if (I < (int)g_host_fns.size()) g_host_fns[I](c); }
template <int... I> struct HostTable {
    static FuncEntry* make() { static FuncEntry t[] = {{HOST_BASE + 8u * I, host_tramp<I>, "mod host function"}...}; return t; }
};
template <int N, int... I> struct MakeTable : MakeTable<N - 1, N - 1, I...> {};
template <int... I> struct MakeTable<0, I...> : HostTable<I...> {};
const int MAX_HOST = 64;
FuncEntry* host_table() { static FuncEntry* t = MakeTable<MAX_HOST>::make(); return t; }

u32 sym_or_zero(const char* n) { return ct3::symbol(n); }
} // namespace

// ---- hooks used by the runtime
const FuncEntry* mod_host_lookup(u32 addr) {
    if (addr < HOST_BASE || addr >= HOST_BASE + 8u * MAX_HOST || (addr & 7)) return nullptr;
    u32 i = (addr - HOST_BASE) / 8;
    return i < g_host_fns.size() ? &host_table()[i] : nullptr;
}

void mods_init() {
    for (auto& m : mods()) { LOG("mod: %s", m.name); m.init(); }
    if (!mods().empty()) LOG("mods: %zu loaded", mods().size());
}

// Called once per game frame on the game thread (from the main loop's vsync wait).
void mods_frame() {
#ifdef _WIN32
    HWND fg = GetForegroundWindow(); void* platform_hwnd();
    bool focus = fg == (HWND)platform_hwnd();
    memcpy(g_keys_prev, g_keys_now, sizeof g_keys_now);
    for (int k = 1; k < 256; k++) g_keys_now[k] = focus && (GetAsyncKeyState(k) & 0x8000) ? 1 : 0;
    if (g_keys_now[VK_F2] && !g_keys_prev[VK_F2]) g_panel = !g_panel;
#endif
    if (u32 a = sym_or_zero("idCurrentScene")) {
        int s = ct3::get<s32>(a);
        if (g_last_scene != -1 && s != g_last_scene) for (auto& f : g_scene_fns) f(g_last_scene, s);
        g_last_scene = s;
    }
    g_lines.clear();
    for (auto& f : g_frame_fns) f();
    g_shown_lines = g_lines;
}

// F2 debug panel: drawn by the overlay (top-right corner).
void mods_draw_panel(int cw, int ch) {
    if (!g_panel) return;
    int px = std::max(12, ch / 64), lh = px + px / 3, m = std::max(6, ch / 120);
    int w = 0;
    for (auto& l : g_shown_lines) w = std::max(w, ov_text_width(l, px, OV_SANS));
    std::string title = "DEBUG (F2)";
    w = std::max(w, ov_text_width(title, px, OV_SANS)) + px * 2;
    int h = lh * ((int)g_shown_lines.size() + 1) + px;
    int x = cw - w - m, y = m;
    ov_fill(x, y, w, h, 0xB0000000u);
    ov_frame(x, y, w, h, 1, 0xFF303080u);
    ov_text(x + px, y + px / 2, w - px * 2, lh, title, px, OV_SANS, 0xFF8080E0u, OV_LEFT, false);
    for (size_t i = 0; i < g_shown_lines.size(); i++)
        ov_text(x + px, y + px / 2 + lh * (int)(i + 1), w - px * 2, lh, g_shown_lines[i], px, OV_SANS, 0xFFE0E0E0u, OV_LEFT, false);
}

// MODS section of PC SETTINGS
std::vector<std::pair<std::string, bool*>> mods_toggles() {
    std::vector<std::pair<std::string, bool*>> v;
    for (auto& t : g_toggles) v.push_back({t.label, t.value});
    return v;
}
void mods_save_options(FILE* f) {
    for (auto& t : g_toggles) fprintf(f, "mod.%s=%d\n", t.key.c_str(), *t.value ? 1 : 0);
}
void mods_load_option(const std::string& key, int value) { g_saved_options[key] = value; }

// ------------------------------------------------------------------ public API
namespace ct3 {
ModRegistrar::ModRegistrar(const char* name, void (*init)()) { mods().push_back({name, init}); }

void* ptr(u32 addr) { return g_ram + (addr & 0x01FFFFFF); }
std::string get_string(u32 addr, size_t max) {
    std::string s;
    for (size_t i = 0; i < max; i++) { char ch = (char)rd8(addr + (u32)i); if (!ch) break; s += ch; }
    return s;
}

u32 symbol(const char* name, u32* size) {
#ifndef CT3_NO_SYMBOLS
    static std::map<std::string, const Ct3Symbol*> idx;
    if (idx.empty()) for (unsigned i = 0; i < g_ct3_symbol_count; i++) idx[g_ct3_symbols[i].name] = &g_ct3_symbols[i];
    auto it = idx.find(name);
    if (it == idx.end()) return 0;
    if (size) *size = it->second->size;
    return it->second->addr;
#else
    (void)name; (void)size; return 0;
#endif
}
std::string symbol_at(u32 addr, u32* offset) {
#ifndef CT3_NO_SYMBOLS
    const Ct3Symbol* b = g_ct3_symbols; const Ct3Symbol* e = b + g_ct3_symbol_count;
    const Ct3Symbol* it = std::upper_bound(b, e, addr, [](u32 a, const Ct3Symbol& s) { return a < s.addr; });
    if (it == b) return "";
    --it;
    if (addr >= it->addr + std::max(1u, it->size) && it->size) return "";
    if (offset) *offset = addr - it->addr;
    return it->name;
#else
    (void)addr; (void)offset; return "";
#endif
}

u32 call(u32 addr, u32 a0, u32 a1, u32 a2, u32 a3) {
    static Ctx cc;                    // runs on the current fiber with its own register set
    static int depth = 0;
    Ctx saved = cc;
    memset(&cc, 0, sizeof cc);
    cc.vf[0].f[3] = 1.0f;
    cc.r[4].ud[0] = S32(a0); cc.r[5].ud[0] = S32(a1); cc.r[6].ud[0] = S32(a2); cc.r[7].ud[0] = S32(a3);
    cc.r[28].ud[0] = S32(symbol("_gp") ? symbol("_gp") : 0x0193F5F0u);
    cc.r[29].ud[0] = S32(0x01FF0000u - 0x10 - depth * 0x2000);   // scratch stack below the IRQ stacks
    depth++;
    rt_call(&cc, addr);
    depth--;
    u32 r = (u32)cc.r[2].ud[0];
    cc = saved;
    return r;
}
u32 call(const char* function, u32 a0, u32 a1, u32 a2, u32 a3) {
    u32 a = symbol(function);
    if (!a) { LOG("mod: no game function %s", function); return 0; }
    return call(a, a0, a1, a2, a3);
}

void on_frame(std::function<void()> fn) { g_frame_fns.push_back(std::move(fn)); }
void on_scene_change(std::function<void(int, int)> fn) { g_scene_fns.push_back(std::move(fn)); }

// Script commands: the table ssXcmd_functions[256]; the game left a few slots unused
// (handlers named "...Free..."). A slot's handler is called as fn(argc, argv, trigger).
std::vector<int> free_script_command_slots() {
    std::vector<int> v;
    u32 t = symbol("ssXcmd_functions");
    if (!t) return v;
    for (int i = 0; i < 256; i++) {
        u32 f = get<u32>(t + 4 * i);
        if (f >= HOST_BASE && f < HOST_BASE + 8u * MAX_HOST) continue;
        if (symbol_at(f).find("Free") != std::string::npos) v.push_back(i);
    }
    return v;
}
bool add_script_command(int slot, std::function<bool(const std::vector<std::string>&)> fn) {
    u32 t = symbol("ssXcmd_functions");
    if (!t || slot < 0 || slot > 255 || (int)g_host_fns.size() >= MAX_HOST) return false;
    auto fr = free_script_command_slots();
    if (std::find(fr.begin(), fr.end(), slot) == fr.end()) { LOG("mod: script command slot %d is in use", slot); return false; }
    u32 addr = HOST_BASE + 8u * (u32)g_host_fns.size();
    g_host_fns.push_back([fn](Ctx* c) {
        int argc = (int)(u32)c->r[4].ud[0]; u32 argv = (u32)c->r[5].ud[0];
        std::vector<std::string> args;
        for (int i = 0; i < argc && i < 32; i++) args.push_back(get_string(get<u32>(argv + 4 * i)));
        c->r[2].ud[0] = fn(args) ? 1 : 0;
    });
    set<u32>(t + 4 * slot, addr);
    LOG("mod: script command %d installed", slot);
    return true;
}

void debug_line(const std::string& s) { g_lines.push_back(s); }
void notice(const std::string& s, int seconds) { overlay_notice(s, seconds); }
void log(const char* fmt, ...) {
    char b[1024]; va_list ap; va_start(ap, fmt); vsnprintf(b, sizeof b, fmt, ap); va_end(ap);
    rt_log("%s", b);
}
bool key_down(int vk) { return vk > 0 && vk < 256 && g_keys_now[vk]; }
bool key_pressed(int vk) { return vk > 0 && vk < 256 && g_keys_now[vk] && !g_keys_prev[vk]; }
void option_toggle(const char* key, const char* label, bool* value) {
    auto it = g_saved_options.find(key);
    if (it != g_saved_options.end()) *value = it->second != 0;
    g_toggles.push_back({key, label, value});
}

// ------------------------------------------------------------------ game knowledge
namespace game {
static u32 S(const char* n) { return symbol(n); }
int scene() { u32 a = S("idCurrentScene"); return a ? get<s32>(a) : -1; }
int next_scene() { u32 a = S("idNextScene"); return a ? get<s32>(a) : -1; }
std::string room_code(int sc) {
    u32 ids_sz = 0, ids = symbol("RoomIdTbl", &ids_sz), names = S("RoomNameTbl");
    if (!ids || !names) return "";
    for (u32 i = 0; i < ids_sz / 4; i++)
        if (get<s32>(ids + 4 * i) == sc) return get_string(get<u32>(names + 4 * i), 16);
    return "";
}
int player_slot() { u32 a = S("Player_BankID"); return a ? get<s32>(a) : 0; }
u32 character(int slot) { u32 a = S("Character"); return a ? a + 1408u * (u32)slot : 0; }
int hp(int slot) { u32 a = character(slot); return a ? get<s32>(a + 1316) : 0; }
Vec3 position(int slot) {
    Vec3 v = {0, 0, 0};
    if (u32 a = character(slot)) { v.x = get<float>(a + 176); v.y = get<float>(a + 180); v.z = get<float>(a + 184); }
    return v;
}
void set_hp(int slot, int v) { if (u32 a = character(slot)) set<s32>(a + 1316, v); }
int panic_type() { u32 a = S("PanicInfoData"); return a ? get<u8>(a + 1) : 0; }
float panic_gauge(int type) { u32 a = S("PanicInfoData"); return a && type >= 0 && type < 11 ? get<float>(a + 4 + 4 * type) : 0.0f; }
void set_panic_gauge(int type, float v) { u32 a = S("PanicInfoData"); if (a && type >= 0 && type < 11) set<float>(a + 4 + 4 * type, v); }
int panic_mode() { u32 a = S("PlayerPanicMode"); return a ? get<s32>(a) : 0; }
bool event_flag(int n) { u32 a = S("GlobalEventFlag"); return a && n >= 0 && n < 257 * 8 && ((get<u8>(a + (n >> 3)) >> (n & 7)) & 1); }
void set_event_flag(int n, bool on) {
    u32 a = S("GlobalEventFlag");
    if (!a || n < 0 || n >= 257 * 8) return;
    u8 b = get<u8>(a + (n >> 3));
    b = on ? (u8)(b | (1 << (n & 7))) : (u8)(b & ~(1 << (n & 7)));
    set<u8>(a + (n >> 3), b);
}
} // namespace game

// ------------------------------------------------------------------ mod memory + event scripts
// Mod heap: 0x00080000-0x000FFFFF is the PS2 kernel's area. The recompiled game uses an HLE
// kernel, so nothing else lives there (checked: all zero in RAM dumps during play).
static const u32 MOD_HEAP_BEGIN = 0x00080000u, MOD_HEAP_END = 0x00100000u;
static u32 g_heap_top = MOD_HEAP_BEGIN;
u32 alloc(u32 size) {
    u32 a = (g_heap_top + 15u) & ~15u;
    if (size == 0 || a + size > MOD_HEAP_END) { ct3::log("mod: alloc of %u bytes failed (mod heap full)", size); return 0; }
    g_heap_top = a + size;
    std::memset(ptr(a), 0, size);
    return a;
}

namespace scripts {
// Trigger system layout (see docs/modding/GAME_MAP.md): 86 trigger sets, set n = scene n.
//   ActData[set]  -> actor blob (offset table + command lists), offsets relative to the blob
//   TrigWork[set] -> 12 bytes: +0 u16 detector count, +2 u16 actor count
//   ActWork[set]  -> actor states, 40 bytes each: +0 flags (1 = activating, 2 = deactivating),
//                    +8 cursor, +12 activate list offset, +20 activate count,
//                    +24 cursor, +28 deactivate list offset, +36 deactivate count
static u32 table(const char* n, int sn) { u32 a = symbol(n); return (a && sn >= 0 && sn < 86) ? get<u32>(a + 4u * (u32)sn) : 0; }
u32 blob(int sn) { return table("ActData", sn); }
int actor_count(int sn) {
    u32 tw = symbol("TrigWork");
    return (tw && blob(sn) && sn >= 0 && sn < 86) ? get<u16>(tw + 12u * (u32)sn + 2) : 0;
}
static u32 state(int sn, int id) {
    u32 w = table("ActWork", sn);
    return (w && id >= 0 && id < actor_count(sn)) ? w + 40u * (u32)id : 0;
}
bool is_running(int sn, int id) { u32 st = state(sn, id); return st && (get<u32>(st) & 3u); }

bool replace_actor(int sn, int id, const void* data, u32 size) {
    u32 st = state(sn, id), base = blob(sn);
    if (!st || !base || size < 8 + 2 * 3) { ct3::log("mod: replace_actor(%d, %d): no such actor", sn, id); return false; }
    if (get<u32>(st) & 3u) { ct3::log("mod: replace_actor(%d, %d): actor is running", sn, id); return false; }
    u32 offs[2]; std::memcpy(offs, data, 8);
    if (offs[0] < 8 || offs[0] >= size || offs[1] >= size) { ct3::log("mod: replace_actor: bad blob"); return false; }
    static std::map<std::pair<int, int>, std::pair<u32, u32>> slots;   // reuse memory per actor
    auto& sl = slots[{sn, id}];
    if (sl.second < size) sl = {alloc(size), size};
    if (!sl.first) return false;
    std::memcpy(ptr(sl.first), data, size);
    const u8* b = (const u8*)data;
    set<u32>(st + 12, sl.first + offs[0] - base);  set<u8>(st + 20, b[offs[0]]);
    set<u32>(st + 28, sl.first + offs[1] - base);  set<u8>(st + 36, b[offs[1]]);
    return true;
}
bool run_actor(int sn, int id, bool deactivate) {
    if (!state(sn, id)) return false;
    call("ssTrigRunActor", 0, (u32)id, deactivate ? 2u : 1u, (u32)sn);
    return true;
}
} // namespace scripts
} // namespace ct3
