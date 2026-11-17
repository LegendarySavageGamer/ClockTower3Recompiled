#include "fiber.h"
#include <cstdlib>

#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
struct Fiber { void* h; void (*fn)(void*); void* arg; };
static thread_local Fiber* g_cur = nullptr;
static VOID CALLBACK tramp(LPVOID p) { Fiber* f = (Fiber*)p; f->fn(f->arg); }
Fiber* fiber_current_thread() {
    if (!g_cur) { g_cur = new Fiber{ConvertThreadToFiber(nullptr), nullptr, nullptr}; }
    return g_cur;
}
Fiber* fiber_create(size_t stack, void (*fn)(void*), void* arg) {
    Fiber* f = new Fiber{nullptr, fn, arg};
    f->h = CreateFiber(stack, tramp, f);
    return f;
}
void fiber_switch(Fiber* to) { fiber_current_thread(); g_cur = to; SwitchToFiber(to->h); }
#else
#include <ucontext.h>
struct Fiber { ucontext_t uc; void (*fn)(void*); void* arg; void* stack; };
static thread_local Fiber* g_cur = nullptr;
static void tramp(unsigned lo, unsigned hi) {
    Fiber* f = (Fiber*)(((unsigned long long)hi << 32) | lo);
    f->fn(f->arg);
    abort();  // fibers must never return
}
Fiber* fiber_current_thread() {
    if (!g_cur) { g_cur = new Fiber(); getcontext(&g_cur->uc); }
    return g_cur;
}
Fiber* fiber_create(size_t stack, void (*fn)(void*), void* arg) {
    Fiber* f = new Fiber(); f->fn = fn; f->arg = arg; f->stack = malloc(stack);
    getcontext(&f->uc);
    f->uc.uc_stack.ss_sp = f->stack; f->uc.uc_stack.ss_size = stack; f->uc.uc_link = nullptr;
    unsigned long long p = (unsigned long long)f;
    makecontext(&f->uc, (void (*)())tramp, 2, (unsigned)(p & 0xFFFFFFFF), (unsigned)(p >> 32));
    return f;
}
void fiber_switch(Fiber* to) {
    Fiber* from = fiber_current_thread();
    if (from == to) return;
    g_cur = to;
    swapcontext(&from->uc, &to->uc);
}
#endif
