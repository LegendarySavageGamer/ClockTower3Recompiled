// Entry point: loads the game's data image into emulated RAM and runs the recompiled code.
#include "runtime.h"
#include "ct3_version.h"
#include <cstdlib>
#include <algorithm>
#include <string>
#include <fstream>
#include <vector>

#include <cstdarg>
#include <mutex>
#include <unordered_map>
#include <cstdio>
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#else
#include <unistd.h>
#endif
void rt_log(const char* fmt, ...) {
    static std::mutex mx;
    static FILE* file = nullptr;
    static bool tried = false;
    static std::unordered_map<std::string, int> seen;
    char buf[2048];
    va_list ap; va_start(ap, fmt); vsnprintf(buf, sizeof buf, fmt, ap); va_end(ap);
    std::lock_guard<std::mutex> lk(mx);
    if (!tried) { tried = true; file = fopen("ct3_log.txt", "w"); }
    int n = ++seen[buf];
    if (seen.size() > 20000) seen.clear();
    if (n > 5) return;
    const char* tail = n == 5 ? "   (further repeats of this message are hidden)" : "";
    fprintf(stderr, "%s%s\n", buf, tail);
    if (file) { fprintf(file, "%s%s\n", buf, tail); fflush(file); }
}

RtConfig g_cfg;

[[noreturn]] void rt_fatal() { fflush(stdout); fflush(stderr); std::abort(); }

const FuncEntry* rt_lookup(u32 addr) {
    const FuncEntry* b = g_func_table; const FuncEntry* e = g_func_table + g_func_count;
    const FuncEntry* it = std::lower_bound(b, e, addr, [](const FuncEntry& f, u32 a) { return f.addr < a; });
    if (it != e && it->addr == addr) return it;
    const FuncEntry* mod_host_lookup(u32 addr);   // mod_api.cpp: host functions installed by mods
    return mod_host_lookup(addr);
}

void rt_call(Ctx* c, u32 addr) {
    const FuncEntry* f = rt_lookup(addr);
    if (!f) FATAL("call to unknown address %08X (no recompiled function starts there)", addr);
    f->fn(c);
}

[[noreturn]] void ee_thread_exit_trampoline(Ctx* c);

u64 g_tacc[T_COUNT];

void ee_call_indirect(Ctx* c, u32 addr) {
    if (addr == 0xFFFFFFF0u) ee_thread_exit_trampoline(c);
    const FuncEntry* f = rt_lookup(addr);
    if (!f) FATAL("indirect call to %08X has no recompiled entry (ra=%08X). Add it as an entry point.",
                  addr, (u32)c->r[31].ud[0]);
    f->fn(c);
}

void ee_fallthrough(Ctx* c, u32 addr) {
    // Execution ran past the end of a function into the next one (common in hand-written asm).
    rt_call(c, addr);
}

void ee_unimpl(Ctx*, u32 pc, u32 word) { FATAL("unimplemented instruction %08X at %08X", word, pc); }
void ee_break(Ctx*, u32 pc) { LOG("BREAK at %08X", pc); }
void ee_trap(Ctx*, u32 pc) { LOG("TRAP at %08X (ignored)", pc); }

// The program image: either the game's own executable (SLUS_206.33 from the player's disc:
// its loadable segments are copied to their addresses) or a raw image.bin made by
// tools/recomp.py (the same bytes, starting at base).
static bool load_image(const std::string& path, u32 base) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    std::vector<char> buf((std::istreambuf_iterator<char>(f)), {});
    if (buf.size() >= 52 && memcmp(buf.data(), "\x7f" "ELF", 4) == 0) {
        u32 phoff, n, es, total = 0;
        memcpy(&phoff, &buf[0x1C], 4); n = (u8)buf[0x2C] | ((u8)buf[0x2D] << 8); es = (u8)buf[0x2A] | ((u8)buf[0x2B] << 8);
        for (u32 i = 0; i < n; i++) {
            size_t o = (size_t)phoff + (size_t)i * es;
            if (o + 32 > buf.size()) break;
            u32 ph[8]; memcpy(ph, &buf[o], 32);          // type, offset, vaddr, paddr, filesz, memsz, flags, align
            if (ph[0] != 1 || !ph[4]) continue;
            if ((size_t)ph[1] + ph[4] > buf.size() || (ph[2] & 0x01FFFFFF) + (size_t)ph[5] > 0x02000000) { LOG("%s: bad program segment", path.c_str()); return false; }
            memcpy(g_ram + (ph[2] & 0x01FFFFFF), &buf[ph[1]], ph[4]);
            total += ph[4];
        }
        LOG("loaded %u bytes from the game executable %s", total, path.c_str());
        return total > 0;
    }
    memcpy(g_ram + (base & 0x01FFFFFF), buf.data(), buf.size());
    LOG("loaded %zu bytes at %08X", buf.size(), base);
    return true;
}

