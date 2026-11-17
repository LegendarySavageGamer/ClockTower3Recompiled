// High-level emulation of the PS2 EE kernel: threads, semaphores, interrupts, alarms.
#include "runtime.h"
#include "fiber.h"
#include <vector>
#include <deque>
#include <algorithm>
#include <chrono>
#ifdef _WIN32
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <time.h>
#endif

enum { TS_RUN = 1, TS_READY = 2, TS_WAIT = 4, TS_SUSPEND = 8, TS_DORMANT = 0x10 };
enum { WAIT_NONE, WAIT_SLEEP, WAIT_SEMA };
static const u32 THREAD_EXIT_MAGIC = 0xFFFFFFF0u;

struct Thread {
    bool used = false;
    int id = 0, status = TS_DORMANT, wait = WAIT_NONE, wait_id = 0;
    int prio = 0, init_prio = 0, wakeups = 0;
    u32 entry = 0, stack = 0, stack_size = 0, gp = 0, attr = 0, option = 0, arg = 0;
    Ctx ctx;
    Fiber* fiber = nullptr;
    u64 order = 0;  // for round-robin inside a priority
};
struct Sema { bool used = false; int count = 0, max = 0, init = 0; u32 attr = 0, option = 0; std::deque<int> waiters; };
struct Handler { bool used = false; int cause = 0; u32 fn = 0, arg = 0, gp = 0; bool enabled = true; };
struct Alarm { bool used = false; u64 due_us = 0; u16 time = 0; u32 fn = 0, arg = 0, gp = 0; };

static std::vector<Thread> g_threads(256);
static std::vector<Sema> g_semas(256);
static std::vector<Handler> g_intc(64), g_dmac(64);
static std::vector<Alarm> g_alarms(64);
static int g_cur = 1;
static u64 g_order = 0;
static int g_in_irq = 0;
static u32 g_heap_end = 0;
u32 g_intc_stat = 0, g_intc_mask = 0;
static u32 g_dmac_mask = 0;
static u64 g_next_vblank_us = 0;
static const u64 VBLANK_US = 16683;  // NTSC
static bool g_dispatch_disabled = false;
static u32 g_vsync_flag = 0, g_vsync_csr = 0;   // set by SetVSyncFlag

u64 rt_time_us() {
    using namespace std::chrono;
    static auto t0 = steady_clock::now();
    return (u64)duration_cast<microseconds>(steady_clock::now() - t0).count();
}

Ctx* kernel_current_ctx() { return &g_threads[g_cur].ctx; }

// ------------------------------------------------------------------ scheduling
static void thread_fiber_main(void* p);
static void reschedule();
void kernel_check_preempt();

static int pick_next() {
    int best = -1;
    for (int i = 1; i < (int)g_threads.size(); i++) {
        Thread& t = g_threads[i];
        if (!t.used || !(t.status & (TS_READY | TS_RUN)) || (t.status & TS_SUSPEND)) continue;
        if (best < 0 || t.prio < g_threads[best].prio ||
            (t.prio == g_threads[best].prio && t.order < g_threads[best].order)) best = i;
    }
    return best;
}

static void switch_to(int id) {
    if (id == g_cur) { g_threads[id].status = TS_RUN; return; }
    Thread& from = g_threads[g_cur];
    if (from.status == TS_RUN) from.status = TS_READY;
    Thread& to = g_threads[id];
    to.status = TS_RUN;
    g_cur = id;
    if (!to.fiber) to.fiber = fiber_create(4 << 20, thread_fiber_main, &to);
    fiber_switch(to.fiber);
}

static bool g_yield = false;
static void reschedule() {
    if (g_in_irq || g_dispatch_disabled) return;
    for (;;) {
        Thread& cur = g_threads[g_cur];
        bool cur_ok = (cur.status & (TS_RUN | TS_READY)) && !(cur.status & TS_SUSPEND);
        if (cur_ok && !g_yield) cur.order = 0;  // current thread wins ties unless it yields
        int n = pick_next();
        g_yield = false;
        if (n >= 0) { switch_to(n); return; }
        kernel_yield_idle();  // nobody can run: advance time until an interrupt wakes someone
    }
}

