// IOP emulation: R3000A interpreter, IRX loader/linker and a replacement IOP kernel.
//
// Only the sound modules run for real (LIBSD, SDRDRV, MODHSYN, MODMIDI, MODMSIN, SNDDRV);
// the rest of the IOP (pads, memory card, CD/DVD file system) stays high-level on the EE side.
// The kernel libraries those modules import (loadcore, sysmem, intrman, thbase, thsemap,
// thevent, sifman, sifcmd, stdio, sysclib, ioman, cdvdman, timrman) are implemented here.
//
// Time: the IOP runs at 36.864 MHz of emulated time, kept in step with the wall clock by
// iop_sync(). Threads are scheduled by priority; hardware timers, alarms, thread delays and
// SPU2 sample generation are events on that timeline.
#include "iop.h"
#include "ee.h"
#include <vector>
#include <map>
#include <set>
#include <cstring>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <algorithm>
#include <thread>
#include <chrono>

bool disc_find(const std::string& name, u32* lsn, u32* size);
bool disc_read_sectors(u32 lsn, u32 count, void* dst);
u32 kernel_call_ee(u32 fn, u32 gp, u32 a0, u32 a1, u32 a2);

namespace {

const u64 IOP_HZ = 36864000;
const u32 CYCLES_PER_SAMPLE = 768;           // 36.864 MHz / 48 kHz
const u32 SPU_BATCH = 32;                    // samples generated per SPU2 event
const u32 RET_MAGIC = 0xBFC7FF00u;           // return address of nested guest calls
const u32 THREAD_EXIT_MAGIC = 0xBFC7FF10u;   // return address of thread entry functions
const u32 RPC_RET_MAGIC = 0xBFC7FF20u;       // return address of RPC server functions
const u32 HLE_CODE = 0x80000;                // syscall code base for HLE stubs

u8 g_iram[IOP_RAM_SIZE];
u8 g_spad[1024];
bool g_on = false;
bool g_inside = false;                       // re-entrancy guard (IOP -> EE -> IOP)
u64 g_cycles = 0;
u64 g_start_us = 0;
bool g_trace = false;

struct Cpu { u32 r[32]; u32 hi, lo, pc, npc; };

// ------------------------------------------------------------------ memory
u32 hw_read32(u32 p);
void hw_write32(u32 p, u32 v);

inline u8* ptr(u32 a) {
    u32 p = a & 0x1FFFFFFF;
    if (p < 0x00800000) return &g_iram[p & (IOP_RAM_SIZE - 1)];
    if (p >= 0x1F800000 && p < 0x1F800400) return &g_spad[p & 0x3FF];
    return nullptr;
}
inline bool is_spu(u32 p) { return p >= 0x1F900000 && p < 0x1F900800; }
u8 r8(u32 a) { if (u8* p = ptr(a)) return *p; u32 p = a & 0x1FFFFFFF;
    if (is_spu(p)) return (u8)(spu2_read((p - 0x1F900000) & ~1u) >> ((p & 1) * 8));
    return (u8)(hw_read32(p & ~3u) >> ((p & 3) * 8)); }
u16 r16(u32 a) { if (u8* p = ptr(a)) { u16 v; memcpy(&v, p, 2); return v; } u32 p = a & 0x1FFFFFFF;
    if (is_spu(p)) return spu2_read(p - 0x1F900000);
    return (u16)(hw_read32(p & ~3u) >> ((p & 2) * 8)); }
u32 r32(u32 a) { if (u8* p = ptr(a)) { u32 v; memcpy(&v, p, 4); return v; } u32 p = a & 0x1FFFFFFF;
    if (is_spu(p)) return spu2_read(p - 0x1F900000) | ((u32)spu2_read(p - 0x1F900000 + 2) << 16);
    return hw_read32(p); }
void w8(u32 a, u8 v) { if (u8* p = ptr(a)) { *p = v; return; } u32 p = a & 0x1FFFFFFF;
    if (is_spu(p)) return;   // byte writes to the SPU2 are not used
    u32 sh = (p & 3) * 8; hw_write32(p & ~3u, (hw_read32(p & ~3u) & ~(0xFFu << sh)) | ((u32)v << sh)); }
void w16(u32 a, u16 v) { if (u8* p = ptr(a)) { memcpy(p, &v, 2); return; } u32 p = a & 0x1FFFFFFF;
    if (is_spu(p)) { spu2_write(p - 0x1F900000, v); return; }
    u32 sh = (p & 2) * 8; hw_write32(p & ~3u, (hw_read32(p & ~3u) & ~(0xFFFFu << sh)) | ((u32)v << sh)); }
void w32(u32 a, u32 v) { if (u8* p = ptr(a)) { memcpy(p, &v, 4); return; } u32 p = a & 0x1FFFFFFF;
    if (is_spu(p)) { spu2_write(p - 0x1F900000, (u16)v); spu2_write(p - 0x1F900000 + 2, (u16)(v >> 16)); return; }
    if (p >= 0x1FFE0000) return;   // cache control
    hw_write32(p, v); }
std::string rstr(u32 a, size_t max = 256) {
    std::string s; for (size_t i = 0; i < max; i++) { char ch = (char)r8(a + (u32)i); if (!ch) break; s += ch; } return s; }

// ------------------------------------------------------------------ DMA controller (SPU2 channels)
struct DmaCh { u32 madr, bcr, chcr; };
DmaCh g_dma4, g_dma7;
u32 g_dpcr = 0, g_dicr = 0, g_dpcr2 = 0, g_dicr2 = 0;

u32 hw_read32(u32 p) {
    switch (p) {
    case 0x1F8010C0: return g_dma4.madr; case 0x1F8010C4: return g_dma4.bcr; case 0x1F8010C8: return g_dma4.chcr;
    case 0x1F801500: return g_dma7.madr; case 0x1F801504: return g_dma7.bcr; case 0x1F801508: return g_dma7.chcr;
    case 0x1F8010F0: return g_dpcr; case 0x1F8010F4: return g_dicr;
    case 0x1F801570: return g_dpcr2; case 0x1F801574: return g_dicr2;
    }
    static std::set<u32> seen; if (seen.insert(p).second) LOG("IOP: read of unhandled register %08X", p);
    return 0;
}
void dma_kick(int core, DmaCh& ch) {
    if (!(ch.chcr & 0x01000000)) return;
    u32 bs = ch.bcr & 0xFFFF, bc = ch.bcr >> 16;
    u32 bytes = (bs ? bs : 1) * 4 * (bc ? bc : 1);
    spu2_dma_start(core, ch.madr & (IOP_RAM_SIZE - 1), bytes, (ch.chcr & 1) != 0);
}
void hw_write32(u32 p, u32 v) {
    switch (p) {
    case 0x1F8010C0: g_dma4.madr = v; return; case 0x1F8010C4: g_dma4.bcr = v; return;
    case 0x1F8010C8: g_dma4.chcr = v; dma_kick(0, g_dma4); return;
    case 0x1F801500: g_dma7.madr = v; return; case 0x1F801504: g_dma7.bcr = v; return;
    case 0x1F801508: g_dma7.chcr = v; dma_kick(1, g_dma7); return;
    case 0x1F8010F0: g_dpcr = v; return; case 0x1F8010F4: g_dicr = v; return;
    case 0x1F801570: g_dpcr2 = v; return; case 0x1F801574: g_dicr2 = v; return;
    }
    static std::set<u32> seen; if (seen.insert(p).second) LOG("IOP: write of unhandled register %08X = %08X", p, v);
}

// ------------------------------------------------------------------ memory allocator (sysmem)
struct Block { u32 addr, size; bool used; };
std::vector<Block> g_blocks;
const u32 HEAP_START = 0x00020000;
void heap_init() { g_blocks.clear(); g_blocks.push_back({HEAP_START, IOP_RAM_SIZE - HEAP_START, false}); }
u32 heap_alloc(u32 size, int mode = 0, u32 want = 0) {
    size = (size + 255) & ~255u;
    if (!size) size = 256;
    auto take = [&](size_t i, u32 at) -> u32 {
        Block b = g_blocks[i];
        std::vector<Block> nb;
        if (at > b.addr) nb.push_back({b.addr, at - b.addr, false});
        nb.push_back({at, size, true});
        if (at + size < b.addr + b.size) nb.push_back({at + size, b.addr + b.size - at - size, false});
        g_blocks.erase(g_blocks.begin() + i);
        g_blocks.insert(g_blocks.begin() + i, nb.begin(), nb.end());
        return at;
    };
    if (mode == 2) {
        for (size_t i = 0; i < g_blocks.size(); i++)
            if (!g_blocks[i].used && want >= g_blocks[i].addr && want + size <= g_blocks[i].addr + g_blocks[i].size) return take(i, want & ~255u);
        return 0;
    }
    if (mode == 1) {
        for (size_t i = g_blocks.size(); i-- > 0;)
            if (!g_blocks[i].used && g_blocks[i].size >= size) return take(i, g_blocks[i].addr + g_blocks[i].size - size);
        return 0;
    }
    for (size_t i = 0; i < g_blocks.size(); i++)
        if (!g_blocks[i].used && g_blocks[i].size >= size) return take(i, g_blocks[i].addr);
    return 0;
}
void heap_free(u32 addr) {
    for (size_t i = 0; i < g_blocks.size(); i++)
        if (g_blocks[i].used && g_blocks[i].addr == addr) {
            g_blocks[i].used = false;
            if (i + 1 < g_blocks.size() && !g_blocks[i + 1].used) { g_blocks[i].size += g_blocks[i + 1].size; g_blocks.erase(g_blocks.begin() + i + 1); }
            if (i > 0 && !g_blocks[i - 1].used) { g_blocks[i - 1].size += g_blocks[i].size; g_blocks.erase(g_blocks.begin() + i); }
            return;
        }
}
u32 heap_max_free() { u32 m = 0; for (auto& b : g_blocks) if (!b.used) m = std::max(m, b.size); return m; }
u32 heap_total_free() { u32 m = 0; for (auto& b : g_blocks) if (!b.used) m += b.size; return m; }

// ------------------------------------------------------------------ threads
enum { THS_RUN = 1, THS_READY = 2, THS_WAIT = 4, THS_SUSPEND = 8, THS_DORMANT = 16 };
enum { W_NONE = 0, W_SLEEP = 1, W_DELAY = 2, W_SEMA = 3, W_EVENT = 4, W_RPC = 5 };
struct Thread {
    bool used = false;
    int status = THS_DORMANT, prio = 0, init_prio = 0;
    u32 entry = 0, stack = 0, stack_size = 0, gp = 0, attr = 0, option = 0;
    Cpu c = {};
    int wait = W_NONE, wait_id = 0;
    u64 wake = 0, seq = 0;
    u32 wakeups = 0;
    u32 ev_bits = 0, ev_mode = 0, ev_res = 0;
    // RPC service
    bool rpc_busy = false; Cpu rpc_saved = {}; u32 rpc_result = 0;
};
std::vector<Thread> g_th(64);
int g_cur = 0;                 // running thread (0 = none / idle)
u64 g_seq = 0;
bool g_resched = false;
int g_nested = 0;              // nested guest calls in progress (interrupt handlers, ...)
bool g_blocked = false;        // the current HLE call put the thread to sleep

int new_thread() { for (int i = 1; i < (int)g_th.size(); i++) if (!g_th[i].used) return i; g_th.push_back(Thread()); return (int)g_th.size() - 1; }
void make_ready(int id) { Thread& t = g_th[id]; t.status = THS_READY; t.wait = W_NONE; t.seq = ++g_seq; g_resched = true; }
void block(int wait, int wait_id) {
    if (g_nested || !g_cur) { LOG("IOP: blocking call (wait %d) outside a thread ignored", wait); return; }
    Thread& t = g_th[g_cur];
    t.status = THS_WAIT; t.wait = wait; t.wait_id = wait_id;
    g_blocked = true; g_resched = true;
}

struct Sema { bool used = false; int count = 0, max = 0; u32 attr = 0; std::vector<int> waiters; };
std::vector<Sema> g_sema(64);
struct EventFlag { bool used = false; u32 bits = 0, attr = 0; std::vector<int> waiters; };
std::vector<EventFlag> g_evf(64);

// ------------------------------------------------------------------ timeline events
struct Timer { bool used = false, running = false; u32 handler = 0, arg = 0, gp = 0, compare = 0, prescale = 1; u64 due = 0; };
std::vector<Timer> g_timers(8);
struct Alarm { bool used = false; u32 handler = 0, arg = 0, gp = 0; u64 due = 0; };
std::vector<Alarm> g_alarms(32);
struct Sched { u64 at; int what; };
std::vector<Sched> g_sched;
u64 g_next_spu = 0;

// ------------------------------------------------------------------ interrupts (intrman)
struct IntrHandler { u32 func = 0, arg = 0, gp = 0, mode = 0; bool enabled = false; };
IntrHandler g_intr[64];
u64 g_intr_pending = 0;
bool g_intr_off = false;       // CpuSuspendIntr / CpuDisableIntr
int g_in_intr = 0;

// ------------------------------------------------------------------ interpreter
u32 call_guest(u32 fn, u32 gp, u32 a0, u32 a1, u32 a2, u32 a3);

struct HleFn { const char* name; void (*fn)(Cpu&); };
std::vector<HleFn> g_hle;
std::map<std::string, std::map<int, int>> g_hle_libs;   // library -> index -> g_hle slot

void hle_call(Cpu& c, u32 code) {
    u32 id = code - HLE_CODE;
    if (id >= g_hle.size()) { LOG("IOP: bad HLE id %u", id); c.pc = c.r[31]; c.npc = c.pc + 4; return; }
    g_blocked = false;
    u32 ra = c.r[31];
    if (g_trace) LOG("IOP hle %s(%08X, %08X, %08X, %08X) ra=%08X", g_hle[id].name, c.r[4], c.r[5], c.r[6], c.r[7], ra);
    g_hle[id].fn(c);
    c.pc = ra; c.npc = ra + 4;   // return to the caller (also when the thread blocked: resumes there)
}

void exception(Cpu& c, const char* what, u32 pc) {
    static int n = 0;
    if (n++ < 20) LOG("IOP: %s at %08X (thread %d)", what, pc, g_cur);
}

// Runs c until the cycle budget is used up, the thread blocks, or a magic address is hit.
// Returns the magic address reached (or 0).
u32 run(Cpu& c, u64 until, bool is_thread) {
    u32* R = c.r;
    while (g_cycles < until) {
        u32 pc = c.pc;
        if ((pc & 0xFFFFFF00u) == 0xBFC7FF00u) return pc;
        u32 op;
        if (u8* p = ptr(pc)) memcpy(&op, p, 4); else { exception(c, "fetch from unmapped address", pc); return RET_MAGIC; }
        c.pc = c.npc; c.npc += 4;
        g_cycles += 2;
        u32 rs = (op >> 21) & 31, rt = (op >> 16) & 31, rd = (op >> 11) & 31, sa = (op >> 6) & 31;
        s32 imm = (s16)(op & 0xFFFF); u32 uimm = op & 0xFFFF;
        switch (op >> 26) {
        case 0x00:
            switch (op & 63) {
            case 0x00: if (rd) R[rd] = R[rt] << sa; break;
            case 0x02: if (rd) R[rd] = R[rt] >> sa; break;
            case 0x03: if (rd) R[rd] = (u32)((s32)R[rt] >> sa); break;
            case 0x04: if (rd) R[rd] = R[rt] << (R[rs] & 31); break;
            case 0x06: if (rd) R[rd] = R[rt] >> (R[rs] & 31); break;
            case 0x07: if (rd) R[rd] = (u32)((s32)R[rt] >> (R[rs] & 31)); break;
            case 0x08: c.npc = R[rs]; break;                                   // jr
            case 0x09: { u32 t = R[rs]; if (rd) R[rd] = pc + 8; c.npc = t; break; }  // jalr
            case 0x0C: {                                                       // syscall
                u32 code = (op >> 6) & 0xFFFFF;
                if (code >= HLE_CODE) {
                    hle_call(c, code);
                    if (is_thread && (g_blocked || g_resched)) return 0;
                } else exception(c, "syscall", pc);
                break; }
            case 0x0D: exception(c, "break", pc); break;
            case 0x10: if (rd) R[rd] = c.hi; break;
            case 0x11: c.hi = R[rs]; break;
            case 0x12: if (rd) R[rd] = c.lo; break;
            case 0x13: c.lo = R[rs]; break;
            case 0x18: { s64 m = (s64)(s32)R[rs] * (s32)R[rt]; c.lo = (u32)m; c.hi = (u32)(m >> 32); break; }
            case 0x19: { u64 m = (u64)R[rs] * R[rt]; c.lo = (u32)m; c.hi = (u32)(m >> 32); break; }
            case 0x1A: { s32 a = (s32)R[rs], b = (s32)R[rt];
                if (b == 0) { c.lo = a >= 0 ? 0xFFFFFFFFu : 1; c.hi = (u32)a; }
                else if (a == (s32)0x80000000 && b == -1) { c.lo = 0x80000000u; c.hi = 0; }
                else { c.lo = (u32)(a / b); c.hi = (u32)(a % b); } break; }
            case 0x1B: { u32 a = R[rs], b = R[rt]; if (b == 0) { c.lo = 0xFFFFFFFFu; c.hi = a; } else { c.lo = a / b; c.hi = a % b; } break; }
            case 0x20: case 0x21: if (rd) R[rd] = R[rs] + R[rt]; break;
            case 0x22: case 0x23: if (rd) R[rd] = R[rs] - R[rt]; break;
            case 0x24: if (rd) R[rd] = R[rs] & R[rt]; break;
            case 0x25: if (rd) R[rd] = R[rs] | R[rt]; break;
            case 0x26: if (rd) R[rd] = R[rs] ^ R[rt]; break;
            case 0x27: if (rd) R[rd] = ~(R[rs] | R[rt]); break;
            case 0x2A: if (rd) R[rd] = (s32)R[rs] < (s32)R[rt]; break;
            case 0x2B: if (rd) R[rd] = R[rs] < R[rt]; break;
            default: exception(c, "unknown SPECIAL op", pc); break;
            }
            break;
        case 0x01: {
            bool cond = (s32)R[rs] < 0;
            if (rt & 1) cond = !cond;                        // bgez / bgezal
            if ((rt & 0x1E) == 0x10) R[31] = pc + 8;         // bltzal / bgezal link
            if (cond) c.npc = pc + 4 + ((u32)imm << 2);
            break; }
        case 0x02: c.npc = (pc & 0xF0000000u) | ((op & 0x3FFFFFF) << 2); break;
        case 0x03: R[31] = pc + 8; c.npc = (pc & 0xF0000000u) | ((op & 0x3FFFFFF) << 2); break;
        case 0x04: if (R[rs] == R[rt]) c.npc = pc + 4 + ((u32)imm << 2); break;
        case 0x05: if (R[rs] != R[rt]) c.npc = pc + 4 + ((u32)imm << 2); break;
        case 0x06: if ((s32)R[rs] <= 0) c.npc = pc + 4 + ((u32)imm << 2); break;
        case 0x07: if ((s32)R[rs] > 0) c.npc = pc + 4 + ((u32)imm << 2); break;
        case 0x08: case 0x09: if (rt) R[rt] = R[rs] + (u32)imm; break;
        case 0x0A: if (rt) R[rt] = (s32)R[rs] < imm; break;
        case 0x0B: if (rt) R[rt] = R[rs] < (u32)imm; break;
        case 0x0C: if (rt) R[rt] = R[rs] & uimm; break;
        case 0x0D: if (rt) R[rt] = R[rs] | uimm; break;
        case 0x0E: if (rt) R[rt] = R[rs] ^ uimm; break;
        case 0x0F: if (rt) R[rt] = uimm << 16; break;
        case 0x10:                                           // COP0
            if (rs == 0) { if (rt) R[rt] = (rd == 12) ? (g_intr_off ? 0u : 1u) : 0; }   // mfc0
            else if (rs == 4) { if (rd == 12) g_intr_off = !(R[rt] & 1); }               // mtc0 Status
            else if ((op & 63) == 0x10) { /* rfe */ }
            break;
        case 0x20: { u32 a = R[rs] + imm; u32 v = (u32)(s32)(s8)r8(a); if (rt) R[rt] = v; break; }
        case 0x21: { u32 a = R[rs] + imm; u32 v = (u32)(s32)(s16)r16(a); if (rt) R[rt] = v; break; }
        case 0x22: { u32 a = R[rs] + imm; u32 w = r32(a & ~3u); u32 sh = (3 - (a & 3)) * 8;
                     if (rt) R[rt] = (R[rt] & (0x00FFFFFFu >> (24 - sh))) | (w << sh); break; }   // lwl
        case 0x23: { u32 a = R[rs] + imm; u32 v = r32(a); if (rt) R[rt] = v; break; }
        case 0x24: { u32 a = R[rs] + imm; u32 v = r8(a); if (rt) R[rt] = v; break; }
        case 0x25: { u32 a = R[rs] + imm; u32 v = r16(a); if (rt) R[rt] = v; break; }
        case 0x26: { u32 a = R[rs] + imm; u32 w = r32(a & ~3u); u32 sh = (a & 3) * 8;
                     if (rt) R[rt] = (R[rt] & ~(0xFFFFFFFFu >> sh)) | (w >> sh); break; }        // lwr
        case 0x28: w8(R[rs] + imm, (u8)R[rt]); break;
        case 0x29: w16(R[rs] + imm, (u16)R[rt]); break;
        case 0x2A: { u32 a = R[rs] + imm; u32 al = a & ~3u; u32 w = r32(al); u32 sh = (3 - (a & 3)) * 8;   // swl
                     w = (w & ~(0xFFFFFFFFu >> sh)) | (R[rt] >> sh); w32(al, w); break; }
        case 0x2B: w32(R[rs] + imm, R[rt]); break;
        case 0x2E: { u32 a = R[rs] + imm; u32 al = a & ~3u; u32 w = r32(al); u32 sh = (a & 3) * 8;         // swr
                     u32 keep = sh ? (0xFFFFFFFFu >> (32 - sh)) : 0u;
                     w = (w & keep) | (R[rt] << sh); w32(al, w); break; }
        case 0x32: case 0x3A: break;                         // lwc2 / swc2 (no GTE on the PS2's IOP)
        default: exception(c, "unknown opcode", pc); break;
        }
        R[0] = 0;
    }
    return 0;
}

// Calls a guest function to completion on its own stack (interrupt handlers, callbacks).
u32 g_nest_stack = 0;
u32 call_guest(u32 fn, u32 gp, u32 a0, u32 a1, u32 a2, u32 a3) {
    Cpu c = {};
    c.r[4] = a0; c.r[5] = a1; c.r[6] = a2; c.r[7] = a3; c.r[28] = gp;
    c.r[29] = g_nest_stack + 0x4000 - 0x40 - (u32)g_nested * 0x1000;
    c.r[31] = RET_MAGIC;
    c.pc = fn; c.npc = fn + 4;
    g_nested++;
    u64 budget = g_cycles + 50000000;    // safety net against a runaway handler
    u32 m = run(c, budget, false);
    g_nested--;
    if (m != RET_MAGIC) LOG("IOP: nested call %08X did not return (stopped at %08X)", fn, c.pc);
    return c.r[2];
}

void deliver_interrupts() {
    if (g_intr_off || g_in_intr || !g_intr_pending) return;
    for (int line = 0; line < 64; line++) {
        if (!(g_intr_pending & (1ull << line))) continue;
        IntrHandler& h = g_intr[line];
        if (!h.func || !h.enabled) continue;
        g_intr_pending &= ~(1ull << line);
        g_in_intr++;
        call_guest(h.func, h.gp, h.arg, 0, 0, 0);
        g_in_intr--;
    }
}

// ------------------------------------------------------------------ scheduler
int pick_thread() {
    int best = 0;
    for (int i = 1; i < (int)g_th.size(); i++) {
        Thread& t = g_th[i];
        if (!t.used || !(t.status == THS_READY || t.status == THS_RUN)) continue;
        if (!best || t.prio < g_th[best].prio || (t.prio == g_th[best].prio && t.seq < g_th[best].seq)) best = i;
    }
    return best;
}

void wake_delays() {
    for (int i = 1; i < (int)g_th.size(); i++) {
        Thread& t = g_th[i];
        if (t.used && t.status == THS_WAIT && t.wait == W_DELAY && t.wake <= g_cycles) { t.c.r[2] = 0; make_ready(i); }
    }
}

u64 next_event() {
    u64 n = g_next_spu;
    for (auto& t : g_timers) if (t.used && t.running) n = std::min(n, t.due);
    for (auto& a : g_alarms) if (a.used) n = std::min(n, a.due);
    for (auto& s : g_sched) n = std::min(n, s.at);
    for (int i = 1; i < (int)g_th.size(); i++) {
        Thread& t = g_th[i];
        if (t.used && t.status == THS_WAIT && t.wait == W_DELAY) n = std::min(n, t.wake);
    }
    return n;
}

void process_events() {
    wake_delays();
    for (size_t i = 0; i < g_timers.size(); i++) {
        Timer& t = g_timers[i];
        if (!t.used || !t.running || t.due > g_cycles) continue;
        g_in_intr++;
        u32 next = call_guest(t.handler, t.gp, t.arg, 0, 0, 0);
        g_in_intr--;
        if (next == 0) t.running = false;
        else { t.compare = next; t.due += (u64)next * t.prescale; if (t.due <= g_cycles) t.due = g_cycles + (u64)next * t.prescale; }
    }
    for (size_t i = 0; i < g_alarms.size(); i++) {
        Alarm& a = g_alarms[i];
        if (!a.used || a.due > g_cycles) continue;
        g_in_intr++;
        u32 next = call_guest(a.handler, a.gp, a.arg, 0, 0, 0);
        g_in_intr--;
        if (next == 0) a.used = false; else a.due = g_cycles + next;
    }
    for (size_t i = 0; i < g_sched.size();) {
        if (g_sched[i].at <= g_cycles) { int w = g_sched[i].what; g_sched.erase(g_sched.begin() + i); spu2_event(w); }
        else i++;
    }
    while (g_next_spu <= g_cycles) { spu2_run(SPU_BATCH); g_next_spu += (u64)SPU_BATCH * CYCLES_PER_SAMPLE; }
    deliver_interrupts();
}

void thread_finished(int id) { Thread& t = g_th[id]; t.status = THS_DORMANT; t.wait = W_NONE; g_resched = true; }

// Runs threads and events up to the given time.
void advance(u64 target) {
    while (g_cycles < target) {
        process_events();
        u64 stop = std::min(target, next_event());
        if (stop <= g_cycles) stop = g_cycles + 1;
        while (g_cycles < stop) {
            int id = pick_thread();
            if (!id) { g_cycles = stop; break; }
            if (g_cur && g_cur != id && g_th[g_cur].status == THS_RUN) { g_th[g_cur].status = THS_READY; }
            g_cur = id;
            Thread& t = g_th[id];
            t.status = THS_RUN;
            g_resched = false;
            u32 m = run(t.c, stop, true);
            if (m == THREAD_EXIT_MAGIC) thread_finished(id);
            else if (m == RPC_RET_MAGIC) {
                t.rpc_result = t.c.r[2];
                t.c = t.rpc_saved;
                t.rpc_busy = false;
                t.status = THS_WAIT; t.wait = W_RPC;
            } else if (m == RET_MAGIC) { LOG("IOP: thread %d stopped (bad return)", id); thread_finished(id); }
            if (g_th[id].status == THS_RUN && g_resched) { g_th[id].status = THS_READY; g_th[id].seq = ++g_seq; }
            if (g_resched) { deliver_interrupts(); }
        }
    }
}

// ------------------------------------------------------------------ HLE helpers
#define A0 c.r[4]
#define A1 c.r[5]
#define A2 c.r[6]
#define A3 c.r[7]
#define ARG(n) ((n) < 4 ? c.r[4 + (n)] : r32(c.r[29] + 16 + ((n) - 4) * 4))
#define RET(v) (c.r[2] = (u32)(v))

std::string format(Cpu& c, u32 fmt, int first_arg) {
    std::string out;
    int an = first_arg;
    std::string f = rstr(fmt, 1024);
    for (size_t i = 0; i < f.size(); i++) {
        if (f[i] != '%') { out += f[i]; continue; }
        std::string spec = "%";
        i++;
        while (i < f.size() && strchr("-+ #0123456789.", f[i])) spec += f[i++];
        while (i < f.size() && (f[i] == 'l' || f[i] == 'h')) i++;
        if (i >= f.size()) break;
        char conv = f[i];
        char buf[512];
        if (conv == '%') { out += '%'; continue; }
        u32 v = ARG(an); an++;
        if (conv == 's') { spec += 's'; snprintf(buf, sizeof buf, spec.c_str(), rstr(v).c_str()); }
        else if (conv == 'c') { spec += 'c'; snprintf(buf, sizeof buf, spec.c_str(), (int)(v & 255)); }
        else if (strchr("dixXuop", conv)) { spec += (conv == 'p' ? 'x' : conv); snprintf(buf, sizeof buf, spec.c_str(), v); }
        else { buf[0] = 0; }
        out += buf;
    }
    return out;
}

void io_print(const std::string& s) {
    static std::string line;
    for (char ch : s) {
        if (ch == '\n') { LOG("IOP: %s", line.c_str()); line.clear(); }
        else if (ch != '\r') line += ch;
    }
    if (line.size() > 400) { LOG("IOP: %s", line.c_str()); line.clear(); }
}

// ------------------------------------------------------------------ modules / libraries
struct Library { std::string name; u32 table; };
std::map<std::string, Library> g_libs;
std::vector<std::string> g_loaded;

void reg(const char* lib, int idx, const char* name, void (*fn)(Cpu&)) {
    g_hle.push_back({name, fn});
    g_hle_libs[lib][idx] = (int)g_hle.size() - 1;
}

// --- loadcore
void k_nop(Cpu& c) { RET(0); }
void k_RegisterLibraryEntries(Cpu& c) {
    u32 t = A0;
    if (r32(t) != 0x41C00000) { LOG("IOP: RegisterLibraryEntries: bad table %08X", t); RET(-1); return; }
    std::string name; for (int i = 0; i < 8; i++) { char ch = (char)r8(t + 12 + i); if (ch) name += ch; }
    g_libs[name] = Library{name, t};
    LOG("IOP: library %s registered", name.c_str());
    RET(0);
}
// --- sysmem
void k_AllocSysMemory(Cpu& c) { u32 a = heap_alloc(A1, (int)A0, A2); if (!a) LOG("IOP: out of memory (%u bytes)", A1); RET(a); }
void k_FreeSysMemory(Cpu& c) { heap_free(A0); RET(0); }
void k_QueryMemSize(Cpu& c) { RET(IOP_RAM_SIZE); }
void k_QueryMaxFree(Cpu& c) { RET(heap_max_free()); }
void k_QueryTotalFree(Cpu& c) { RET(heap_total_free()); }
void k_Kprintf(Cpu& c) { io_print(format(c, A0, 1)); RET(0); }
// --- intrman
void k_RegisterIntrHandler(Cpu& c) { LOG("IOP: interrupt handler for line %d: %08X", (int)A0, A2); int l = (int)A0 & 63; g_intr[l].func = A2; g_intr[l].arg = A3; g_intr[l].mode = A1; g_intr[l].gp = c.r[28]; RET(0); }
void k_ReleaseIntrHandler(Cpu& c) { int l = (int)A0 & 63; g_intr[l].func = 0; RET(0); }
void k_EnableIntr(Cpu& c) { int l = (int)A0 & 63; g_intr[l].enabled = true; RET(0); deliver_interrupts(); }
void k_DisableIntr(Cpu& c) { int l = (int)A0 & 63; if (A1) w32(A1, g_intr[l].enabled ? (u32)l : 0); g_intr[l].enabled = false; RET(0); }
void k_CpuDisableIntr(Cpu& c) { RET(g_intr_off ? -102 : 0); g_intr_off = true; }
void k_CpuEnableIntr(Cpu& c) { g_intr_off = false; RET(0); deliver_interrupts(); }
void k_CpuSuspendIntr(Cpu& c) { if (A0) w32(A0, g_intr_off ? 1 : 0); RET(g_intr_off ? -102 : 0); g_intr_off = true; }
void k_CpuResumeIntr(Cpu& c) { g_intr_off = (A0 != 0); RET(0); deliver_interrupts(); }
void k_QueryIntrContext(Cpu& c) { RET(g_in_intr ? 1 : 0); }
// --- thbase
void k_CreateThread(Cpu& c) {
    u32 p = A0;
    int id = new_thread();
    Thread& t = g_th[id];
    t = Thread();
    t.used = true; t.attr = r32(p); t.option = r32(p + 4); t.entry = r32(p + 8); t.stack_size = r32(p + 12);
    t.init_prio = t.prio = (int)r32(p + 16); t.gp = c.r[28];
    t.stack = heap_alloc(t.stack_size, 1);
    t.status = THS_DORMANT;
    LOG("IOP: thread %d created (entry %08X, priority %d, stack %u)", id, t.entry, t.prio, t.stack_size);
    RET(id);
}
void k_DeleteThread(Cpu& c) { int id = (int)A0; if (id > 0 && id < (int)g_th.size() && g_th[id].used) { heap_free(g_th[id].stack); g_th[id].used = false; } RET(0); }
void start_thread(int id, u32 arg) {
    Thread& t = g_th[id];
    memset(&t.c, 0, sizeof t.c);
    t.c.pc = t.entry; t.c.npc = t.entry + 4;
    t.c.r[4] = arg; t.c.r[28] = t.gp; t.c.r[29] = t.stack + t.stack_size - 0x30; t.c.r[31] = THREAD_EXIT_MAGIC;
    t.prio = t.init_prio; t.wakeups = 0;
    make_ready(id);
}
void k_StartThread(Cpu& c) { int id = (int)A0; if (id <= 0 || id >= (int)g_th.size() || !g_th[id].used) { RET(-407); return; } start_thread(id, A1); RET(0); }
void k_ExitThread(Cpu& c) { if (g_cur) { thread_finished(g_cur); g_blocked = true; } RET(0); }
void k_TerminateThread(Cpu& c) { int id = (int)A0; if (id > 0 && id < (int)g_th.size()) { g_th[id].status = THS_DORMANT; g_th[id].wait = W_NONE; } RET(0); }
void k_ChangeThreadPriority(Cpu& c) {
    int id = A0 ? (int)A0 : g_cur;
    if (id > 0 && id < (int)g_th.size()) { g_th[id].prio = A1 ? (int)A1 : g_th[id].init_prio; g_resched = true; }
    RET(0);
}
void k_RotateThreadReadyQueue(Cpu& c) { if (g_cur) { g_th[g_cur].seq = ++g_seq; g_resched = true; } RET(0); }
void k_GetThreadId(Cpu& c) { RET(g_cur); }
void k_ReferThreadStatus(Cpu& c) {
    int id = A0 ? (int)A0 : g_cur;
    if (id <= 0 || id >= (int)g_th.size() || !g_th[id].used) { RET(-407); return; }
    Thread& t = g_th[id]; u32 p = A1;
    if (p) { w32(p, t.attr); w32(p + 4, t.option); w32(p + 8, t.status); w32(p + 12, t.entry); w32(p + 16, t.stack);
             w32(p + 20, t.stack_size); w32(p + 24, t.gp); w32(p + 28, t.init_prio); w32(p + 32, t.prio);
             w32(p + 36, t.wait); w32(p + 40, t.wait_id); w32(p + 44, t.wakeups); }
    RET(0);
}
void k_SleepThread(Cpu& c) { Thread& t = g_th[g_cur]; RET(0); if (t.wakeups) { t.wakeups--; return; } block(W_SLEEP, 0); }
void wakeup(int id) {
    if (id <= 0 || id >= (int)g_th.size() || !g_th[id].used) return;
    Thread& t = g_th[id];
    if (t.status == THS_WAIT && t.wait == W_SLEEP) { t.c.r[2] = 0; make_ready(id); } else t.wakeups++;
}
void k_WakeupThread(Cpu& c) { wakeup((int)A0); RET(0); }
void k_CancelWakeupThread(Cpu& c) { int id = A0 ? (int)A0 : g_cur; u32 n = g_th[id].wakeups; g_th[id].wakeups = 0; RET(n); }
void k_SuspendThread(Cpu& c) { RET(0); }
void k_ResumeThread(Cpu& c) { RET(0); }
void k_DelayThread(Cpu& c) {
    RET(0);
    if (g_nested || !g_cur) { g_cycles += (u64)A0 * IOP_HZ / 1000000; return; }
    g_th[g_cur].wake = g_cycles + std::max<u64>(1, (u64)A0 * IOP_HZ / 1000000);
    block(W_DELAY, 0);
}
void k_GetSystemTime(Cpu& c) { w32(A0, (u32)g_cycles); w32(A0 + 4, (u32)(g_cycles >> 32)); RET(0); }
void k_GetSystemTimeLow(Cpu& c) { RET((u32)g_cycles); }
void k_SetAlarm(Cpu& c) {
    u64 clk = r32(A0) | ((u64)r32(A0 + 4) << 32);
    for (auto& a : g_alarms) if (!a.used) { a.used = true; a.handler = A1; a.arg = A2; a.gp = c.r[28]; a.due = g_cycles + std::max<u64>(clk, 100); RET(0); return; }
    RET(-1);
}
void k_CancelAlarm(Cpu& c) { for (auto& a : g_alarms) if (a.used && a.handler == A0 && a.arg == A1) a.used = false; RET(0); }
void k_USec2SysClock(Cpu& c) { u64 v = (u64)A0 * IOP_HZ / 1000000; w32(A1, (u32)v); w32(A1 + 4, (u32)(v >> 32)); RET(0); }
void k_SysClock2USec(Cpu& c) {
    u64 clk = r32(A0) | ((u64)r32(A0 + 4) << 32);
    u64 us = clk * 1000000 / IOP_HZ;
    w32(A1, (u32)(us / 1000000)); w32(A2, (u32)(us % 1000000)); RET(0);
}
void k_GetSystemStatusFlag(Cpu& c) { RET(0); }
void k_GetThreadCurrentPriority(Cpu& c) { RET(g_cur ? g_th[g_cur].prio : 0); }
// --- thsemap
void k_CreateSema(Cpu& c) {
    for (int i = 1; i < (int)g_sema.size(); i++) if (!g_sema[i].used) {
        Sema& s = g_sema[i]; s = Sema(); s.used = true; s.attr = r32(A0); s.count = (int)r32(A0 + 8); s.max = (int)r32(A0 + 12);
        RET(i); return; }
    RET(-1);
}
void k_DeleteSema(Cpu& c) {
    int id = (int)A0; if (id <= 0 || id >= (int)g_sema.size()) { RET(-408); return; }
    for (int w : g_sema[id].waiters) { g_th[w].c.r[2] = (u32)-425; make_ready(w); }
    g_sema[id].used = false; RET(0);
}
void sema_signal(int id) {
    Sema& s = g_sema[id];
    if (!s.waiters.empty()) { int w = s.waiters.front(); s.waiters.erase(s.waiters.begin()); g_th[w].c.r[2] = 0; make_ready(w); }
    else if (s.count < s.max || s.max <= 0) s.count++;
}
void k_SignalSema(Cpu& c) { int id = (int)A0; if (id <= 0 || id >= (int)g_sema.size() || !g_sema[id].used) { RET(-408); return; } sema_signal(id); RET(0); }
void k_WaitSema(Cpu& c) {
    int id = (int)A0; if (id <= 0 || id >= (int)g_sema.size() || !g_sema[id].used) { RET(-408); return; }
    Sema& s = g_sema[id]; RET(0);
    if (s.count > 0) { s.count--; return; }
    if (g_nested || !g_cur) { LOG("IOP: WaitSema(%d) in interrupt context", id); return; }
    s.waiters.push_back(g_cur); block(W_SEMA, id);
}
void k_PollSema(Cpu& c) { int id = (int)A0; if (id <= 0 || id >= (int)g_sema.size()) { RET(-408); return; } Sema& s = g_sema[id]; if (s.count > 0) { s.count--; RET(0); } else RET(-419); }
void k_ReferSemaStatus(Cpu& c) { int id = (int)A0; Sema& s = g_sema[id]; if (A1) { w32(A1, s.attr); w32(A1 + 4, 0); w32(A1 + 8, 0); w32(A1 + 12, s.max); w32(A1 + 16, s.count); w32(A1 + 20, (u32)s.waiters.size()); } RET(0); }
// --- thevent
void k_CreateEventFlag(Cpu& c) {
    for (int i = 1; i < (int)g_evf.size(); i++) if (!g_evf[i].used) {
        EventFlag& e = g_evf[i]; e = EventFlag(); e.used = true; e.attr = r32(A0); e.bits = r32(A0 + 8); RET(i); return; }
    RET(-1);
}
void k_DeleteEventFlag(Cpu& c) { int id = (int)A0; for (int w : g_evf[id].waiters) { g_th[w].c.r[2] = (u32)-425; make_ready(w); } g_evf[id].used = false; RET(0); }
bool evf_match(u32 bits, u32 want, u32 mode) { return (mode & 1) ? (bits & want) != 0 : (bits & want) == want; }
void evf_check(int id) {
    EventFlag& e = g_evf[id];
    for (size_t i = 0; i < e.waiters.size();) {
        Thread& t = g_th[e.waiters[i]];
        if (evf_match(e.bits, t.ev_bits, t.ev_mode)) {
            if (t.ev_res) w32(t.ev_res, e.bits);
            if (t.ev_mode & 0x10) e.bits &= ~t.ev_bits;    // WEF_CLEAR
            t.c.r[2] = 0; make_ready(e.waiters[i]);
            e.waiters.erase(e.waiters.begin() + i);
        } else i++;
    }
}
void k_SetEventFlag(Cpu& c) { int id = (int)A0; if (id <= 0 || id >= (int)g_evf.size() || !g_evf[id].used) { RET(-409); return; } g_evf[id].bits |= A1; evf_check(id); RET(0); }
void k_ClearEventFlag(Cpu& c) { int id = (int)A0; if (id <= 0 || id >= (int)g_evf.size()) { RET(-409); return; } g_evf[id].bits &= A1; RET(0); }
void k_WaitEventFlag(Cpu& c) {
    int id = (int)A0; if (id <= 0 || id >= (int)g_evf.size() || !g_evf[id].used) { RET(-409); return; }
    EventFlag& e = g_evf[id]; RET(0);
    if (evf_match(e.bits, A1, A2)) { if (A3) w32(A3, e.bits); if (A2 & 0x10) e.bits &= ~A1; return; }
    if (g_nested || !g_cur) { LOG("IOP: WaitEventFlag(%d) in interrupt context", id); return; }
    Thread& t = g_th[g_cur]; t.ev_bits = A1; t.ev_mode = A2; t.ev_res = A3;
    e.waiters.push_back(g_cur); block(W_EVENT, id);
}
void k_PollEventFlag(Cpu& c) {
    int id = (int)A0; EventFlag& e = g_evf[id];
    if (evf_match(e.bits, A1, A2)) { if (A3) w32(A3, e.bits); if (A2 & 0x10) e.bits &= ~A1; RET(0); } else RET(-421);
}
void k_ReferEventFlagStatus(Cpu& c) { int id = (int)A0; if (A1) { w32(A1, g_evf[id].attr); w32(A1 + 4, 0); w32(A1 + 8, 0); w32(A1 + 12, g_evf[id].bits); w32(A1 + 16, (u32)g_evf[id].waiters.size()); } RET(0); }
// --- sifman
void k_sceSifSetDma(Cpu& c) {
    for (u32 i = 0; i < A1; i++) {
        u32 t = A0 + i * 16, src = r32(t), dst = r32(t + 4), size = r32(t + 8);
        for (u32 k = 0; k < size; k++) wr8(dst + k, r8(src + k));
    }
    static u32 id = 1; RET(id++);
}
void k_sceSifDmaStat(Cpu& c) { RET(-1); }
// --- sifcmd
struct RpcServer { u32 sid, func, buf, cfunc, cbuf, qd, gp; };
std::map<u32, RpcServer> g_servers;
std::map<u32, int> g_queue_thread;
struct EeServer { u32 func, buf, gp; };
std::map<u32, EeServer> g_ee_servers;

void k_sceSifInitRpc(Cpu& c) { RET(0); }
void k_sceSifBindRpc(Cpu& c) { u32 cd = A0; w32(cd + 4, A1); w32(cd + 36, 0x00001000 | 1); RET(0); }
void k_sceSifCallRpc(Cpu& c) {   // IOP -> EE
    u32 cd = ARG(0), fno = ARG(1), send = ARG(3), ssize = ARG(4), recv = ARG(5), rsize = ARG(6), endf = ARG(7), endp = ARG(8);
    u32 sid = r32(cd + 4);
    auto it = g_ee_servers.find(sid);
    if (it == g_ee_servers.end()) {
        static std::set<u32> seen; if (seen.insert(sid).second) LOG("IOP: RPC to EE server %08X which is not registered", sid);
    } else {
        EeServer& s = it->second;
        static const bool rpclog = getenv("CT3_RPCLOG") != nullptr;
        if (rpclog) LOG("IOP->EE RPC %08X fno=%08X send=%u recv=%u", sid, fno, ssize, rsize);
        for (u32 k = 0; k < ssize; k++) wr8(s.buf + k, r8(send + k));
        u32 res = kernel_call_ee(s.func, s.gp, fno, s.buf, ssize);
        if (recv && rsize && res) for (u32 k = 0; k < rsize; k++) w8(recv + k, rd8(res + k));
    }
    if (endf) call_guest(endf, c.r[28], endp, 0, 0, 0);
    RET(0);
}
void k_sceSifRegisterRpc(Cpu& c) {
    RpcServer s = {ARG(1), ARG(2), ARG(3), ARG(4), ARG(5), ARG(6), c.r[28]};
    g_servers[s.sid] = s;
    LOG("IOP: RPC server %08X registered (function %08X)", s.sid, s.func);
    RET(0);
}
void k_sceSifCheckStatRpc(Cpu& c) { RET(0); }
void k_sceSifSetRpcQueue(Cpu& c) { g_queue_thread[A0] = (int)A1; RET(0); }
void k_sceSifRpcLoop(Cpu& c) { RET(0); block(W_RPC, (int)A0); }
// --- stdio
void k_printf(Cpu& c) { io_print(format(c, A0, 1)); RET(0); }
// --- sysclib
void k_memcpy(Cpu& c) { for (u32 i = 0; i < A2; i++) w8(A0 + i, r8(A1 + i)); RET(A0); }
void k_memmove(Cpu& c) {
    if (A0 < A1) for (u32 i = 0; i < A2; i++) w8(A0 + i, r8(A1 + i));
    else for (u32 i = A2; i-- > 0;) w8(A0 + i, r8(A1 + i));
    RET(A0);
}
void k_memset(Cpu& c) { for (u32 i = 0; i < A2; i++) w8(A0 + i, (u8)A1); RET(A0); }
void k_bzero(Cpu& c) { for (u32 i = 0; i < A1; i++) w8(A0 + i, 0); RET(0); }
void k_memcmp(Cpu& c) { for (u32 i = 0; i < A2; i++) { int d = (int)r8(A0 + i) - (int)r8(A1 + i); if (d) { RET(d); return; } } RET(0); }
void k_strlen(Cpu& c) { u32 n = 0; while (r8(A0 + n)) n++; RET(n); }
void k_strcpy(Cpu& c) { u32 i = 0; u8 ch; do { ch = r8(A1 + i); w8(A0 + i, ch); i++; } while (ch); RET(A0); }
void k_strncpy(Cpu& c) { u32 i = 0; for (; i < A2 && r8(A1 + i); i++) w8(A0 + i, r8(A1 + i)); for (; i < A2; i++) w8(A0 + i, 0); RET(A0); }
void k_strcat(Cpu& c) { u32 n = 0; while (r8(A0 + n)) n++; u32 i = 0; u8 ch; do { ch = r8(A1 + i); w8(A0 + n + i, ch); i++; } while (ch); RET(A0); }
void k_strcmp(Cpu& c) { for (u32 i = 0;; i++) { int a = r8(A0 + i), b = r8(A1 + i); if (a != b || !a) { RET(a - b); return; } } }
void k_strncmp(Cpu& c) { for (u32 i = 0; i < A2; i++) { int a = r8(A0 + i), b = r8(A1 + i); if (a != b || !a) { RET(a - b); return; } } RET(0); }
void k_strchr(Cpu& c) { for (u32 i = 0;; i++) { u8 ch = r8(A0 + i); if (ch == (u8)A1) { RET(A0 + i); return; } if (!ch) { RET(0); return; } } }
void k_strrchr(Cpu& c) { u32 r = 0; for (u32 i = 0;; i++) { u8 ch = r8(A0 + i); if (ch == (u8)A1) r = A0 + i; if (!ch) break; } RET(r); }
void k_strstr(Cpu& c) {
    std::string h = rstr(A0, 4096), n = rstr(A1, 4096);
    size_t p = h.find(n); RET(p == std::string::npos ? 0 : A0 + (u32)p);
}
void k_strtol(Cpu& c) {
    std::string s = rstr(A0, 64); char* end = nullptr;
    long v = strtol(s.c_str(), &end, (int)A2);
    if (A1) w32(A1, A0 + (u32)(end - s.c_str()));
    RET((u32)v);
}
void k_wmemcopy(Cpu& c) { for (u32 i = 0; i < A2; i += 4) w32(A0 + i, r32(A1 + i)); RET(A0); }
void k_wmemset(Cpu& c) { for (u32 i = 0; i < A2; i += 4) w32(A0 + i, A1); RET(A0); }
void k_look_ctype_table(Cpu& c) {
    int ch = (int)(A0 & 255), f = 0;
    if (isupper(ch)) f |= 1; if (islower(ch)) f |= 2; if (isdigit(ch)) f |= 4; if (isspace(ch)) f |= 8;
    if (ispunct(ch)) f |= 16; if (iscntrl(ch)) f |= 32; if (isxdigit(ch)) f |= 64; if (ch == ' ') f |= 128;
    RET(f);
}
void k_toupper(Cpu& c) { RET(toupper((int)(A0 & 255))); }
void k_tolower(Cpu& c) { RET(tolower((int)(A0 & 255))); }
void k_sprintf(Cpu& c) { std::string s = format(c, A1, 2); for (size_t i = 0; i <= s.size(); i++) w8(A0 + (u32)i, i < s.size() ? (u8)s[i] : 0); RET(s.size()); }
// --- ioman: no host files for the IOP (debug dumps only)
void k_io_open(Cpu& c) { LOG("IOP: open(%s) refused", rstr(A0).c_str()); RET(-1); }
void k_io_fail(Cpu& c) { RET(-1); }
// --- cdvdman
u32 g_st_lsn = 0;
void k_sceCdRead(Cpu& c) {
    u32 lsn = A0, n = A1, buf = A2;
    std::vector<u8> tmp((size_t)n * 2048);
    bool ok = disc_read_sectors(lsn, n, tmp.data());
    for (size_t i = 0; i < tmp.size(); i++) w8(buf + (u32)i, tmp[i]);
    RET(ok ? 1 : 0);
}
void k_sceCdSearchFile(Cpu& c) {
    std::string name = rstr(A1);
    u32 lsn, size;
    if (!disc_find(name, &lsn, &size)) { LOG("IOP: sceCdSearchFile(%s): not found", name.c_str()); RET(0); return; }
    w32(A0, lsn); w32(A0 + 4, size); RET(1);
}
void k_sceCdSync(Cpu& c) { RET(0); }
void k_sceCdSeek(Cpu& c) { RET(1); }
void k_sceCdStInit(Cpu& c) { RET(1); }
void k_sceCdStStart(Cpu& c) { g_st_lsn = A0; RET(1); }
void k_sceCdStSeek(Cpu& c) { g_st_lsn = A0; RET(1); }
void k_sceCdStRead(Cpu& c) {
    u32 n = A0, buf = A1;
    std::vector<u8> tmp((size_t)n * 2048);
    disc_read_sectors(g_st_lsn, n, tmp.data());
    for (size_t i = 0; i < tmp.size(); i++) w8(buf + (u32)i, tmp[i]);
    g_st_lsn += n;
    if (A3) w32(A3, 0);
    RET(n);
}
void k_sceCdStStat(Cpu& c) { RET(64); }
void k_sceCdStStop(Cpu& c) { RET(1); }
// --- timrman (hardware timers counting the 36.864 MHz system clock)
void k_AllocHardTimer(Cpu& c) {
    for (int i = 1; i < (int)g_timers.size(); i++) if (!g_timers[i].used) { g_timers[i] = Timer(); g_timers[i].used = true; g_timers[i].prescale = std::max(1u, A2); RET(i); return; }
    RET(-1);
}
void k_FreeHardTimer(Cpu& c) { if (A0 < g_timers.size()) g_timers[A0].used = false; RET(0); }
void k_SetTimerHandler(Cpu& c) { if (A0 < g_timers.size()) { Timer& t = g_timers[A0]; t.compare = A1; t.handler = A2; t.arg = A3; t.gp = c.r[28]; } RET(0); }
void k_SetupHardTimer(Cpu& c) { if (A0 < g_timers.size()) g_timers[A0].prescale = std::max(1u, A3); RET(0); }
void k_StartHardTimer(Cpu& c) {
    if (A0 < g_timers.size()) { Timer& t = g_timers[A0]; t.running = true; t.due = g_cycles + (u64)std::max(1u, t.compare) * t.prescale;
        LOG("IOP: hardware timer %u started: every %.3f ms", A0, (double)t.compare * t.prescale * 1000.0 / IOP_HZ); }
    RET(0);
}
void k_StopHardTimer(Cpu& c) { if (A0 < g_timers.size()) g_timers[A0].running = false; RET(0); }
void k_GetTimerCounter(Cpu& c) { RET((u32)g_cycles); }

void k_missing(Cpu& c) { RET(0); }

void register_hle() {
    reg("loadcore", 4, "FlushIcache", k_nop); reg("loadcore", 5, "FlushDcache", k_nop);
    reg("loadcore", 6, "RegisterLibraryEntries", k_RegisterLibraryEntries); reg("loadcore", 7, "ReleaseLibraryEntries", k_nop);
    reg("sysmem", 4, "AllocSysMemory", k_AllocSysMemory); reg("sysmem", 5, "FreeSysMemory", k_FreeSysMemory);
    reg("sysmem", 6, "QueryMemSize", k_QueryMemSize); reg("sysmem", 7, "QueryMaxFreeMemSize", k_QueryMaxFree);
    reg("sysmem", 8, "QueryTotalFreeMemSize", k_QueryTotalFree); reg("sysmem", 14, "Kprintf", k_Kprintf);
    reg("intrman", 4, "RegisterIntrHandler", k_RegisterIntrHandler); reg("intrman", 5, "ReleaseIntrHandler", k_ReleaseIntrHandler);
    reg("intrman", 6, "EnableIntr", k_EnableIntr); reg("intrman", 7, "DisableIntr", k_DisableIntr);
    reg("intrman", 8, "CpuDisableIntr", k_CpuDisableIntr); reg("intrman", 9, "CpuEnableIntr", k_CpuEnableIntr);
    reg("intrman", 17, "CpuSuspendIntr", k_CpuSuspendIntr); reg("intrman", 18, "CpuResumeIntr", k_CpuResumeIntr);
    reg("intrman", 23, "QueryIntrContext", k_QueryIntrContext);
    reg("thbase", 4, "CreateThread", k_CreateThread); reg("thbase", 5, "DeleteThread", k_DeleteThread);
    reg("thbase", 6, "StartThread", k_StartThread); reg("thbase", 7, "StartThreadArgs", k_StartThread);
    reg("thbase", 8, "ExitThread", k_ExitThread); reg("thbase", 9, "ExitDeleteThread", k_ExitThread);
    reg("thbase", 10, "TerminateThread", k_TerminateThread); reg("thbase", 11, "iTerminateThread", k_TerminateThread);
    reg("thbase", 12, "DisableDispatchThread", k_nop); reg("thbase", 13, "EnableDispatchThread", k_nop);
    reg("thbase", 14, "ChangeThreadPriority", k_ChangeThreadPriority); reg("thbase", 15, "iChangeThreadPriority", k_ChangeThreadPriority);
    reg("thbase", 16, "RotateThreadReadyQueue", k_RotateThreadReadyQueue); reg("thbase", 17, "iRotateThreadReadyQueue", k_RotateThreadReadyQueue);
    reg("thbase", 20, "GetThreadId", k_GetThreadId); reg("thbase", 22, "ReferThreadStatus", k_ReferThreadStatus);
    reg("thbase", 23, "iReferThreadStatus", k_ReferThreadStatus); reg("thbase", 24, "SleepThread", k_SleepThread);
    reg("thbase", 25, "WakeupThread", k_WakeupThread); reg("thbase", 26, "iWakeupThread", k_WakeupThread);
    reg("thbase", 27, "CancelWakeupThread", k_CancelWakeupThread); reg("thbase", 28, "iCancelWakeupThread", k_CancelWakeupThread);
    reg("thbase", 29, "SuspendThread", k_SuspendThread); reg("thbase", 30, "iSuspendThread", k_SuspendThread);
    reg("thbase", 31, "ResumeThread", k_ResumeThread); reg("thbase", 32, "iResumeThread", k_ResumeThread);
    reg("thbase", 33, "DelayThread", k_DelayThread); reg("thbase", 34, "GetSystemTime", k_GetSystemTime);
    reg("thbase", 35, "SetAlarm", k_SetAlarm); reg("thbase", 36, "iSetAlarm", k_SetAlarm);
    reg("thbase", 37, "CancelAlarm", k_CancelAlarm); reg("thbase", 38, "iCancelAlarm", k_CancelAlarm);
    reg("thbase", 39, "USec2SysClock", k_USec2SysClock); reg("thbase", 40, "SysClock2USec", k_SysClock2USec);
    reg("thbase", 41, "GetSystemStatusFlag", k_GetSystemStatusFlag); reg("thbase", 42, "GetThreadCurrentPriority", k_GetThreadCurrentPriority);
    reg("thbase", 43, "GetSystemTimeLow", k_GetSystemTimeLow);
    reg("thsemap", 4, "CreateSema", k_CreateSema); reg("thsemap", 5, "DeleteSema", k_DeleteSema);
    reg("thsemap", 6, "SignalSema", k_SignalSema); reg("thsemap", 7, "iSignalSema", k_SignalSema);
    reg("thsemap", 8, "WaitSema", k_WaitSema); reg("thsemap", 9, "PollSema", k_PollSema); reg("thsemap", 10, "iPollSema", k_PollSema);
    reg("thsemap", 11, "ReferSemaStatus", k_ReferSemaStatus); reg("thsemap", 12, "iReferSemaStatus", k_ReferSemaStatus);
    reg("thevent", 4, "CreateEventFlag", k_CreateEventFlag); reg("thevent", 5, "DeleteEventFlag", k_DeleteEventFlag);
    reg("thevent", 6, "SetEventFlag", k_SetEventFlag); reg("thevent", 7, "iSetEventFlag", k_SetEventFlag);
    reg("thevent", 8, "ClearEventFlag", k_ClearEventFlag); reg("thevent", 9, "iClearEventFlag", k_ClearEventFlag);
    reg("thevent", 10, "WaitEventFlag", k_WaitEventFlag); reg("thevent", 11, "PollEventFlag", k_PollEventFlag);
    reg("thevent", 12, "iPollEventFlag", k_PollEventFlag); reg("thevent", 13, "ReferEventFlagStatus", k_ReferEventFlagStatus);
    reg("thevent", 14, "iReferEventFlagStatus", k_ReferEventFlagStatus);
    reg("sifman", 7, "sceSifSetDma", k_sceSifSetDma); reg("sifman", 8, "sceSifDmaStat", k_sceSifDmaStat);
    reg("sifcmd", 14, "sceSifInitRpc", k_sceSifInitRpc); reg("sifcmd", 15, "sceSifBindRpc", k_sceSifBindRpc);
    reg("sifcmd", 16, "sceSifCallRpc", k_sceSifCallRpc); reg("sifcmd", 17, "sceSifRegisterRpc", k_sceSifRegisterRpc);
    reg("sifcmd", 18, "sceSifCheckStatRpc", k_sceSifCheckStatRpc); reg("sifcmd", 19, "sceSifSetRpcQueue", k_sceSifSetRpcQueue);
    reg("sifcmd", 22, "sceSifRpcLoop", k_sceSifRpcLoop);
    reg("stdio", 4, "printf", k_printf);
    reg("sysclib", 6, "toupper", k_toupper); reg("sysclib", 7, "tolower", k_tolower);
    reg("sysclib", 8, "look_ctype_table", k_look_ctype_table); reg("sysclib", 11, "memcmp", k_memcmp);
    reg("sysclib", 12, "memcpy", k_memcpy); reg("sysclib", 13, "memmove", k_memmove); reg("sysclib", 14, "memset", k_memset);
    reg("sysclib", 17, "bzero", k_bzero); reg("sysclib", 19, "sprintf", k_sprintf);
    reg("sysclib", 20, "strcat", k_strcat); reg("sysclib", 21, "strchr", k_strchr); reg("sysclib", 22, "strcmp", k_strcmp);
    reg("sysclib", 23, "strcpy", k_strcpy); reg("sysclib", 27, "strlen", k_strlen); reg("sysclib", 29, "strncmp", k_strncmp);
    reg("sysclib", 30, "strncpy", k_strncpy); reg("sysclib", 32, "strrchr", k_strrchr); reg("sysclib", 34, "strstr", k_strstr);
    reg("sysclib", 36, "strtol", k_strtol); reg("sysclib", 40, "wmemcopy", k_wmemcopy); reg("sysclib", 41, "wmemset", k_wmemset);
    reg("ioman", 4, "open", k_io_open); reg("ioman", 5, "close", k_io_fail); reg("ioman", 6, "read", k_io_fail);
    reg("ioman", 7, "write", k_io_fail); reg("ioman", 8, "lseek", k_io_fail); reg("ioman", 10, "remove", k_io_fail);
    reg("cdvdman", 6, "sceCdRead", k_sceCdRead); reg("cdvdman", 7, "sceCdSeek", k_sceCdSeek);
    reg("cdvdman", 10, "sceCdSearchFile", k_sceCdSearchFile); reg("cdvdman", 11, "sceCdSync", k_sceCdSync);
    reg("cdvdman", 56, "sceCdStInit", k_sceCdStInit); reg("cdvdman", 57, "sceCdStRead", k_sceCdStRead);
    reg("cdvdman", 58, "sceCdStSeek", k_sceCdStSeek); reg("cdvdman", 59, "sceCdStStart", k_sceCdStStart);
    reg("cdvdman", 60, "sceCdStStat", k_sceCdStStat); reg("cdvdman", 61, "sceCdStStop", k_sceCdStStop);
    reg("timrman", 4, "AllocHardTimer", k_AllocHardTimer); reg("timrman", 6, "FreeHardTimer", k_FreeHardTimer);
    reg("timrman", 10, "GetTimerCounter", k_GetTimerCounter);
    reg("timrman", 20, "SetTimerHandler", k_SetTimerHandler); reg("timrman", 22, "SetupHardTimer", k_SetupHardTimer);
    reg("timrman", 23, "StartHardTimer", k_StartHardTimer); reg("timrman", 24, "StopHardTimer", k_StopHardTimer);
}

std::map<std::pair<std::string, int>, int> g_missing_slots;
int missing_slot(const std::string& lib, int idx) {
    auto key = std::make_pair(lib, idx);
    auto it = g_missing_slots.find(key);
    if (it != g_missing_slots.end()) return it->second;
    static std::vector<std::string> names;
    names.push_back(lib + "#" + std::to_string(idx));
    g_hle.push_back({strdup(names.back().c_str()), [](Cpu& c) {
        RET(0);
    }});
    LOG("IOP: import %s #%d is not implemented (returns 0)", lib.c_str(), idx);
    return g_missing_slots[key] = (int)g_hle.size() - 1;
}

// Loads, relocates and links an IRX image; returns the entry point (0 on failure).
bool link_and_start(const std::string& name, const std::vector<u8>& d, const std::string& args) {
    auto rd16f = [&](size_t o) { u16 v; memcpy(&v, &d[o], 2); return v; };
    auto rd32f = [&](size_t o) { u32 v; memcpy(&v, &d[o], 4); return v; };
    if (d.size() < 52 || memcmp(d.data(), "\x7f" "ELF", 4) != 0) { LOG("IOP: %s is not an ELF file", name.c_str()); return false; }
    u32 phoff = rd32f(28), shoff = rd32f(32);
    u16 phentsize = rd16f(42), phnum = rd16f(44), shentsize = rd16f(46), shnum = rd16f(48);
    // .iopmod: module info, entry, gp, text size, data size, bss size
    u32 entry = 0, gp = 0, load_off = 0, filesz = 0, memsz = 0;
    for (u32 i = 0; i < phnum; i++) {
        size_t p = phoff + i * phentsize;
        u32 type = rd32f(p), off = rd32f(p + 4), fsz = rd32f(p + 16), msz = rd32f(p + 20);
        if (type == 0x70000080) { entry = rd32f(off + 4); gp = rd32f(off + 8); }
        else if (type == 1) { load_off = off; filesz = fsz; memsz = msz; }
    }
    if (!memsz) { LOG("IOP: %s has no loadable segment", name.c_str()); return false; }
    u32 base = heap_alloc(memsz + 64);
    if (!base) { LOG("IOP: no memory for %s", name.c_str()); return false; }
    for (u32 i = 0; i < memsz; i++) g_iram[base + i] = i < filesz ? d[load_off + i] : 0;
    // relocations
    for (u32 i = 0; i < shnum; i++) {
        size_t s = shoff + i * shentsize;
        if (rd32f(s + 4) != 9) continue;   // SHT_REL
        u32 off = rd32f(s + 16), size = rd32f(s + 20);
        std::vector<u32> pending_hi;
        for (u32 k = 0; k + 8 <= size; k += 8) {
            u32 r_off = rd32f(off + k), info = rd32f(off + k + 4);
            u32 type = info & 0xFF, a = base + r_off;
            u32 w; memcpy(&w, &g_iram[a], 4);
            switch (type) {
            case 2: w += base; memcpy(&g_iram[a], &w, 4); break;                                   // R_MIPS_32
            case 4: { u32 t = ((w & 0x3FFFFFF) << 2) + base; w = (w & 0xFC000000) | ((t >> 2) & 0x3FFFFFF); memcpy(&g_iram[a], &w, 4); break; }  // R_MIPS_26
            case 5: pending_hi.push_back(a); break;                                               // R_MIPS_HI16
            case 6: {                                                                             // R_MIPS_LO16
                s32 lo = (s16)(w & 0xFFFF);
                for (u32 ha : pending_hi) {
                    u32 hw; memcpy(&hw, &g_iram[ha], 4);
                    u32 full = ((hw & 0xFFFF) << 16) + (u32)lo + base;
                    hw = (hw & 0xFFFF0000) | (((full + 0x8000) >> 16) & 0xFFFF);
                    memcpy(&g_iram[ha], &hw, 4);
                }
                pending_hi.clear();
                w = (w & 0xFFFF0000) | ((u32)(lo + (s32)base) & 0xFFFF);
                memcpy(&g_iram[a], &w, 4);
                break; }
            case 7: break;                                                                        // R_MIPS_GPREL16
            default: { static std::set<u32> seen; if (seen.insert(type).second) LOG("IOP: %s: relocation type %u not handled", name.c_str(), type); }
            }
        }
    }
    // imports: tables marked 0x41E00000 followed by stubs "jr ra; addiu zero, zero, index"
    for (u32 o = 0; o + 20 < memsz; o += 4) {
        u32 w; memcpy(&w, &g_iram[base + o], 4);
        if (w != 0x41E00000) continue;
        std::string lib; for (int i = 0; i < 8; i++) { char ch = (char)g_iram[base + o + 12 + i]; if (ch) lib += ch; }
        u32 p = base + o + 20;
        for (;;) {
            u32 a, b; memcpy(&a, &g_iram[p], 4); memcpy(&b, &g_iram[p + 4], 4);
            if (a != 0x03E00008 || (b >> 16) != 0x2400) break;
            int idx = (int)(b & 0xFFFF);
            u32 w0, w1 = 0;   // second word: nop
            auto lit = g_libs.find(lib);
            if (lit != g_libs.end()) {
                u32 target = r32(lit->second.table + 20 + idx * 4);
                w0 = 0x08000000 | ((target >> 2) & 0x3FFFFFF);
            } else {
                auto hl = g_hle_libs.find(lib);
                int slot = -1;
                if (hl != g_hle_libs.end()) { auto f = hl->second.find(idx); if (f != hl->second.end()) slot = f->second; }
                if (slot < 0) slot = missing_slot(lib, idx);
                w0 = 0x0000000C | ((HLE_CODE + (u32)slot) << 6);
            }
            memcpy(&g_iram[p], &w0, 4); memcpy(&g_iram[p + 4], &w1, 4);
            p += 8;
        }
    }
    LOG("IOP: %s loaded at %06X (%u bytes)", name.c_str(), base, memsz);
    g_loaded.push_back(name);
    // run the module entry on a loader thread so that it may block
    int id = new_thread();
    Thread& t = g_th[id];
    t = Thread(); t.used = true; t.entry = base + entry; t.gp = base + gp; t.stack_size = 0x4000;
    t.stack = heap_alloc(t.stack_size, 1); t.init_prio = t.prio = 8;
    // argv: module name, then the NUL-separated argument strings from the EE
    std::vector<std::string> av = {name};
    for (size_t i = 0; i < args.size();) { size_t e = args.find('\0', i); if (e == std::string::npos) e = args.size(); if (e > i) av.push_back(args.substr(i, e - i)); i = e + 1; }
    u32 argv = heap_alloc(1024, 1);
    u32 sp = argv + 64;
    for (size_t k = 0; k < av.size() && k < 15; k++) {
        w32(argv + (u32)k * 4, sp);
        for (size_t i = 0; i <= av[k].size(); i++) w8(sp++, i < av[k].size() ? (u8)av[k][i] : 0);
    }
    w32(argv + (u32)std::min<size_t>(av.size(), 15) * 4, 0);
    start_thread(id, (u32)std::min<size_t>(av.size(), 15));
    t.c.r[5] = argv;
    u64 limit = g_cycles + IOP_HZ * 5;
    while (g_th[id].status != THS_DORMANT && g_cycles < limit) advance(g_cycles + 36864);
    u32 rv = g_th[id].c.r[2];
    if (g_th[id].status != THS_DORMANT) LOG("IOP: %s start function did not finish", name.c_str());
    g_th[id].used = false; heap_free(t.stack); heap_free(argv);
    LOG("IOP: %s started (result %d)", name.c_str(), (int)rv);
    return true;
}

} // namespace

