// Clock Tower 3 PC Recomp - mod API.
//
// A mod is a .cpp file in mods/ (compiled into the game; no other build step):
//
//     #include "ct3_mod.h"
//     CT3_MOD(my_mod) {                       // runs once at start-up
//         static bool on = false;
//         ct3::option_toggle("my_mod.enabled", "My mod", &on);    // shown under MODS in PC SETTINGS
//         ct3::on_frame([] { if (on) ct3::debug_line("hello from my mod"); });
//     }
//
// Game addresses are the PS2 addresses the game uses (see docs/modding/GAME_MAP.md).
// Look them up by name with ct3::symbol("PlayerPanicMode") rather than hard-coding them.
//
// Threading: everything here is called on the game thread (on_frame, scene changes, script
// commands, function hooks), so game memory and ct3::call() are safe to use there.
#pragma once
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>
#include <functional>

struct Ctx;   // the recompiled EE's CPU state (ee.h)

namespace ct3 {
typedef uint8_t u8; typedef uint16_t u16; typedef uint32_t u32; typedef int32_t s32;

// ------------------------------------------------------------------ game memory
void* ptr(u32 addr);                                   // host pointer to a game address
template <typename T> T get(u32 addr) { T v; std::memcpy(&v, ptr(addr), sizeof v); return v; }
template <typename T> void set(u32 addr, T v) { std::memcpy(ptr(addr), &v, sizeof v); }
std::string get_string(u32 addr, size_t max = 256);   // zero-terminated string in game memory

// Game symbols (functions and global variables, from the executable's symbol table).
u32 symbol(const char* name, u32* size = nullptr);    // 0 if there is no such symbol
std::string symbol_at(u32 addr, u32* offset = nullptr); // "name" (+offset) of the symbol containing addr

// Mod memory: zeroed game memory for data the game must see (scripts, strings, tables).
// 512 KB in total, never freed.
u32 alloc(u32 size);

// ------------------------------------------------------------------ calling game functions
// Calls a game function with up to 4 integer/pointer arguments; returns its result (v0).
u32 call(u32 addr, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0);
u32 call(const char* function, u32 a0 = 0, u32 a1 = 0, u32 a2 = 0, u32 a3 = 0);

// ------------------------------------------------------------------ events
void on_frame(std::function<void()> fn);                       // once per game frame
void on_scene_change(std::function<void(int from, int to)> fn); // the current scene id changed

// ------------------------------------------------------------------ event-script commands
// The game's event scripts call "extended commands" (Xcmd) through a 256-entry table.
// Mods can install new commands in the slots the game left unused. The handler gets the
// command's arguments (scripts pass them as strings) and returns true when it is finished,
// false to be called again next frame (that is how script commands wait).
std::vector<int> free_script_command_slots();
bool add_script_command(int slot, std::function<bool(const std::vector<std::string>& args)> fn);

// Room event scripts (trigger actors). Set n holds the scripts of scene n; actors are
// numbered from 0. Write scripts as text and assemble them with
//     python3 tools/ct3_re.py asm my_script.txt mods/my_script.h
// which gives a byte array for replace_actor (one actor: an activate and a deactivate list).
// The game reloads a scene's scripts when the scene loads, so replace actors from
// on_scene_change. Format and opcodes: docs/modding/SCRIPTS.md.
namespace scripts {
u32 blob(int set);                // address of the set's actor blob, 0 if not loaded
int actor_count(int set);
bool is_running(int set, int id);
bool replace_actor(int set, int id, const void* data, u32 size);   // fails while it is running
bool run_actor(int set, int id, bool deactivate = false);          // like script RUN_ACTOR
}

// ------------------------------------------------------------------ user interface
void debug_line(const std::string& s);       // shown in the F2 debug panel (cleared every frame)
void notice(const std::string& s, int seconds = 4);
void log(const char* fmt, ...);              // line in ct3_log.txt
bool key_down(int vk);                       // Windows virtual-key codes ('A', VK_F5 = 0x74, ...)
bool key_pressed(int vk);                    // went down since the previous game frame
// On/off option under MODS in PC SETTINGS, saved in settings.ini as mod.<key>=0/1.
void option_toggle(const char* key, const char* label, bool* value);

// ------------------------------------------------------------------ what we know about the game
// (reverse-engineered; see docs/modding/GAME_MAP.md for the evidence behind each one)
namespace game {
int scene();                      // idCurrentScene
int next_scene();                 // idNextScene (a room change is pending when it differs)
std::string room_code(int scene); // "0A01"... from RoomIdTbl / RoomNameTbl, "" if not a room
int player_slot();                // Player_BankID: index of the player in the Character table
u32 character(int slot);          // address of Character[slot] (1408 bytes each)
struct Vec3 { float x, y, z; };
Vec3 position(int slot);          // Character[slot] +176 (verified by walking; y is height)
int hp(int slot);                 // Character[slot] +1316
void set_hp(int slot, int value);
int panic_type();                 // PanicInfoData +1 (current panic kind)
float panic_gauge(int type);      // PanicInfoData +4 + 4*type
void set_panic_gauge(int type, float value);
int panic_mode();                 // PlayerPanicMode
bool event_flag(int n);           // GlobalEventFlag bit n (story progress flags)
void set_event_flag(int n, bool on);
}

// ------------------------------------------------------------------ registration
struct ModRegistrar { ModRegistrar(const char* name, void (*init)()); };
} // namespace ct3

#define CT3_MOD(name)                                                              \
    static void ct3_mod_init_##name();                                             \
    static ct3::ModRegistrar ct3_mod_reg_##name(#name, ct3_mod_init_##name);       \
    static void ct3_mod_init_##name()

// Function hooks: list "GameFunction my_hook" in mods/hooks.txt, regenerate gen/ (tools/
// recomp.py), then define the hook. It replaces the game function; call the original with
// GameFunction_<ADDR>_orig(c) (declared in recomp_funcs.h). Arguments: c->r[4..7], result: c->r[2].
#define CT3_HOOK(name) void hle_##name(Ctx* c)