static void thread_fiber_main(void* p) {
    Thread* t = (Thread*)p;
    for (;;) {
        Ctx* c = &t->ctx;
        rt_call(c, t->entry);
        // returning from the entry function == ExitThread
        t->status = TS_DORMANT;
        Fiber* self = t->fiber;
        (void)self;
        reschedule();
        // restarted via StartThread: loop around with fresh registers
    }
}

static bool g_need_resched = false;
static void ready(int id) {
    g_need_resched = true;
    Thread& t = g_threads[id];
    t.status = (t.status & TS_SUSPEND) | TS_READY;
    t.wait = WAIT_NONE;
    t.order = ++g_order;
}

static u32 g_dmac_pending = 0;   // DMAC interrupts raised while a handler ran (delivered when it returns)
static void deliver_pending_dmac();
static void block_current(int wait, int wait_id) {
    Thread& t = g_threads[g_cur];
    t.status = TS_WAIT;
    t.wait = wait; t.wait_id = wait_id;
    reschedule();
}

// No EE thread can run: wait (in real time) for the next vblank, as the PS2 would. Jumping
// straight to the vblank instead made scenes whose threads wait on vblank-driven semaphores
// (cutscenes, movies) run faster than real time.
void kernel_yield_idle() {
    u64 now = rt_time_us();
    if (now < g_next_vblank_us) {
        u64 wait = std::min<u64>(g_next_vblank_us - now, 20000);
#ifdef _WIN32
        if (wait >= 1000) { TScope ts_(T_SLEEP); Sleep((DWORD)(wait / 1000)); }
#else
        struct timespec ts = { 0, (long)wait * 1000 };
        { TScope ts_(T_SLEEP); nanosleep(&ts, nullptr); }
#endif
    }
    kernel_vblank_tick();
}

// ------------------------------------------------------------------ interrupts
static void call_handler(u32 fn, u32 gp, u32 a0, u32 a1, u32 a2) {
    static Ctx irq;  // interrupt context (handlers run on the current host fiber)
    static u32 irq_stack = 0x01FFC000;  // top 16 KB of RAM reserved for handlers
    Ctx saved_irq = irq;
    memset(&irq, 0, sizeof(irq));
    irq.vf[0].f[3] = 1.0f;
    irq.r[4].ud[0] = S32(a0); irq.r[5].ud[0] = S32(a1); irq.r[6].ud[0] = S32(a2);
    irq.r[28].ud[0] = S32(gp);
    irq.r[29].ud[0] = S32(irq_stack - 0x10 - g_in_irq * 0x1000);
    irq.thread_id = g_cur;
    g_in_irq++;
    rt_call(&irq, fn);
    g_in_irq--;
    irq = saved_irq;
    if (g_in_irq == 0 && g_dmac_pending) deliver_pending_dmac();
}

static u64 g_intc_raised[16], g_intc_called[16];
// Calls an EE function (IOP -> EE RPC server) on the interrupt stack and returns its result.
u32 kernel_call_ee(u32 fn, u32 gp, u32 a0, u32 a1, u32 a2) {
    static Ctx cc;
    static int depth = 0;
    Ctx saved = cc;
    memset(&cc, 0, sizeof(cc));
    cc.vf[0].f[3] = 1.0f;
    cc.r[4].ud[0] = S32(a0); cc.r[5].ud[0] = S32(a1); cc.r[6].ud[0] = S32(a2);
    cc.r[28].ud[0] = S32(gp);
    cc.r[29].ud[0] = S32(0x01FF4000u - 0x10 - depth * 0x1000);
    cc.thread_id = g_cur;
    depth++; g_in_irq++;
    rt_call(&cc, fn);
    g_in_irq--; depth--;
    u32 r = (u32)cc.r[2].ud[0];
    cc = saved;
    if (g_in_irq == 0 && g_dmac_pending) deliver_pending_dmac();
    return r;
}
// The current EE thread sleeps until woken (used by the HLE RPC loop).
void kernel_sleep_current() { block_current(WAIT_SLEEP, 0); }