int main(int argc, char** argv) {
    std::string image = "image.bin";
    u32 base = 0x01810000;
    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        if (a == "--disc" && i + 1 < argc) g_cfg.disc_path = argv[++i];
        else if (a == "--image" && i + 1 < argc) image = argv[++i];
        else if (a == "--trace-syscalls") g_cfg.trace_syscalls = true;
        else if (a == "--trace-hle") g_cfg.trace_hle = true;
        else if (a == "--trace-dma") g_cfg.trace_dma = true;
        else if (a == "--dump-frames" && i + 1 < argc) g_cfg.dump_every = atoi(argv[++i]);
        else if (a == "--dump-textures") {        // developers: write every texture to textures/dump/
#ifdef _WIN32
            _putenv_s("CT3_TEXDUMP", "1");
#else
            setenv("CT3_TEXDUMP", "1", 1);
#endif
        }
        else if (a == "--dump-dir" && i + 1 < argc) g_cfg.dump_dir = argv[++i];
        else if (a == "--scale" && i + 1 < argc) g_cfg.scale = atoi(argv[++i]);
        else if (a == "--movies") g_cfg.no_movies = false;
        else if (a == "--no-movies") g_cfg.no_movies = true;
        else if (a == "--no-audio") {   // run without the IOP/SPU2 sound emulation
#ifdef _WIN32
            _putenv_s("CT3_AUDIO", "0");
#else
            setenv("CT3_AUDIO", "0", 1);
#endif
        }
        else if (a == "--renderer" && i + 1 < argc) {   // software | d3d11 | gpu-emu | compare | null
#ifdef _WIN32
            _putenv_s("CT3_RENDERER", argv[++i]);
#else
            setenv("CT3_RENDERER", argv[++i], 1);
#endif
        }
        else if (a == "--vu-bench" && i + 1 < argc) {   // VU1 interpreter test bench (vu_bench.cpp)
            int vu_bench(const char*); return vu_bench(argv[i + 1]);
        }
        else if (a == "--gs-replay" && i + 2 < argc) {   // renderer test bench: --gs-replay <rec> <sums.txt>
            hw_init(); void gs_init_renderer(); gs_init_renderer();
            int gs_replay(const char*, const char*); return gs_replay(argv[i + 1], argv[i + 2]);
        }
        else { printf("usage: %s --disc <iso-or-folder> [--image image.bin] [--trace-syscalls] [--trace-hle] [--trace-dma]\n", argv[0]); return 1; }
    }
#if defined(__clang__) && defined(_MSC_VER)
    const char* compiler = "clang-cl";
#elif defined(_MSC_VER)
    const char* compiler = "MSVC (slow: install Visual Studio's Clang compiler)";
#elif defined(__clang__)
    const char* compiler = "clang";
#else
    const char* compiler = "gcc";
#endif
    LOG("%s - %s (built " __DATE__ " " __TIME__ " with %s)", CT3_TITLE, CT3_CREDIT, compiler);
    void platform_init(); platform_init();
    void gs_init_renderer(); gs_init_renderer();
    void platform_post_init(); platform_post_init();
    void mods_init(); mods_init();
    void iop_init(); iop_init();
    void sampler_init(); sampler_init();
    hw_init();
    {   // started without arguments (e.g. double-clicked): look next to the executable
        std::string dir;
#ifdef _WIN32
        char buf[1024]; DWORD n = GetModuleFileNameA(nullptr, buf, sizeof buf); dir.assign(buf, n);
#else
        char buf[1024]; ssize_t n = readlink("/proc/self/exe", buf, sizeof buf - 1); if (n > 0) dir.assign(buf, (size_t)n);
#endif
        size_t sl = dir.find_last_of("/\\"); dir = sl == std::string::npos ? std::string(".") : dir.substr(0, sl);
        auto exists = [](const std::string& f) { FILE* t = fopen(f.c_str(), "rb"); if (t) fclose(t); return t != nullptr; };
        if (!exists(image))
            for (const char* c : {"/gen/image.bin", "/image.bin", "/SLUS_206.33", "/data/SLUS_206.33"}) if (exists(dir + c)) { image = dir + c; break; }
        if (g_cfg.disc_path.empty()) {   // the disc image in the executable's folder or up to 2 folders above
            std::string d = dir;
            for (int up = 0; up < 3 && g_cfg.disc_path.empty(); up++) {
                for (const char* nm : {"/Clock Tower 3 (USA).iso", "/ClockTower3.iso", "/ct3.iso"})
                    if (exists(d + nm)) { g_cfg.disc_path = d + nm; break; }
                d += "/..";
            }
        }
    }
    if (!load_image(image, base)) { LOG("cannot open the game program %s (SLUS_206.33 from your disc, or image.bin)", image.c_str()); return 1; }
    if (!disc_open(g_cfg.disc_path)) LOG("warning: no disc data; file reads will fail");

    static Ctx main_ctx;
    memset(&main_ctx, 0, sizeof(main_ctx));
    main_ctx.vf[0].f[3] = 1.0f;
    main_ctx.thread_id = 1;
    kernel_init(&main_ctx);
    LOG("starting at %08X (%u recompiled functions)", g_entry_point, g_func_count);
    rt_call(&main_ctx, g_entry_point);
    LOG("entry point returned");
    return 0;
}