// ------------------------------------------------------------------ public API
bool iop_enabled() { return g_on; }
u8* iop_ram() { return g_iram; }
u64 iop_cycles() { return g_cycles; }
void iop_raise_intr(int line) { g_intr_pending |= 1ull << (line & 63); if (!g_inside) return; deliver_interrupts(); }
void iop_schedule(u64 at, int what) { g_sched.push_back({at, what}); }
void iop_dma_finished(int core) { (core == 0 ? g_dma4 : g_dma7).chcr &= ~0x01000000u; }
// AutoDMA progress: the channel's address register advances as the SPU2 consumes data
// (libsd's sceSdBlockTransStatus reads it; movie players use it as their audio clock).
void iop_dma_progress(int core, u32 madr, u32 left_bytes) {
    DmaCh& ch = core == 0 ? g_dma4 : g_dma7;
    ch.madr = madr;
    u32 bs = ch.bcr & 0xFFFF; if (!bs) bs = 1;
    ch.bcr = (ch.bcr & 0xFFFF) | ((left_bytes / (bs * 4)) << 16);
}

void iop_init() {
    const char* e = getenv("CT3_AUDIO");
    g_on = !(e && (!strcmp(e, "0") || !strcmp(e, "off")));
    if (!g_on) { LOG("IOP: sound emulation off"); return; }
    g_trace = getenv("CT3_IOPTRACE") != nullptr;
    heap_init();
    register_hle();
    g_nest_stack = heap_alloc(0x8000, 1);
    g_start_us = rt_time_us();
    g_next_spu = (u64)SPU_BATCH * CYCLES_PER_SAMPLE;
    spu2_init();
    LOG("IOP: sound emulation on");
}