int g_in_irq_count() { return g_in_irq; }

void kernel_raise_intc(int cause) {
    g_intc_stat |= 1u << cause;
    g_intc_raised[cause & 15]++;
    if (!(g_intc_mask & (1u << cause))) return;
    for (int i = 0; i < (int)g_intc.size(); i++) {
        Handler& h = g_intc[i];
        if (h.used && h.enabled && h.cause == cause) { g_intc_called[cause & 15]++; call_handler(h.fn, h.gp, cause, h.arg, 0); }
    }
}

void kernel_raise_dmac(int ch) {
    if (!(g_dmac_mask & (1u << ch))) return;
    // Interrupts are masked while a handler runs: a DMA that a handler starts (and that our
    // instant DMA finishes immediately) interrupts only after the handler has returned.
    if (g_in_irq) { g_dmac_pending |= 1u << ch; return; }
    for (int i = 0; i < (int)g_dmac.size(); i++) {
        Handler& h = g_dmac[i];
        if (h.used && h.enabled && h.cause == ch) call_handler(h.fn, h.gp, ch, h.arg, 0);
    }
}

static void deliver_pending_dmac() {
    while (g_dmac_pending) {
        int ch = 0; while (!((g_dmac_pending >> ch) & 1)) ch++;
        g_dmac_pending &= ~(1u << ch);
        kernel_raise_dmac(ch);
    }
}

void kernel_vblank_tick() {
    if (g_in_irq) return;
    void iop_sync(); iop_sync();
    u64 now = rt_time_us();
    if (now < g_next_vblank_us) return;
    g_next_vblank_us = (now - g_next_vblank_us > VBLANK_US * 4) ? now + VBLANK_US : g_next_vblank_us + VBLANK_US;
    g_frame_count++;
    if (g_vsync_flag) wr32(g_vsync_flag, 1);
    if (g_vsync_csr) wr64(g_vsync_csr, hw_read64(0x12001000));
    kernel_raise_intc(2);   // VBLANK start
    gs_present_frame();
    // alarms (approximation: checked once per field)
    for (int i = 0; i < (int)g_alarms.size(); i++) {
        Alarm& a = g_alarms[i];
        if (a.used && now >= a.due_us) { a.used = false; call_handler(a.fn, a.gp, i, a.time, a.arg); }
    }
    kernel_raise_intc(3);   // VBLANK end
}

// ------------------------------------------------------------------ syscalls
#define A0 ((u32)c->r[4].ud[0])
#define A1 ((u32)c->r[5].ud[0])
#define A2 ((u32)c->r[6].ud[0])
#define A3 ((u32)c->r[7].ud[0])
#define T0 ((u32)c->r[8].ud[0])
#define RET(v) (c->r[2].ud[0] = S32((u32)(v)))

static int alloc_slot_threads() { for (int i = 2; i < (int)g_threads.size(); i++) if (!g_threads[i].used) return i; return -1; }
template <typename V> static int alloc_slot(V& v) { for (int i = 1; i < (int)v.size(); i++) if (!v[i].used) return i; return -1; }

void kernel_init(Ctx* main_ctx) {
    Thread& t = g_threads[1];
    t.used = true; t.id = 1; t.status = TS_RUN; t.prio = t.init_prio = 0;
    t.fiber = fiber_current_thread();
    (void)main_ctx;
    g_cur = 1;
    g_next_vblank_us = rt_time_us() + VBLANK_US;
}

static void sys_create_thread(Ctx* c) {
    int id = alloc_slot_threads();
    if (id < 0) { RET(-1); return; }
    Thread& t = g_threads[id];
    t = Thread();
    t.used = true; t.id = id; t.status = TS_DORMANT;
    t.entry = rd32(A0 + 4); t.stack = rd32(A0 + 8); t.stack_size = rd32(A0 + 12);
    t.gp = rd32(A0 + 16); t.init_prio = t.prio = (int)rd32(A0 + 20);
    t.attr = rd32(A0 + 28); t.option = rd32(A0 + 32);
    if (g_cfg.trace_syscalls) LOG("CreateThread %d entry=%08X prio=%d stack=%08X+%X", id, t.entry, t.prio, t.stack, t.stack_size);
    RET(id);
}

