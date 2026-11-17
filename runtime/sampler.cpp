// Linux-only sampling profiler for development: CT3_SAMPLE=1 records the program counter
// every millisecond of CPU time and writes the offsets to samples.txt every 10 seconds.
// Post-process with: addr2line -f -C -e build/ct3 < samples.txt | sort | uniq -c | sort -rn
#if defined(__linux__)
#include "runtime.h"
#include <signal.h>
#include <sys/time.h>
#include <ucontext.h>
#include <link.h>
#include <vector>
#include <cstdio>
#include <cstdlib>

static std::vector<uintptr_t> g_samples;
static uintptr_t g_base = 0;
static volatile size_t g_n = 0;

static void on_prof(int, siginfo_t*, void* uc) {
    if (g_n < g_samples.size()) g_samples[g_n++] = (uintptr_t)((ucontext_t*)uc)->uc_mcontext.gregs[REG_RIP];
}
static int find_base(struct dl_phdr_info* info, size_t, void*) { if (!g_base) g_base = info->dlpi_addr; return 1; }

void sampler_init() {
    if (!getenv("CT3_SAMPLE")) return;
    dl_iterate_phdr(find_base, nullptr);
    g_samples.resize(4 << 20);
    struct sigaction sa = {}; sa.sa_sigaction = on_prof; sa.sa_flags = SA_SIGINFO | SA_RESTART;
    sigaction(SIGPROF, &sa, nullptr);
    struct itimerval tv = {{0, 1000}, {0, 1000}};
    setitimer(ITIMER_PROF, &tv, nullptr);
    LOG("sampler: on");
}
void sampler_dump() {
    if (!getenv("CT3_SAMPLE")) return;
    char name[64]; snprintf(name, sizeof name, "samples_%06u.txt", g_frame_count);
    FILE* f = fopen(name, "w"); if (!f) return;
    for (size_t i = 0; i < g_n; i++) fprintf(f, "0x%lx\n", (unsigned long)(g_samples[i] - g_base));
    fclose(f);
    // shared library layout, so samples outside the executable can be resolved too
    if (FILE* in = fopen("/proc/self/maps", "r")) {
        if (FILE* o = fopen("maps.txt", "w")) {
            char line[512]; fprintf(o, "base %lx\n", (unsigned long)g_base);
            while (fgets(line, sizeof line, in)) fputs(line, o);
            fclose(o);
        }
        fclose(in);
    }
    g_n = 0;   // each file holds one window
}
#elif defined(_WIN32)
// Windows: a background thread samples the main thread's instruction pointer ~1000 times a
// second; every ~30 s the busiest functions are written to the log (names come from ct3.pdb).
// Set CT3_NOPROFILE=1 to turn it off.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <dbghelp.h>
#include "runtime.h"
#include <atomic>
#include <thread>
#include <mutex>
#include <unordered_map>
#include <map>
#include <vector>
#include <string>
#include <algorithm>

static HANDLE g_main_thread = nullptr;
static std::mutex g_mx;
static std::vector<DWORD64> g_buf;
static std::atomic<bool> g_on{false};
static u64 g_window_start = 0;

static void sampler_thread() {
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_TIME_CRITICAL);
    std::vector<DWORD64> local; local.reserve(4096);
    for (;;) {
        Sleep(1);
        if (SuspendThread(g_main_thread) == (DWORD)-1) continue;
        CONTEXT ctx = {}; ctx.ContextFlags = CONTEXT_CONTROL;
        if (GetThreadContext(g_main_thread, &ctx)) local.push_back(ctx.Rip);
        ResumeThread(g_main_thread);
        if (local.size() >= 256) { std::lock_guard<std::mutex> l(g_mx); g_buf.insert(g_buf.end(), local.begin(), local.end()); local.clear(); }
    }
}

void sampler_init() {
    if (getenv("CT3_NOPROFILE")) return;
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_main_thread,
                    THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT | THREAD_QUERY_INFORMATION, FALSE, 0);
    SymSetOptions(SYMOPT_UNDNAME | SYMOPT_DEFERRED_LOADS);
    if (!SymInitialize(GetCurrentProcess(), nullptr, TRUE)) LOG("profiler: no symbols");
    g_on = true; g_window_start = rt_time_us();
    std::thread(sampler_thread).detach();
}

static std::string sym_name(DWORD64 addr, DWORD64* start) {
    alignas(SYMBOL_INFO) char buf[sizeof(SYMBOL_INFO) + 256];
    SYMBOL_INFO* si = (SYMBOL_INFO*)buf; si->SizeOfStruct = sizeof(SYMBOL_INFO); si->MaxNameLen = 255;
    DWORD64 disp = 0;
    if (SymFromAddr(GetCurrentProcess(), addr, &disp, si)) { *start = addr - disp; return si->Name; }
    HMODULE mod = nullptr;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)addr, &mod)) {
        char path[MAX_PATH]; GetModuleFileNameA(mod, path, MAX_PATH);
        const char* b = strrchr(path, '\\'); *start = (DWORD64)mod; return std::string("[") + (b ? b + 1 : path) + "]";
    }
    *start = addr; return "?";
}

// Called from the main thread every ~10 s: logs the busiest functions of the last ~30 s.
void sampler_dump() {
    if (!g_on || rt_time_us() - g_window_start < 30000000) return;
    std::vector<DWORD64> v;
    { std::lock_guard<std::mutex> l(g_mx); v.swap(g_buf); }
    g_window_start = rt_time_us();
    if (v.empty()) return;
    std::unordered_map<DWORD64, std::string> cache;   // function start -> name
    std::map<std::string, u32> count;
    std::map<DWORD64, std::pair<DWORD64, std::string>> seen;   // address -> (start, name)
    for (DWORD64 a : v) {
        auto it = seen.find(a);
        if (it == seen.end()) { DWORD64 st; std::string n = sym_name(a, &st); it = seen.emplace(a, std::make_pair(st, n)).first; }
        count[it->second.second]++;
    }
    std::vector<std::pair<u32, std::string>> top;
    for (auto& kv : count) top.push_back({kv.second, kv.first});
    std::sort(top.begin(), top.end(), [](auto& a, auto& b) { return a.first > b.first; });
    std::string line = "profile (main thread, " + std::to_string(v.size()) + " samples):";
    for (size_t i = 0; i < top.size() && i < 15; i++) {
        char b[160]; snprintf(b, sizeof b, " %s %.1f%%;", top[i].second.c_str(), 100.0 * top[i].first / v.size());
        line += b;
    }
    LOG("%s", line.c_str());
}
#else
void sampler_init() {}
void sampler_dump() {}
#endif
