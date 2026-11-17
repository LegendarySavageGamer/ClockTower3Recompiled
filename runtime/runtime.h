// Internal runtime interfaces (not used by generated code directly).
#pragma once
#include "ee.h"
#include <cstdio>
#include <string>

// Log a line to the console and to ct3_log.txt (identical lines are shown at most 5 times).
void rt_log(const char* fmt, ...)
#if defined(__GNUC__)
    __attribute__((format(printf, 1, 2)))
#endif
    ;
#define LOG(...) rt_log(__VA_ARGS__)
#define FATAL(...) do { fprintf(stderr, "FATAL: " __VA_ARGS__); fputc('\n', stderr); rt_fatal(); } while (0)
[[noreturn]] void rt_fatal();

struct RtConfig {
    std::string disc_path;    // extracted disc folder or .iso
    std::string save_path;    // memory card folder
    bool trace_syscalls = false;
    bool trace_hle = false;
    bool trace_dma = false;
    int dump_every = 0;          // --dump-frames N: write every Nth frame as a PNG (debugging)
    std::string dump_dir = "frames";
    int scale = 2;               // window scale
    bool no_movies = false;      // --no-movies: hide the movie files so the game skips them
};
extern RtConfig g_cfg;

const FuncEntry* rt_lookup(u32 addr);

// Time accounting (stutter diagnosis): where the main thread's time goes, per game frame.
enum TimeCat { T_PRESENT, T_RENDER, T_IOP, T_RPCWAIT, T_SLEEP, T_DISC, T_AUDIO, T_VU1, T_GS, T_COUNT };
extern u64 g_tacc[T_COUNT];
u64 rt_time_us();
// Exclusive time scopes: a nested scope pauses the enclosing one, so each microsecond is
// counted once (e.g. GS drawing started from a VU1 XGKICK counts as GS, not VU).
struct TScope {
    struct Stack { int k[32]; int n; u64 t; };
    static Stack& st() { static thread_local Stack s{}; return s; }
    explicit TScope(int cat) {
        Stack& s = st(); u64 now = rt_time_us();
        if (s.n > 0 && s.n <= 32) g_tacc[s.k[s.n - 1]] += now - s.t;
        if (s.n < 32) s.k[s.n] = cat;
        s.n++; s.t = now;
    }
    ~TScope() {
        Stack& s = st(); u64 now = rt_time_us();
        if (s.n > 0 && s.n <= 32) g_tacc[s.k[s.n - 1]] += now - s.t;
        if (s.n > 0) s.n--;
        s.t = now;
    }
};
void rt_call(Ctx* c, u32 addr);         // call a guest function with the current regs

// kernel
void kernel_init(Ctx* main_ctx);
Ctx* kernel_current_ctx();
void kernel_vblank_tick();               // deliver vblank interrupts if due
void kernel_raise_intc(int cause);
void kernel_raise_dmac(int channel);
void kernel_yield_idle();
u64  rt_time_us();
extern u32 g_intc_stat, g_intc_mask;

// hardware
void hw_init();
void gs_present_frame();
extern u32 g_frame_count;

// disc / files
bool disc_open(const std::string& path);
bool disc_find(const std::string& name, u32* lsn, u32* size);
bool disc_read_sectors(u32 lsn, u32 count, void* dst);
long host_open(const std::string& guest_path, int flags);