static void sys_start_thread(Ctx* c) {
    int id = (int)A0;
    if (id <= 0 || id >= (int)g_threads.size() || !g_threads[id].used) { RET(-1); return; }
    Thread& t = g_threads[id];
    memset(&t.ctx, 0, sizeof(Ctx));
    t.ctx.vf[0].f[3] = 1.0f;
    t.ctx.thread_id = id;
    t.arg = A1;
    t.ctx.r[4].ud[0] = S32(A1);
    t.ctx.r[28].ud[0] = S32(t.gp);
    t.ctx.r[29].ud[0] = S32(t.stack + t.stack_size - 0x20);
    t.ctx.r[31].ud[0] = S32(THREAD_EXIT_MAGIC);
    t.prio = t.init_prio;
    if (t.fiber && id != g_cur) { /* old fiber is abandoned; a fresh one restarts the entry */ t.fiber = nullptr; }
    ready(id);
    RET(0);
    reschedule();
}

void ee_syscall(Ctx* c) {
    s32 num = (s32)c->r[3].ud[0];
    u32 n = (u32)(num < 0 ? -num : num);
    if (g_cfg.trace_syscalls) LOG("syscall %s%02X a0=%08X a1=%08X (thread %d)", num < 0 ? "-" : "", n, A0, A1, g_cur);
    switch (n) {
    case 0x01: LOG("ResetEE"); RET(0); break;
    case 0x02: LOG("SetGsCrt interlace=%u mode=%u field=%u", A0, A1, A2); RET(0); break;
    case 0x04: LOG("Exit(%d)", (int)A0); exit((int)A0);
    case 0x06: case 0x07: LOG("LoadExecPS2/ExecPS2 %08X - not supported", A0); RET(-1); break;
    case 0x10: { // AddIntcHandler(cause, fn, next, arg)
        int id = alloc_slot(g_intc); Handler& h = g_intc[id];
        h.used = true; h.cause = (int)A0; h.fn = A1; h.arg = A3; h.gp = (u32)c->r[28].ud[0]; h.enabled = true;
        RET(id); break; }
    case 0x11: if (A1 < g_intc.size()) g_intc[A1].used = false; RET(0); break;
    case 0x12: { // AddDmacHandler(ch, fn, next, arg)
        int id = alloc_slot(g_dmac); Handler& h = g_dmac[id];
        h.used = true; h.cause = (int)A0; h.fn = A1; h.arg = A3; h.gp = (u32)c->r[28].ud[0]; h.enabled = true;
        RET(id); break; }
    case 0x13: if (A1 < g_dmac.size()) g_dmac[A1].used = false; RET(0); break;
    case 0x14: { u32 was = (g_intc_mask >> A0) & 1; g_intc_mask |= 1u << A0; RET(!was); break; }
    case 0x15: { u32 was = (g_intc_mask >> A0) & 1; g_intc_mask &= ~(1u << A0); RET(was); break; }
    case 0x16: { u32 was = (g_dmac_mask >> A0) & 1; g_dmac_mask |= 1u << A0; RET(!was); break; }
    case 0x17: { u32 was = (g_dmac_mask >> A0) & 1; g_dmac_mask &= ~(1u << A0); RET(was); break; }
    case 0x18: case 0x19: { // SetAlarm(time_hsync, fn, arg)
        int id = alloc_slot(g_alarms); if (id < 0) { RET(-1); break; }
        Alarm& a = g_alarms[id]; a.used = true; a.time = (u16)A0; a.fn = A1; a.arg = A2; a.gp = (u32)c->r[28].ud[0];
        a.due_us = rt_time_us() + (u64)A0 * 64;  // ~63.5us per NTSC hsync
        RET(id); break; }
    case 0x1A: case 0x1B: if (A0 < g_alarms.size()) g_alarms[A0].used = false; RET(0); break;
    case 0x20: sys_create_thread(c); break;
    case 0x21: if (A0 < g_threads.size() && g_threads[A0].status == TS_DORMANT) g_threads[A0].used = false; RET(0); break;
    case 0x22: sys_start_thread(c); break;
    case 0x23: case 0x24: { // ExitThread / ExitDeleteThread
        Thread& t = g_threads[g_cur]; t.status = TS_DORMANT; if (n == 0x24) t.used = false;
        int me = g_cur; reschedule();
        LOG("thread %d resumed after exit", me); RET(0); break; }
    case 0x25: case 0x26: // (i)TerminateThread
        if (A0 < g_threads.size() && (int)A0 != g_cur) { g_threads[A0].status = TS_DORMANT; g_threads[A0].fiber = nullptr; }
        RET(0); break;
    case 0x29: case 0x2A: { // (i)ChangeThreadPriority
        int id = A0 ? (int)A0 : g_cur; if (id >= (int)g_threads.size()) { RET(-1); break; }
        int old = g_threads[id].prio; g_threads[id].prio = (int)A1; g_threads[id].order = ++g_order;
        RET(old); if (num > 0) reschedule(); break; }
    case 0x2B: case 0x2C: { // (i)RotateThreadReadyQueue
        g_threads[g_cur].order = ++g_order;
        for (auto& t : g_threads) if (t.used && t.prio == (int)A0 && (t.status & TS_READY)) {}
        RET(0); if (num > 0) { g_yield = true; reschedule(); } break; }
    case 0x2D: case 0x2E: // (i)ReleaseWaitThread
        if (A0 < g_threads.size() && g_threads[A0].status == TS_WAIT) {
            if (g_threads[A0].wait == WAIT_SEMA) { auto& w = g_semas[g_threads[A0].wait_id].waiters; for (auto it = w.begin(); it != w.end(); ++it) if (*it == (int)A0) { w.erase(it); break; } }
            ready(A0);
        }
        RET(0); if (num > 0) reschedule(); break;
    case 0x2F: RET(g_cur); break;
    case 0x30: case 0x31: { // ReferThreadStatus(id, info*)
        int id = A0 ? (int)A0 : g_cur; Thread& t = g_threads[id];
        if (A1) { wr32(A1 + 0, t.status); wr32(A1 + 4, t.entry); wr32(A1 + 8, t.stack); wr32(A1 + 12, t.stack_size);
                  wr32(A1 + 16, t.gp); wr32(A1 + 20, t.init_prio); wr32(A1 + 24, t.prio); wr32(A1 + 28, t.attr);
                  wr32(A1 + 32, t.option); wr32(A1 + 36, t.wait); wr32(A1 + 40, t.wait_id); wr32(A1 + 44, t.wakeups); }
        RET(t.status); break; }
    case 0x32: { // SleepThread
        Thread& t = g_threads[g_cur];
        if (t.wakeups > 0) { t.wakeups--; RET(0); break; }
        block_current(WAIT_SLEEP, 0); RET(0); break; }
    case 0x33: case 0x34: { // (i)WakeupThread
        if (A0 >= g_threads.size()) { RET(-1); break; }
        Thread& t = g_threads[A0];
        if (t.status == TS_WAIT && t.wait == WAIT_SLEEP) ready(A0); else t.wakeups++;
        RET(0); if (num > 0) reschedule(); break; }
    case 0x35: case 0x36: { int id = A0 ? (int)A0 : g_cur; int w = g_threads[id].wakeups; g_threads[id].wakeups = 0; RET(w); break; }
    case 0x37: case 0x38: if (A0 < g_threads.size()) g_threads[A0].status |= TS_SUSPEND; RET(0); if (num > 0) reschedule(); break;
    case 0x39: case 0x3A: if (A0 < g_threads.size()) g_threads[A0].status &= ~TS_SUSPEND; RET(0); if (num > 0) reschedule(); break;
    case 0x3C: { // SetupThread(gp, stack, stack_size, args, root)
        u32 stack = A1, size = A2;
        if (stack == 0xFFFFFFFFu) stack = 0x02000000u - size;
        Thread& t = g_threads[1];
        t.stack = stack; t.stack_size = size; t.gp = A0; t.entry = T0;
        RET(stack + size - 0x2A0);
        break; }
    case 0x3D: { // SetupHeap(start, size)
        g_heap_end = (A1 == 0xFFFFFFFFu) ? g_threads[1].stack : A0 + A1;
        RET(g_heap_end); break; }
    case 0x3E: RET(g_heap_end); break;
    case 0x40: { // CreateSema(param*)
        int id = alloc_slot(g_semas); if (id < 0) { RET(-1); break; }
        Sema& s = g_semas[id]; s = Sema(); s.used = true;
        s.max = (int)rd32(A0 + 4); s.init = (int)rd32(A0 + 8); s.count = s.init;
        s.attr = rd32(A0 + 16); s.option = rd32(A0 + 20);
        RET(id); break; }
    case 0x41: if (A0 < g_semas.size()) { for (int w : g_semas[A0].waiters) ready(w); g_semas[A0].used = false; } RET(0); break;
    case 0x42: case 0x43: { // (i)SignalSema
        if (A0 >= g_semas.size() || !g_semas[A0].used) { RET(-1); break; }
        Sema& s = g_semas[A0];
        if (!s.waiters.empty()) { int w = s.waiters.front(); s.waiters.pop_front(); ready(w); }
        else s.count++;
        RET(A0); if (num > 0) reschedule(); break; }
    case 0x44: { // WaitSema
        if (A0 >= g_semas.size() || !g_semas[A0].used) { RET(-1); break; }
        Sema& s = g_semas[A0];
        if (s.count > 0) { s.count--; RET(A0); break; }
        s.waiters.push_back(g_cur);
        block_current(WAIT_SEMA, A0);
        RET(A0); break; }
    case 0x45: case 0x46: { // (i)PollSema
        if (A0 >= g_semas.size() || !g_semas[A0].used) { RET(-1); break; }
        Sema& s = g_semas[A0];
        if (s.count > 0) { s.count--; RET(A0); } else RET(-419);  // KE_SEMA_ZERO
        break; }
    case 0x47: case 0x48: { // ReferSemaStatus
        Sema& s = g_semas[A0 < g_semas.size() ? A0 : 0];
        wr32(A1 + 0, s.count); wr32(A1 + 4, s.max); wr32(A1 + 8, s.init); wr32(A1 + 12, (u32)s.waiters.size());
        wr32(A1 + 16, s.attr); wr32(A1 + 20, s.option); RET(A0); break; }
    case 0x5A: case 0x5B: case 0x5C: case 0x5D: RET(0); break; // Deci2 / misc
    case 0x64: case 0x68: RET(0); break;  // FlushCache / iFlushCache
    case 0x70: RET(hw_read32(0x12001010)); break;           // GsGetIMR
    case 0x71: hw_write32(0x12001010, A0); RET(0); break;    // GsPutIMR
    case 0x73: g_vsync_flag = A0; g_vsync_csr = A1; RET(0); break; // SetVSyncFlag
    case 0x74: RET(0); break;                                 // SetSyscall
    case 0x76: RET(-1); break;                                // SifDmaStat: finished
    case 0x77: case 0x78: RET(1); break;                      // SifSetDma / SifSetDChain (HLE'd at lib level)
    case 0x79: RET(1); break; case 0x7A: RET(0x60000); break; // SifSetReg / SifGetReg
    case 0x7C: RET(0); break;                                 // Deci2Call
    case 0x7E: RET(0); break;                                 // MachineType
    case 0x7F: RET(0x02000000); break;                        // GetMemorySize
    case 0x3F: case 0x4C: case 0x4D: RET(0); break;
    case 0x61: g_dispatch_disabled = false; RET(0); break;    // EnableDispatchThread? (best effort)
    default:
        LOG("unhandled syscall %s0x%X at %08X (a0=%08X a1=%08X)", num < 0 ? "-" : "", n, c->pc, A0, A1);
        RET(0);
    }
    kernel_vblank_tick();
    kernel_check_preempt();
}