bool iop_load_module(const std::string& path, const std::string& args) {
    if (!g_on) return false;
    std::string up = path; for (auto& ch : up) ch = (char)toupper((unsigned char)ch);
    static const char* real[] = {"LIBSD.IRX", "SDRDRV.IRX", "MODHSYN.IRX", "MODMIDI.IRX", "MODMSIN.IRX", "SNDDRV.IRX"};
    const char* hit = nullptr;
    for (auto* r : real) if (up.find(r) != std::string::npos) hit = r;
    if (!hit) return false;
    std::string disc_path = std::string("\\IOP\\") + hit;
    u32 lsn, size;
    if (!disc_find(disc_path, &lsn, &size)) { LOG("IOP: %s not found on the disc", disc_path.c_str()); return false; }
    std::vector<u8> d(((size + 2047) / 2048) * 2048);
    if (!disc_read_sectors(lsn, (size + 2047) / 2048, d.data())) return false;
    d.resize(size);
    bool was = g_inside; g_inside = true;
    bool ok = link_and_start(hit, d, args);
    g_inside = was;
    return ok;
}

// IOP time follows real time, kept a little ahead so the audio output always has ~50 ms queued.
static const u64 AUDIO_LEAD = IOP_HZ / 20;
static u64 wall_target() { return (rt_time_us() - g_start_us) * (IOP_HZ / 1000) / 1000 + AUDIO_LEAD; }
// Used while the EE waits for the IOP (RPC calls): runs the IOP, but never more than a few ms
// ahead of real time. Without this, a game polling the sound driver in a loop (the movie
// player does) races the IOP ahead: the audio is used up too fast, movies play too quickly
// and the surplus audio gets dropped (crackling).
static void advance_rt(u64 step) {
    u64 limit = wall_target() + IOP_HZ / 250;
    if (g_cycles >= limit) { TScope ts_(T_RPCWAIT); std::this_thread::sleep_for(std::chrono::microseconds(200)); return; }
    TScope ts_(T_IOP);
    advance(std::min(g_cycles + step, limit));
}