void ee_eret(Ctx*) {}

[[noreturn]] void ee_thread_exit_trampoline(Ctx* c) {
    c->r[3].ud[0] = 0x23;
    ee_syscall(c);
    FATAL("returned from ExitThread");
}

// Blocks the calling thread until the next vertical blank (replaces the SDK's busy-wait).
void kernel_wait_vblank() {
    u32 target = g_frame_count + 1;
    while (g_frame_count < target) {
        u64 now = rt_time_us();
        if (now < g_next_vblank_us) {
            u64 wait = g_next_vblank_us - now;
#ifdef _WIN32
            { TScope ts_(T_SLEEP); Sleep((DWORD)(wait / 1000)); }
#else
            struct timespec ts = { (time_t)(wait / 1000000), (long)(wait % 1000000) * 1000 };
            { TScope ts_(T_SLEEP); nanosleep(&ts, nullptr); }
#endif
        }
        kernel_vblank_tick();
        kernel_check_preempt();
    }
}

// Polling loops (waiting for a flag an interrupt handler sets, or for hardware to go idle)
// call this. It delivers due interrupts and, if the loop keeps spinning, sleeps until the
// next vblank so we do not burn a CPU core.
void kernel_check_preempt();
#include <map>
std::map<u32, u64> g_spin_sleeps;   // which polling loops actually had to sleep (debugging)
int g_spin_debug = 0;
void ee_spin(Ctx* c, u32 pc) {
    if (g_spin_debug > 0) {
        g_spin_debug--;
        LOG("spin pc=%08X thread=%d cur=%d in_irq=%d r2=%08X r3=%08X [r3]=%08X r5=%08X ra=%08X sp=%08X", pc, c->thread_id, g_cur, g_in_irq,
            (u32)c->r[2].ud[0], (u32)c->r[3].ud[0], rd32((u32)c->r[3].ud[0]), (u32)c->r[5].ud[0], (u32)c->r[31].ud[0], (u32)c->r[29].ud[0]);
    }
    // A real polling loop re-reads memory with no other effect: its registers are identical on
    // every pass. Loops that make progress (searching a table, counting down) only look like
    // polling to the recompiler; they must not be slowed down by the sleeps below.
    static u32 last_pc = 0, cheap = 0;
    static u64 last_hash = 0;
    u64 h = 0;
    for (int i = 1; i < 26; i++) h = h * 0x9E3779B97F4A7C15ull + c->r[i].ud[0];
    bool same = pc == last_pc && h == last_hash;
    last_pc = pc; last_hash = h;
    if (!same) {
        if ((++cheap & 255) == 0) { kernel_vblank_tick(); kernel_check_preempt(); }
        return;
    }
    static u32 spins = 0;
    static u64 total = 0;
    static const bool mfifodbg = getenv("CT3_MFIFODBG") != nullptr;
    if (mfifodbg && (++total % 200000) == 0) { void mfifo_debug(const char*); char b[32]; snprintf(b, sizeof b, "spin %08X", pc); mfifo_debug(b); }
    kernel_vblank_tick();
    kernel_check_preempt();
    if (++spins >= 2000) {
        spins = 0;
        u64 now = rt_time_us();
        if (now < g_next_vblank_us) {
            u64 wait = g_next_vblank_us - now;
            g_spin_sleeps[pc]++;
#ifdef _WIN32
            { TScope ts_(T_SLEEP); Sleep((DWORD)(wait / 1000)); }
#else
            struct timespec ts = { 0, (long)wait * 1000 };
            { TScope ts_(T_SLEEP); nanosleep(&ts, nullptr); }
#endif
        }
        kernel_vblank_tick();
        kernel_check_preempt();
    }
}