void iop_sync() {
    if (!g_on || g_inside) return;
    TScope ts_(T_IOP);
    u64 target = wall_target();
    if (target <= g_cycles) return;
    if (target - g_cycles > IOP_HZ / 5) g_cycles = target - IOP_HZ / 5;   // fell far behind: skip ahead
    g_inside = true;
    advance(target);
    g_inside = false;
}

bool iop_has_server(u32 sid) { return g_on && g_servers.count(sid) != 0; }

// Runs the IOP (up to ~1 s of its time) until a module has registered this RPC server.
bool iop_wait_server(u32 sid) {
    if (!g_on) return false;
    if (g_servers.count(sid)) return true;
    if (g_loaded.empty()) return false;
    bool was = g_inside; g_inside = true;
    u64 limit = g_cycles + IOP_HZ;
    while (!g_servers.count(sid) && g_cycles < limit) advance(g_cycles + 36864);
    g_inside = was;
    return g_servers.count(sid) != 0;
}

bool iop_call_rpc(u32 sid, u32 fno, u32 ee_send, u32 ssize, u32 ee_recv, u32 rsize) {
    auto it = g_servers.find(sid);
    if (!g_on || it == g_servers.end()) return false;
    RpcServer& s = it->second;
    static const bool rpclog = getenv("CT3_RPCLOG") != nullptr;
    if (rpclog) {
        std::string hex; for (u32 k = 0; k < std::min<u32>(ssize, 176); k++) { char b[4]; snprintf(b, sizeof b, "%02X", rd8(ee_send + k)); hex += b; }
        LOG("EE->IOP RPC %08X fno=%08X send=%u [%s] recv=%u", sid, fno, ssize, hex.c_str(), rsize);
    }
    auto qt = g_queue_thread.find(s.qd);
    if (qt == g_queue_thread.end()) { LOG("IOP: RPC server %08X has no thread", sid); return false; }
    int id = qt->second;
    bool was = g_inside; g_inside = true;
    // wait until the server thread sits in sceSifRpcLoop
    u64 limit = g_cycles + IOP_HZ;
    while (!(g_th[id].status == THS_WAIT && g_th[id].wait == W_RPC) && g_cycles < limit) advance_rt(3686);
    if (!(g_th[id].status == THS_WAIT && g_th[id].wait == W_RPC)) { LOG("IOP: RPC server thread %d not ready", id); g_inside = was; return false; }
    if (s.buf && ssize) for (u32 k = 0; k < ssize; k++) w8(s.buf + k, rd8(ee_send + k));
    Thread& t = g_th[id];
    t.rpc_saved = t.c;
    t.rpc_busy = true;
    Cpu& c = t.c;
    c.r[4] = fno; c.r[5] = s.buf; c.r[6] = ssize; c.r[28] = s.gp; c.r[29] = t.rpc_saved.r[29] - 0x100;
    c.r[31] = RPC_RET_MAGIC; c.pc = s.func; c.npc = s.func + 4;
    make_ready(id);
    limit = g_cycles + IOP_HZ * 2;
    while (t.rpc_busy && g_cycles < limit) advance_rt(3686);
    if (t.rpc_busy) {
        LOG("IOP: RPC %08X/%u (fno 0x%X) did not finish: server thread %d status %d wait %d pc %08X ra %08X; DMA4 chcr %08X madr %08X bcr %08X, DMA7 chcr %08X madr %08X bcr %08X, intr pending %llX off %d",
            sid, fno, fno >> 16, id, t.status, t.wait, t.c.pc, t.c.r[31], g_dma4.chcr, g_dma4.madr, g_dma4.bcr, g_dma7.chcr, g_dma7.madr, g_dma7.bcr,
            (unsigned long long)g_intr_pending, (int)g_intr_off);
        for (int i = 1; i < (int)g_th.size(); i++)
            if (g_th[i].used && g_th[i].status != THS_DORMANT)
                LOG("IOP:   thread %d prio %d status %d wait %d/%d pc %08X ra %08X", i, g_th[i].prio, g_th[i].status, g_th[i].wait, g_th[i].wait_id, g_th[i].c.pc, g_th[i].c.r[31]);
    }
    else if (ee_recv && rsize && t.rpc_result) for (u32 k = 0; k < rsize; k++) wr8(ee_recv + k, r8(t.rpc_result + k));
    g_inside = was;
    return true;
}

void iop_dma_from_ee(u32 ee_src, u32 iop_dst, u32 size) {
    for (u32 k = 0; k < size; k++) w8(iop_dst + k, rd8(ee_src + k));
}

void ee_register_rpc_server(u32 sid, u32 func, u32 buf, u32 gp) {
    g_ee_servers[sid] = EeServer{func, buf, gp};
    LOG("EE RPC server %08X registered (function %08X)", sid, func);
}

u32 iop_heap_alloc(u32 size) { return heap_alloc(size); }
void iop_heap_free(u32 addr) { heap_free(addr); }