void kernel_dump_threads() {
    static const char* wn[] = {"-", "sleep", "sema"};
    for (int i = 1; i < (int)g_threads.size(); i++) {
        Thread& t = g_threads[i];
        if (!t.used) continue;
        LOG("  thread %d entry=%08X prio=%d status=%X wait=%s(%d) wakeups=%d%s", i, t.entry, t.prio, t.status,
            wn[t.wait], t.wait_id, t.wakeups, i == g_cur ? " <- current" : "");
    }
    for (int i = 1; i < (int)g_semas.size(); i++)
        if (g_semas[i].used && !g_semas[i].waiters.empty())
            LOG("  sema %d count=%d waiters=%zu", i, g_semas[i].count, g_semas[i].waiters.size());
}

// Called at safe points (syscalls, polling loops, vsync waits): if an interrupt handler
// made a higher-priority thread runnable, switch to it now (this is how the real kernel
// preempts on return from an interrupt).
void kernel_check_preempt() {
    if (g_in_irq || !g_need_resched) return;
    g_need_resched = false;
    Thread& cur = g_threads[g_cur];
    int n = pick_next();
    if (n >= 0 && n != g_cur && g_threads[n].prio < cur.prio) reschedule();
}

#ifdef CT3_PROFILE
extern const unsigned g_prof_count;
extern const char* const g_prof_names[];
extern unsigned g_prof[];
// Prints the guest functions that ran since the last call, most-called first.
void prof_dump(const char* why) {
    static std::vector<unsigned> last;
    if (last.size() != g_prof_count) last.assign(g_prof_count, 0);
    std::vector<std::pair<unsigned, unsigned>> d;
    for (unsigned i = 0; i < g_prof_count; i++) if (g_prof[i] != last[i]) { d.push_back({g_prof[i] - last[i], i}); last[i] = g_prof[i]; }
    std::sort(d.begin(), d.end(), [](auto& a, auto& b) { return a.first > b.first; });
    LOG("--- profile (%s): %zu functions active ---", why, d.size());
    for (size_t k = 0; k < d.size(); k++) LOG("  %8u  %s", d[k].first, g_prof_names[d[k].second]);
}
#else
void prof_dump(const char*) {}
#endif

void spin_dump() {
    std::vector<std::pair<u64, u32>> v;
    for (auto& kv : g_spin_sleeps) v.push_back({kv.second, kv.first});
    std::sort(v.rbegin(), v.rend());
    LOG("--- polling loops that slept (last window) ---");
    for (size_t k = 0; k < v.size() && k < 8; k++) {
        const FuncEntry* best = nullptr;
        for (unsigned i = 0; i < g_func_count; i++) if (g_func_table[i].addr <= v[k].second) best = &g_func_table[i];
        LOG("  %6llu sleeps at %08X in %s", (unsigned long long)v[k].first, v[k].second, best ? best->name : "?");
    }
    g_spin_sleeps.clear();
}

void kernel_debug_state() {
    LOG("  kernel: in_irq=%d intc_mask=%08X intc_stat=%08X dmac_mask=%08X dispatch_disabled=%d frame=%u vsync-counter=%08X",
        g_in_irq, g_intc_mask, g_intc_stat, g_dmac_mask, (int)g_dispatch_disabled, g_frame_count, rd32(0x01C8D730));
    extern int g_spin_debug; g_spin_debug = 5;
    {   const u32 gp = 0x0193F5F0u;   // the game's _gp
        LOG("  loader: ads_state(gp+17044)=%d fs_loading(gp+13696)=%d cdlock(gp+17048)=%08X iopstat(gp+17488): +0=%08X +64=%08X +80=%08X  flslot=%d",
            (s32)rd32(gp + 17044), (s32)rd32(gp + 13696), rd32(gp + 17048), rd32(gp + 17488), rd32(gp + 17488 + 64), rd32(gp + 17488 + 80), (s32)rd32(gp - 4828));
    }
    LOG("  vblank irq raised %llu, handlers called %llu; vsync wait flag(0192E790)=%08X", (unsigned long long)g_intc_raised[2],
        (unsigned long long)g_intc_called[2], rd32(0x0192E790));
    for (int i = 1; i < (int)g_intc.size(); i++)
        if (g_intc[i].used) LOG("  intc handler %d: cause %d fn %08X enabled %d", i, g_intc[i].cause, g_intc[i].fn, (int)g_intc[i].enabled);
}
