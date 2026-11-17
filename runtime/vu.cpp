// VU0 / VU1 micro-mode interpreter.
//
// Each 64-bit instruction pair (upper = FMAC, lower = integer/load/store/branch/EFU) is
// executed with pair semantics: both halves read the registers as they were before the
// pair, and the upper result is committed last (so it wins if both write the same reg).
// FMAC latency is ignored (hardware stalls on hazards anyway); the Q (DIV unit) and
// P (EFU) results are delayed by a few pairs because programs rely on reading the old
// value until WAITQ / WAITP.
#include "vu.h"
#include "runtime.h"
#include <cmath>
#include <cstdlib>

extern u8 g_vu0_mem[0x1000], g_vu0_micro[0x1000], g_vu1_mem[0x4000], g_vu1_micro[0x4000];

VU g_vu0, g_vu1;
extern void (*g_vu_kick_hook)(const u8* mem, u32 addr);   // vu_bench.cpp
bool g_vu_bench_only = false;
void vu_rec_before(VU& v, u32 start_pc);
void vu_rec_after(VU& v);
static R128 vu1_vf[32];
static u32 vu1_vi[32];
static float vu1_acc[4], vu1_Q, vu1_I, vu1_P, vu1_R;

void vu_init() {
    g_vu0.unit = 0;
    g_vu0.mem = g_vu0_mem; g_vu0.mem_mask = 0xFFF;
    g_vu0.micro = g_vu0_micro; g_vu0.micro_mask = 0xFFF;
    g_vu1.unit = 1;
    g_vu1.vf = vu1_vf; g_vu1.vi = vu1_vi; g_vu1.acc = vu1_acc;
    g_vu1.Q = &vu1_Q; g_vu1.I = &vu1_I; g_vu1.P = &vu1_P; g_vu1.R = &vu1_R;
    g_vu1.mem = g_vu1_mem; g_vu1.mem_mask = 0x3FFF;
    g_vu1.micro = g_vu1_micro; g_vu1.micro_mask = 0x3FFF;
    memset(vu1_vf, 0, sizeof(vu1_vf));
    vu1_vf[0].f[3] = 1.0f;
    vu1_R = 1.0f;
}

void vu0_bind_ctx(Ctx* c) {
    g_vu0.vf = c->vf; g_vu0.vi = c->vi; g_vu0.acc = c->vacc;
    g_vu0.Q = &c->Q; g_vu0.I = &c->I; g_vu0.P = &c->P; g_vu0.R = &c->R;
}

// ------------------------------------------------------------------ helpers
static inline float clampf(float x) {
    u32 u; memcpy(&u, &x, 4);
    u32 e = u & 0x7F800000u;
    if (e == 0x7F800000u) u = (u & 0x80000000u) | 0x7F7FFFFFu;
    else if (e == 0) u &= 0x80000000u;
    memcpy(&x, &u, 4);
    return x;
}
static inline float f_of(u32 u) { float f; memcpy(&f, &u, 4); return f; }
static inline u32 u_of(float f) { u32 u; memcpy(&u, &f, 4); return u; }
static inline R128* qaddr(VU& vu, u32 qw) { return (R128*)(vu.mem + ((qw * 16) & vu.mem_mask)); }
static inline void seti(VU& vu, int r, u32 v) { if (r & 15) vu.vi[r & 15] = v & 0xFFFF; }
static inline s32 si(VU& vu, int r) { return (s16)(vu.vi[r & 15] & 0xFFFF); }

struct UpperResult {
    int kind = 0;        // 0 none, 1 vf, 2 acc, 3 clip
    int reg = 0, dest = 0;
    float v[4] = {0, 0, 0, 0};
    u32 raw[4] = {0, 0, 0, 0};
    bool is_raw = false; // integer/bit result (ftoi, move ...): no flags
    bool flags = false;  // updates MAC/status
    u32 clip = 0;
};

static void flag_push(VU& vu, u8 kind, u32 mac, u32 clip) {
    if (vu.fq_n == 64) { vu.fq_head = (vu.fq_head + 1) & 63; vu.fq_n--; }   // never happens in practice
    VU::FlagEvt& e = vu.fq[(vu.fq_head + vu.fq_n) & 63];
    e.ready = vu.cycle + 4; e.mac = mac; e.clip = clip; e.kind = kind;
    vu.fq_n++;
}

// Make flag results whose latency has elapsed visible to the lower pipeline.
static void flags_update(VU& vu, bool all = false) {
    while (vu.fq_n) {
        VU::FlagEvt& e = vu.fq[vu.fq_head];
        if (!all && e.ready > vu.cycle) break;
        if (e.kind == 1) {
            u32 mac = e.mac;
            vu.mac = mac;
            u32 st = vu.status & 0xFF0;  // keep sticky + I/D
            if (mac & 0x000F) st |= 0x01;
            if (mac & 0x00F0) st |= 0x02;
            if (mac & 0x0F00) st |= 0x04;
            if (mac & 0xF000) st |= 0x08;
            st |= (st & 0xF) << 6;
            vu.status = st;
        } else {
            vu.vi[18] = e.clip;
        }
        vu.fq_head = (vu.fq_head + 1) & 63; vu.fq_n--;
    }
}

static u32 calc_mac(const UpperResult& r) {
    u32 mac = 0;
    for (int k = 0; k < 4; k++) {
        if (!(r.dest & (8 >> k))) continue;
        int bit = 3 - k;
        u32 u = u_of(r.v[k]);
        if ((u & 0x7FFFFFFFu) == 0) mac |= 1u << bit;                 // Z
        if (u & 0x80000000u) mac |= 1u << (bit + 4);                   // S
        if ((u & 0x7FFFFFFFu) == 0x7F7FFFFFu) mac |= 1u << (bit + 12); // O (saturated)
    }
    return mac;
}

static void commit_upper(VU& vu, UpperResult& r) {
    switch (r.kind) {
    case 1:
        if (r.reg == 0) break;
        for (int k = 0; k < 4; k++) if (r.dest & (8 >> k)) {
            if (r.is_raw) vu.vf[r.reg].uw[k] = r.raw[k]; else vu.vf[r.reg].f[k] = r.v[k];
        }
        break;
    case 2:
        for (int k = 0; k < 4; k++) if (r.dest & (8 >> k)) vu.acc[k] = r.v[k];
        break;
    case 3:
        flag_push(vu, 2, 0, r.clip);
        return;
    }
    if (r.flags) flag_push(vu, 1, calc_mac(r), 0);
}

// ------------------------------------------------------------------ upper (FMAC)
enum Op { ADD, SUB, MADD, MSUB, MUL, MAX, MINI };

static void fmac(VU& vu, UpperResult& r, Op op, bool to_acc, int dest, int fd, int fs, const float* t) {
    const float* s = vu.vf[fs].f;
    r.kind = to_acc ? 2 : 1; r.reg = fd; r.dest = dest; r.flags = (op != MAX && op != MINI);
    for (int k = 0; k < 4; k++) {
        float a = s[k], b = t[k], x = 0;
        switch (op) {
        case ADD:  x = a + b; break;
        case SUB:  x = a - b; break;
        case MUL:  x = a * b; break;
        case MADD: x = vu.acc[k] + a * b; break;
        case MSUB: x = vu.acc[k] - a * b; break;
        case MAX:  x = a > b ? a : b; break;
        case MINI: x = a < b ? a : b; break;
        }
        r.v[k] = clampf(x);
    }
}

static void exec_upper(VU& vu, u32 w, UpperResult& r) {
    int dest = (w >> 21) & 15, ft = (w >> 16) & 31, fs = (w >> 11) & 31, fd = (w >> 6) & 31;
    int bc = w & 3;
    u32 funct = w & 0x3F;
    float tv[4];
    auto bcast = [&](float f) { tv[0] = tv[1] = tv[2] = tv[3] = f; return tv; };
    auto vec = [&](int reg) { memcpy(tv, vu.vf[reg].f, 16); return tv; };

    if (funct < 0x3C) {
        switch (funct) {
        case 0x00: case 0x01: case 0x02: case 0x03: fmac(vu, r, ADD,  false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x04: case 0x05: case 0x06: case 0x07: fmac(vu, r, SUB,  false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x08: case 0x09: case 0x0A: case 0x0B: fmac(vu, r, MADD, false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x0C: case 0x0D: case 0x0E: case 0x0F: fmac(vu, r, MSUB, false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x10: case 0x11: case 0x12: case 0x13: fmac(vu, r, MAX,  false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x14: case 0x15: case 0x16: case 0x17: fmac(vu, r, MINI, false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x18: case 0x19: case 0x1A: case 0x1B: fmac(vu, r, MUL,  false, dest, fd, fs, bcast(vu.vf[ft].f[bc])); return;
        case 0x1C: fmac(vu, r, MUL,  false, dest, fd, fs, bcast(*vu.Q)); return;
        case 0x1D: fmac(vu, r, MAX,  false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x1E: fmac(vu, r, MUL,  false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x1F: fmac(vu, r, MINI, false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x20: fmac(vu, r, ADD,  false, dest, fd, fs, bcast(*vu.Q)); return;
        case 0x21: fmac(vu, r, MADD, false, dest, fd, fs, bcast(*vu.Q)); return;
        case 0x22: fmac(vu, r, ADD,  false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x23: fmac(vu, r, MADD, false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x24: fmac(vu, r, SUB,  false, dest, fd, fs, bcast(*vu.Q)); return;
        case 0x25: fmac(vu, r, MSUB, false, dest, fd, fs, bcast(*vu.Q)); return;
        case 0x26: fmac(vu, r, SUB,  false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x27: fmac(vu, r, MSUB, false, dest, fd, fs, bcast(*vu.I)); return;
        case 0x28: fmac(vu, r, ADD,  false, dest, fd, fs, vec(ft)); return;
        case 0x29: fmac(vu, r, MADD, false, dest, fd, fs, vec(ft)); return;
        case 0x2A: fmac(vu, r, MUL,  false, dest, fd, fs, vec(ft)); return;
        case 0x2B: fmac(vu, r, MAX,  false, dest, fd, fs, vec(ft)); return;
        case 0x2C: fmac(vu, r, SUB,  false, dest, fd, fs, vec(ft)); return;
        case 0x2D: fmac(vu, r, MSUB, false, dest, fd, fs, vec(ft)); return;
        case 0x2E: { // OPMSUB: fd.xyz = ACC - fs.yzx * ft.zxy
            const float* s = vu.vf[fs].f; const float* t = vu.vf[ft].f;
            r.kind = 1; r.reg = fd; r.dest = 0xE; r.flags = true;
            r.v[0] = clampf(vu.acc[0] - s[1] * t[2]);
            r.v[1] = clampf(vu.acc[1] - s[2] * t[0]);
            r.v[2] = clampf(vu.acc[2] - s[0] * t[1]);
            return; }
        case 0x2F: fmac(vu, r, MINI, false, dest, fd, fs, vec(ft)); return;
        default: break;
        }
        static int warned = 0;
        if (warned++ < 10) LOG("VU%d: unknown upper op %08X at %04X", vu.unit, w, vu.pc);
        return;
    }
    u32 op2 = ((w >> 4) & 0x7C) | (w & 3);
    switch (op2) {
    case 0x00: case 0x01: case 0x02: case 0x03: fmac(vu, r, ADD,  true, dest, 0, fs, bcast(vu.vf[ft].f[bc])); return;
    case 0x04: case 0x05: case 0x06: case 0x07: fmac(vu, r, SUB,  true, dest, 0, fs, bcast(vu.vf[ft].f[bc])); return;
    case 0x08: case 0x09: case 0x0A: case 0x0B: fmac(vu, r, MADD, true, dest, 0, fs, bcast(vu.vf[ft].f[bc])); return;
    case 0x0C: case 0x0D: case 0x0E: case 0x0F: fmac(vu, r, MSUB, true, dest, 0, fs, bcast(vu.vf[ft].f[bc])); return;
    case 0x10: case 0x11: case 0x12: case 0x13: { // ITOF0/4/12/15
        static const float sc[4] = {1.0f, 1.0f / 16, 1.0f / 4096, 1.0f / 32768};
        r.kind = 1; r.reg = ft; r.dest = dest;
        for (int k = 0; k < 4; k++) r.v[k] = (float)vu.vf[fs].sw[k] * sc[op2 & 3];
        return; }
    case 0x14: case 0x15: case 0x16: case 0x17: { // FTOI0/4/12/15
        static const float sc[4] = {1.0f, 16.0f, 4096.0f, 32768.0f};
        r.kind = 1; r.reg = ft; r.dest = dest; r.is_raw = true;
        for (int k = 0; k < 4; k++) r.raw[k] = (u32)fpu_cvtw(vu.vf[fs].f[k] * sc[op2 & 3]);
        return; }
    case 0x18: case 0x19: case 0x1A: case 0x1B: fmac(vu, r, MUL, true, dest, 0, fs, bcast(vu.vf[ft].f[bc])); return;
    case 0x1C: fmac(vu, r, MUL, true, dest, 0, fs, bcast(*vu.Q)); return;
    case 0x1D: // ABS
        r.kind = 1; r.reg = ft; r.dest = dest; r.is_raw = true;
        for (int k = 0; k < 4; k++) r.raw[k] = vu.vf[fs].uw[k] & 0x7FFFFFFFu;
        return;
    case 0x1E: fmac(vu, r, MUL, true, dest, 0, fs, bcast(*vu.I)); return;
    case 0x1F: { // CLIP
        float wv = std::fabs(vu.vf[ft].f[3]); const float* s = vu.vf[fs].f; u32 f = 0;
        if (s[0] > wv) f |= 1;  if (s[0] < -wv) f |= 2;
        if (s[1] > wv) f |= 4;  if (s[1] < -wv) f |= 8;
        if (s[2] > wv) f |= 16; if (s[2] < -wv) f |= 32;
        r.kind = 3; r.clip = ((vu.clip_latest << 6) | f) & 0xFFFFFF; vu.clip_latest = r.clip;
        return; }
    case 0x20: fmac(vu, r, ADD,  true, dest, 0, fs, bcast(*vu.Q)); return;
    case 0x21: fmac(vu, r, MADD, true, dest, 0, fs, bcast(*vu.Q)); return;
    case 0x22: fmac(vu, r, ADD,  true, dest, 0, fs, bcast(*vu.I)); return;
    case 0x23: fmac(vu, r, MADD, true, dest, 0, fs, bcast(*vu.I)); return;
    case 0x24: fmac(vu, r, SUB,  true, dest, 0, fs, bcast(*vu.Q)); return;
    case 0x25: fmac(vu, r, MSUB, true, dest, 0, fs, bcast(*vu.Q)); return;
    case 0x26: fmac(vu, r, SUB,  true, dest, 0, fs, bcast(*vu.I)); return;
    case 0x27: fmac(vu, r, MSUB, true, dest, 0, fs, bcast(*vu.I)); return;
    case 0x28: fmac(vu, r, ADD,  true, dest, 0, fs, vec(ft)); return;
    case 0x29: fmac(vu, r, MADD, true, dest, 0, fs, vec(ft)); return;
    case 0x2A: fmac(vu, r, MUL,  true, dest, 0, fs, vec(ft)); return;
    case 0x2C: fmac(vu, r, SUB,  true, dest, 0, fs, vec(ft)); return;
    case 0x2D: fmac(vu, r, MSUB, true, dest, 0, fs, vec(ft)); return;
    case 0x2E: { // OPMULA: ACC.xyz = fs.yzx * ft.zxy
        const float* s = vu.vf[fs].f; const float* t = vu.vf[ft].f;
        r.kind = 2; r.dest = 0xE; r.flags = true;
        r.v[0] = clampf(s[1] * t[2]); r.v[1] = clampf(s[2] * t[0]); r.v[2] = clampf(s[0] * t[1]);
        return; }
    case 0x2F: return;  // NOP
    }
    static int warned = 0;
    if (warned++ < 10) LOG("VU%d: unknown upper op2 %02X (%08X) at %04X", vu.unit, op2, w, vu.pc);
}

// ------------------------------------------------------------------ lower
struct Branch { bool taken = false; u32 target = 0; };

// WAITQ/WAITP (and issuing a new DIV/EFU op while one is busy) stall until the result is there.
static void q_commit(VU& vu) { if (vu.q_pend) { if (vu.cycle < vu.q_ready) vu.cycle = vu.q_ready; *vu.Q = vu.q_pending; vu.q_pend = false; } }
static void p_commit(VU& vu) { if (vu.p_pend) { if (vu.cycle < vu.p_ready) vu.cycle = vu.p_ready; *vu.P = vu.p_pending; vu.p_pend = false; } }
static void q_issue(VU& vu, float v, int lat) { q_commit(vu); vu.q_pending = v; vu.q_ready = vu.cycle + lat; vu.q_pend = true; }
static void p_issue(VU& vu, float v, int lat) { p_commit(vu); vu.p_pending = clampf(v); vu.p_ready = vu.cycle + lat; vu.p_pend = true; }

static float vdiv(VU& vu, float a, float b) {
    if (b == 0.0f) {
        vu.status |= (a == 0.0f) ? 0x10 : 0x20;  // I or D flag
        vu.status |= (vu.status & 0x30) << 6;
        return f_of(((u_of(a) ^ u_of(b)) & 0x80000000u) | 0x7F7FFFFFu);
    }
    vu.status &= ~0x30u;
    return clampf(a / b);
}

static void exec_lower(VU& vu, u32 w, Branch& br) {
    int dest = (w >> 21) & 15, it = (w >> 16) & 31, is = (w >> 11) & 31, id = (w >> 6) & 31;
    int fsf = (w >> 21) & 3, ftf = (w >> 23) & 3;
    s32 imm11 = (s32)(w << 21) >> 21;
    u32 op = w >> 25;
    auto rd16 = [&](u32 qw, int k) -> u32 { return qaddr(vu, qw)->uw[k] & 0xFFFF; };

    if (op == 0x40) {
        u32 funct = w & 0x3F;
        switch (funct) {
        case 0x30: seti(vu, id, vu.vi[is & 15] + vu.vi[it & 15]); return;  // IADD
        case 0x31: seti(vu, id, vu.vi[is & 15] - vu.vi[it & 15]); return;  // ISUB
        case 0x32: { s32 imm5 = (s32)(w << 21) >> 27; seti(vu, it, vu.vi[is & 15] + imm5); return; } // IADDI
        case 0x34: seti(vu, id, vu.vi[is & 15] & vu.vi[it & 15]); return;  // IAND
        case 0x35: seti(vu, id, vu.vi[is & 15] | vu.vi[it & 15]); return;  // IOR
        }
        if (funct < 0x3C) {
            static int warned = 0;
            if (warned++ < 10) LOG("VU%d: unknown lower op %08X at %04X", vu.unit, w, vu.pc);
            return;
        }
        u32 op2 = ((w >> 4) & 0x7C) | (w & 3);
        int ft = it, fs = is;
        switch (op2) {
        case 0x30: if (ft) { R128 s = vu.vf[fs]; for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].uw[k] = s.uw[k]; } return; // MOVE
        case 0x31: if (ft) { R128 s = vu.vf[fs]; u32 rr[4] = {s.uw[1], s.uw[2], s.uw[3], s.uw[0]};
                   for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].uw[k] = rr[k]; } return;           // MR32
        case 0x34: { R128* m = qaddr(vu, vu.vi[is & 15]); if (ft) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].uw[k] = m->uw[k];
                     seti(vu, is, vu.vi[is & 15] + 1); return; }                                                   // LQI
        case 0x35: { R128* m = qaddr(vu, vu.vi[it & 15]); for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vf[fs].uw[k];
                     seti(vu, it, vu.vi[it & 15] + 1); return; }                                                   // SQI
        case 0x36: { seti(vu, is, vu.vi[is & 15] - 1); R128* m = qaddr(vu, vu.vi[is & 15]);
                     if (ft) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].uw[k] = m->uw[k]; return; } // LQD
        case 0x37: { seti(vu, it, vu.vi[it & 15] - 1); R128* m = qaddr(vu, vu.vi[it & 15]);
                     for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vf[fs].uw[k]; return; }        // SQD
        case 0x38: q_issue(vu, vdiv(vu, vu.vf[fs].f[fsf], vu.vf[ft].f[ftf]), 7); return;                          // DIV
        case 0x39: q_issue(vu, std::sqrt(std::fabs(vu.vf[ft].f[ftf])), 7); return;                                // SQRT
        case 0x3A: q_issue(vu, vdiv(vu, vu.vf[fs].f[fsf], std::sqrt(std::fabs(vu.vf[ft].f[ftf]))), 13); return;   // RSQRT
        case 0x3B: q_commit(vu); return;                                                                            // WAITQ
        case 0x3C: seti(vu, it, vu.vf[fs].uw[fsf]); return;                                                         // MTIR
        case 0x3D: if (ft) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].sw[k] = si(vu, is); return;  // MFIR
        case 0x3E: for (int k = 0; k < 4; k++) if (dest & (8 >> k)) { seti(vu, it, rd16(vu.vi[is & 15], k)); break; } return; // ILWR
        case 0x3F: { R128* m = qaddr(vu, vu.vi[is & 15]); for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vi[it & 15] & 0xFFFF; return; } // ISWR
        case 0x40: { u32 x = u_of(*vu.R); int b = ((x >> 4) ^ (x >> 22)) & 1; x = ((x << 1) | b) & 0x7FFFFF; *vu.R = f_of(x | 0x3F800000u);
                     if (ft) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].f[k] = *vu.R; return; }   // RNEXT
        case 0x41: if (ft) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].f[k] = *vu.R; return;        // RGET
        case 0x42: *vu.R = f_of((vu.vf[fs].uw[fsf] & 0x7FFFFF) | 0x3F800000u); return;                             // RINIT
        case 0x43: *vu.R = f_of(((u_of(*vu.R) ^ vu.vf[fs].uw[fsf]) & 0x7FFFFF) | 0x3F800000u); return;              // RXOR
        case 0x64: if (ft) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[ft].f[k] = *vu.P; return;        // MFP
        case 0x68: seti(vu, it, vu.top); return;                                                                    // XTOP
        case 0x69: seti(vu, it, vu.itop); return;                                                                   // XITOP
        case 0x6C: case 0x6D: case 0x6E: case 0x6F:                                                                  // XGKICK
            if (vu.unit == 1) {
                if (g_vu_kick_hook) g_vu_kick_hook(vu.mem, (vu.vi[is & 15] & 0x3FF) * 16);
                if (!g_vu_bench_only) gif_path1_kick(vu.mem, (vu.vi[is & 15] & 0x3FF) * 16);
            }
            return;
        case 0x70: { const float* s = vu.vf[fs].f; p_issue(vu, s[0]*s[0] + s[1]*s[1] + s[2]*s[2], 10); return; }          // ESADD
        case 0x71: { const float* s = vu.vf[fs].f; p_issue(vu, 1.0f / (s[0]*s[0] + s[1]*s[1] + s[2]*s[2]), 17); return; }  // ERSADD
        case 0x72: { const float* s = vu.vf[fs].f; p_issue(vu, std::sqrt(s[0]*s[0] + s[1]*s[1] + s[2]*s[2]), 17); return; } // ELENG
        case 0x73: { const float* s = vu.vf[fs].f; p_issue(vu, 1.0f / std::sqrt(s[0]*s[0] + s[1]*s[1] + s[2]*s[2]), 23); return; } // ERLENG
        case 0x74: { const float* s = vu.vf[fs].f; p_issue(vu, std::atan2(s[1], s[0]), 53); return; }               // EATANxy
        case 0x75: { const float* s = vu.vf[fs].f; p_issue(vu, std::atan2(s[2], s[0]), 53); return; }               // EATANxz
        case 0x76: { const float* s = vu.vf[fs].f; p_issue(vu, s[0] + s[1] + s[2] + s[3], 11); return; }           // ESUM
        case 0x78: p_issue(vu, std::sqrt(std::fabs(vu.vf[fs].f[fsf])), 11); return;                                 // ESQRT
        case 0x79: p_issue(vu, 1.0f / std::sqrt(std::fabs(vu.vf[fs].f[fsf])), 17); return;                          // ERSQRT
        case 0x7A: p_issue(vu, 1.0f / vu.vf[fs].f[fsf], 11); return;                                                // ERCPR
        case 0x7B: p_commit(vu); return;                                                                             // WAITP
        case 0x7C: p_issue(vu, std::sin(vu.vf[fs].f[fsf]), 28); return;                                             // ESIN
        case 0x7D: p_issue(vu, std::atan(vu.vf[fs].f[fsf]), 53); return;                                            // EATAN
        case 0x7E: p_issue(vu, std::exp(-vu.vf[fs].f[fsf]), 43); return;                                            // EEXP
        }
        static int warned = 0;
        if (warned++ < 10) LOG("VU%d: unknown lower op2 %02X (%08X) at %04X", vu.unit, op2, w, vu.pc);
        return;
    }

    u32 imm15 = ((w >> 10) & 0x7800) | (w & 0x7FF);
    u32 imm24 = w & 0xFFFFFF;
    u32 imm12 = ((w >> 10) & 0x800) | (w & 0x7FF);
    u32 target = (vu.pc + 8 + imm11 * 8) & vu.micro_mask;
    u32 clip = vu.vi[18] & 0xFFFFFF;
    switch (op) {
    case 0x00: { R128* m = qaddr(vu, vu.vi[is & 15] + imm11);                                   // LQ
                 if (it) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[it].uw[k] = m->uw[k]; return; }
    case 0x01: { R128* m = qaddr(vu, vu.vi[it & 15] + imm11);                                   // SQ
                 for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vf[is].uw[k]; return; }
    case 0x04: for (int k = 0; k < 4; k++) if (dest & (8 >> k)) { seti(vu, it, rd16(vu.vi[is & 15] + imm11, k)); break; } return; // ILW
    case 0x05: { R128* m = qaddr(vu, vu.vi[is & 15] + imm11);                                   // ISW
                 for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vi[it & 15] & 0xFFFF; return; }
    case 0x08: seti(vu, it, vu.vi[is & 15] + imm15); return;                                     // IADDIU
    case 0x09: seti(vu, it, vu.vi[is & 15] - imm15); return;                                     // ISUBIU
    case 0x10: vu.vi[1] = clip == imm24; return;                                                 // FCEQ
    case 0x11: vu.vi[18] = imm24; vu.clip_latest = imm24; return;                               // FCSET
    case 0x12: vu.vi[1] = (clip & imm24) != 0; return;                                           // FCAND
    case 0x13: vu.vi[1] = ((clip | imm24) & 0xFFFFFF) == 0xFFFFFF; return;                       // FCOR
    case 0x14: seti(vu, it, (vu.status & 0xFFF) == imm12); return;                               // FSEQ
    case 0x15: vu.status = (vu.status & 0x3F) | (imm12 & 0xFC0); return;                         // FSSET
    case 0x16: seti(vu, it, vu.status & imm12); return;                                          // FSAND
    case 0x17: seti(vu, it, vu.status | imm12); return;                                          // FSOR
    case 0x18: seti(vu, it, (vu.mac & 0xFFFF) == (vu.vi[is & 15] & 0xFFFF)); return;             // FMEQ
    case 0x1A: seti(vu, it, vu.mac & vu.vi[is & 15]); return;                                    // FMAND
    case 0x1B: seti(vu, it, vu.mac | vu.vi[is & 15]); return;                                    // FMOR
    case 0x1C: seti(vu, it, clip & 0xFFF); return;                                               // FCGET
    case 0x20: br.taken = true; br.target = target; return;                                      // B
    case 0x21: seti(vu, it, (vu.pc + 16) / 8); br.taken = true; br.target = target; return;     // BAL
    case 0x24: br.taken = true; br.target = (vu.vi[is & 15] * 8) & vu.micro_mask; return;       // JR
    case 0x25: { u32 t = (vu.vi[is & 15] * 8) & vu.micro_mask; seti(vu, it, (vu.pc + 16) / 8);  // JALR
                 br.taken = true; br.target = t; return; }
    case 0x28: if ((vu.vi[it & 15] & 0xFFFF) == (vu.vi[is & 15] & 0xFFFF)) { br.taken = true; br.target = target; } return; // IBEQ
    case 0x29: if ((vu.vi[it & 15] & 0xFFFF) != (vu.vi[is & 15] & 0xFFFF)) { br.taken = true; br.target = target; } return; // IBNE
    case 0x2C: if (si(vu, is) < 0)  { br.taken = true; br.target = target; } return;             // IBLTZ
    case 0x2D: if (si(vu, is) > 0)  { br.taken = true; br.target = target; } return;             // IBGTZ
    case 0x2E: if (si(vu, is) <= 0) { br.taken = true; br.target = target; } return;             // IBLEZ
    case 0x2F: if (si(vu, is) >= 0) { br.taken = true; br.target = target; } return;             // IBGEZ
    }
    static int warned = 0;
    if (warned++ < 10) LOG("VU%d: unknown lower op %02X (%08X) at %04X", vu.unit, op, w, vu.pc);
}

// ------------------------------------------------------------------ main loop
// ------------------------------------------------------------------ hazards
// Component masks use the dest layout: x = 8, y = 4, z = 2, w = 1.
static inline u32 cm(int k) { return 8u >> k; }

static inline void need(VU& vu, int reg, u32 mask, u64& t) {
    if (reg == 0 || !mask || vu.vf_ready_max[reg] <= t) return;   // common case: nothing pending
    for (int k = 0; k < 4; k++) if ((mask & cm(k)) && vu.vf_ready[reg][k] > t) t = vu.vf_ready[reg][k];
}

// Stall the pair until every vector register component it reads has been written back.
static void pair_stall(VU& vu, u32 up, u32 lo, bool ibit) {
    u64 t = vu.cycle;
    u32 dest = (up >> 21) & 15; int ft = (up >> 16) & 31, fs = (up >> 11) & 31, bc = up & 3;
    u32 f = up & 0x3F;
    if (f < 0x3C) {
        if (f < 0x1C) { need(vu, fs, dest, t); need(vu, ft, cm(bc), t); }
        else if (f < 0x28) need(vu, fs, dest, t);
        else if (f == 0x2E) { need(vu, fs, 0xE, t); need(vu, ft, 0xE, t); }
        else if (f <= 0x2F) { need(vu, fs, dest, t); need(vu, ft, dest, t); }
    } else {
        u32 o2 = ((up >> 4) & 0x7C) | (up & 3);
        if (o2 < 0x10 || (o2 >= 0x18 && o2 <= 0x1B)) { need(vu, fs, dest, t); need(vu, ft, cm(bc), t); }
        else if (o2 <= 0x17 || o2 == 0x1D || o2 == 0x1C || o2 == 0x1E || (o2 >= 0x20 && o2 <= 0x27)) need(vu, fs, dest, t);
        else if (o2 == 0x1F) { need(vu, fs, 0xE, t); need(vu, ft, 0x1, t); }
        else if (o2 >= 0x28 && o2 <= 0x2D) { need(vu, fs, dest, t); need(vu, ft, dest, t); }
        else if (o2 == 0x2E) { need(vu, fs, 0xE, t); need(vu, ft, 0xE, t); }
    }
    if (!ibit) {
        u32 op = lo >> 25, ld = (lo >> 21) & 15; int it = (lo >> 16) & 31, is = (lo >> 11) & 31;
        int fsf = (lo >> 21) & 3, ftf = (lo >> 23) & 3;
        if (op == 0x01) need(vu, is, ld, t);                                   // SQ
        else if (op == 0x40 && (lo & 0x3F) >= 0x3C) {
            u32 o2 = ((lo >> 4) & 0x7C) | (lo & 3);
            switch (o2) {
            case 0x30: case 0x35: case 0x37: need(vu, is, ld, t); break;     // MOVE / SQI / SQD
            case 0x31: need(vu, is, 0xF, t); break;                           // MR32
            case 0x38: case 0x3A: need(vu, is, cm(fsf), t); need(vu, it, cm(ftf), t); break;
            case 0x39: need(vu, it, cm(ftf), t); break;
            case 0x3C: case 0x42: case 0x43: need(vu, is, cm(fsf), t); break;
            case 0x70: case 0x71: case 0x72: case 0x73: need(vu, is, 0xE, t); break;
            case 0x74: need(vu, is, 0xC, t); break;
            case 0x75: need(vu, is, 0xA, t); break;
            case 0x76: need(vu, is, 0xF, t); break;
            case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E: need(vu, is, cm(fsf), t); break;
            }
        }
    }
    vu.cycle = t;
}

// Vector register written by a lower instruction (for hazard tracking).
static void lower_writes(VU& vu, u32 lo) {
    u32 op = lo >> 25, ld = (lo >> 21) & 15; int it = (lo >> 16) & 31;
    bool w = false;
    if (op == 0x00) w = true;                                                  // LQ
    else if (op == 0x40 && (lo & 0x3F) >= 0x3C) {
        u32 o2 = ((lo >> 4) & 0x7C) | (lo & 3);
        w = (o2 == 0x30 || o2 == 0x31 || o2 == 0x34 || o2 == 0x36 || o2 == 0x3D || o2 == 0x40 || o2 == 0x41 || o2 == 0x64);
    }
    if (w && it && ld) { for (int k = 0; k < 4; k++) if (ld & cm(k)) vu.vf_ready[it][k] = vu.cycle + 4; vu.vf_ready_max[it] = vu.cycle + 4; }
}

// ------------------------------------------------------------------ predecoded fast path
// Each instruction pair is decoded once into a DPair (cached per micro-memory slot and
// re-decoded whenever the raw instruction words change). Executing a DPair does exactly
// what the reference interpreter above does; tools: `ct3 --vu-bench` (vu_bench.cpp).
namespace {
enum USrc : u8 { S_BC, S_Q, S_I, S_VEC };
enum UKind : u8 { UK_NONE, UK_FMAC, UK_ITOF, UK_FTOI, UK_ABS, UK_CLIP, UK_OPMSUB, UK_OPMULA, UK_UNKNOWN };
enum LKind : u8 {
    LK_NONE, LK_IADD, LK_ISUB, LK_IADDI, LK_IAND, LK_IOR, LK_MOVE, LK_MR32, LK_LQI, LK_SQI, LK_LQD, LK_SQD,
    LK_DIV, LK_SQRT, LK_RSQRT, LK_WAITQ, LK_MTIR, LK_MFIR, LK_ILWR, LK_ISWR, LK_RNEXT, LK_RGET, LK_RINIT, LK_RXOR,
    LK_MFP, LK_XTOP, LK_XITOP, LK_XGKICK, LK_ESADD, LK_ERSADD, LK_ELENG, LK_ERLENG, LK_EATANXY, LK_EATANXZ, LK_ESUM,
    LK_ESQRT, LK_ERSQRT, LK_ERCPR, LK_WAITP, LK_ESIN, LK_EATAN, LK_EEXP,
    LK_LQ, LK_SQ, LK_ILW, LK_ISW, LK_IADDIU, LK_ISUBIU, LK_FCEQ, LK_FCSET, LK_FCAND, LK_FCOR, LK_FSEQ, LK_FSSET,
    LK_FSAND, LK_FSOR, LK_FMEQ, LK_FMAND, LK_FMOR, LK_FCGET, LK_B, LK_BAL, LK_JR, LK_JALR, LK_IBEQ, LK_IBNE,
    LK_IBLTZ, LK_IBGTZ, LK_IBLEZ, LK_IBGEZ, LK_UNKNOWN
};
struct DPair {
    u64 raw = 0; bool valid = false;
    u32 upper = 0, lower = 0;
    bool ibit = false, ebit = false;
    // upper
    UKind uk = UK_NONE; u8 uop = 0; USrc src = S_BC; bool acc = false; bool uflags = false;
    u8 dest = 0, fd = 0, fs = 0, ft = 0, bc = 0;
    // lower
    LKind lk = LK_NONE; u8 ldest = 0, it = 0, is = 0, id = 0, fsf = 0, ftf = 0;
    s32 imm = 0; u32 uimm = 0; u32 target = 0;
    // hazards: registers the pair must wait for, and the vf register a lower op writes
    u8 nneed = 0; u8 need_reg[4] = {}; u8 need_mask[4] = {};
    u8 lw_reg = 0, lw_mask = 0;
};
DPair g_dc0[0x1000 / 8], g_dc1[0x4000 / 8];

void add_need(DPair& d, int reg, u32 mask) { if (reg && mask && d.nneed < 4) { d.need_reg[d.nneed] = (u8)reg; d.need_mask[d.nneed] = (u8)mask; d.nneed++; } }

void decode_pair(DPair& d, u32 upper, u32 lower, u32 pc, u32 micro_mask) {
    d = DPair();
    d.raw = ((u64)upper << 32) | lower; d.valid = true; d.upper = upper; d.lower = lower;
    d.ibit = (upper & 0x80000000u) != 0; d.ebit = (upper & 0x40000000u) != 0;
    // ---- upper
    u32 w = upper;
    d.dest = (w >> 21) & 15; d.ft = (w >> 16) & 31; d.fs = (w >> 11) & 31; d.fd = (w >> 6) & 31; d.bc = w & 3;
    u32 funct = w & 0x3F;
    auto fm = [&](Op op, USrc src, bool acc) { d.uk = UK_FMAC; d.uop = (u8)op; d.src = src; d.acc = acc; d.uflags = (op != MAX && op != MINI); };
    if (funct < 0x3C) {
        static const Op grp[7] = {ADD, SUB, MADD, MSUB, MAX, MINI, MUL};
        if (funct < 0x1C) fm(grp[funct >> 2], S_BC, false);
        else switch (funct) {
        case 0x1C: fm(MUL, S_Q, false); break;   case 0x1D: fm(MAX, S_I, false); break;
        case 0x1E: fm(MUL, S_I, false); break;   case 0x1F: fm(MINI, S_I, false); break;
        case 0x20: fm(ADD, S_Q, false); break;   case 0x21: fm(MADD, S_Q, false); break;
        case 0x22: fm(ADD, S_I, false); break;   case 0x23: fm(MADD, S_I, false); break;
        case 0x24: fm(SUB, S_Q, false); break;   case 0x25: fm(MSUB, S_Q, false); break;
        case 0x26: fm(SUB, S_I, false); break;   case 0x27: fm(MSUB, S_I, false); break;
        case 0x28: fm(ADD, S_VEC, false); break; case 0x29: fm(MADD, S_VEC, false); break;
        case 0x2A: fm(MUL, S_VEC, false); break; case 0x2B: fm(MAX, S_VEC, false); break;
        case 0x2C: fm(SUB, S_VEC, false); break; case 0x2D: fm(MSUB, S_VEC, false); break;
        case 0x2E: d.uk = UK_OPMSUB; break;
        case 0x2F: fm(MINI, S_VEC, false); break;
        default: d.uk = UK_UNKNOWN; break;
        }
        // hazards (same rules as pair_stall)
        if (funct < 0x1C) { add_need(d, d.fs, d.dest); add_need(d, d.ft, cm(d.bc)); }
        else if (funct < 0x28) add_need(d, d.fs, d.dest);
        else if (funct == 0x2E) { add_need(d, d.fs, 0xE); add_need(d, d.ft, 0xE); }
        else if (funct <= 0x2F) { add_need(d, d.fs, d.dest); add_need(d, d.ft, d.dest); }
    } else {
        u32 o2 = ((w >> 4) & 0x7C) | (w & 3);
        if (o2 < 0x10) { static const Op g[4] = {ADD, SUB, MADD, MSUB}; fm(g[o2 >> 2], S_BC, true); }
        else if (o2 < 0x14) d.uk = UK_ITOF;
        else if (o2 < 0x18) d.uk = UK_FTOI;
        else if (o2 < 0x1C) fm(MUL, S_BC, true);
        else switch (o2) {
        case 0x1C: fm(MUL, S_Q, true); break;   case 0x1D: d.uk = UK_ABS; break;
        case 0x1E: fm(MUL, S_I, true); break;   case 0x1F: d.uk = UK_CLIP; break;
        case 0x20: fm(ADD, S_Q, true); break;   case 0x21: fm(MADD, S_Q, true); break;
        case 0x22: fm(ADD, S_I, true); break;   case 0x23: fm(MADD, S_I, true); break;
        case 0x24: fm(SUB, S_Q, true); break;   case 0x25: fm(MSUB, S_Q, true); break;
        case 0x26: fm(SUB, S_I, true); break;   case 0x27: fm(MSUB, S_I, true); break;
        case 0x28: fm(ADD, S_VEC, true); break; case 0x29: fm(MADD, S_VEC, true); break;
        case 0x2A: fm(MUL, S_VEC, true); break; case 0x2C: fm(SUB, S_VEC, true); break;
        case 0x2D: fm(MSUB, S_VEC, true); break;
        case 0x2E: d.uk = UK_OPMULA; break;
        case 0x2F: d.uk = UK_NONE; break;
        default: d.uk = UK_UNKNOWN; break;
        }
        if (o2 < 0x10 || (o2 >= 0x18 && o2 <= 0x1B)) { add_need(d, d.fs, d.dest); add_need(d, d.ft, cm(d.bc)); }
        else if (o2 <= 0x17 || o2 == 0x1D || o2 == 0x1C || o2 == 0x1E || (o2 >= 0x20 && o2 <= 0x27)) add_need(d, d.fs, d.dest);
        else if (o2 == 0x1F) { add_need(d, d.fs, 0xE); add_need(d, d.ft, 0x1); }
        else if (o2 >= 0x28 && o2 <= 0x2D) { add_need(d, d.fs, d.dest); add_need(d, d.ft, d.dest); }
        else if (o2 == 0x2E) { add_need(d, d.fs, 0xE); add_need(d, d.ft, 0xE); }
    }
    if (d.ibit) return;
    // ---- lower
    w = lower;
    u32 op = w >> 25;
    d.ldest = (w >> 21) & 15; d.it = (w >> 16) & 31; d.is = (w >> 11) & 31; d.id = (w >> 6) & 31;
    d.fsf = (w >> 21) & 3; d.ftf = (w >> 23) & 3;
    s32 imm11 = (s32)(w << 21) >> 21;
    d.target = (pc + 8 + imm11 * 8) & micro_mask;
    if (op == 0x40) {
        u32 f = w & 0x3F;
        switch (f) {
        case 0x30: d.lk = LK_IADD; return;  case 0x31: d.lk = LK_ISUB; return;
        case 0x32: d.lk = LK_IADDI; d.imm = (s32)(w << 21) >> 27; return;
        case 0x34: d.lk = LK_IAND; return;  case 0x35: d.lk = LK_IOR; return;
        }
        if (f < 0x3C) { d.lk = LK_UNKNOWN; return; }
        u32 o2 = ((w >> 4) & 0x7C) | (w & 3);
        static const LKind t2[0x80] = {
            /*00*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*08*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*10*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*18*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*20*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*28*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*30*/ LK_MOVE, LK_MR32, LK_UNKNOWN, LK_UNKNOWN, LK_LQI, LK_SQI, LK_LQD, LK_SQD,
            /*38*/ LK_DIV, LK_SQRT, LK_RSQRT, LK_WAITQ, LK_MTIR, LK_MFIR, LK_ILWR, LK_ISWR,
            /*40*/ LK_RNEXT, LK_RGET, LK_RINIT, LK_RXOR, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*48*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*50*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*58*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*60*/ LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN, LK_MFP, LK_UNKNOWN, LK_UNKNOWN, LK_UNKNOWN,
            /*68*/ LK_XTOP, LK_XITOP, LK_UNKNOWN, LK_UNKNOWN, LK_XGKICK, LK_XGKICK, LK_XGKICK, LK_XGKICK,
            /*70*/ LK_ESADD, LK_ERSADD, LK_ELENG, LK_ERLENG, LK_EATANXY, LK_EATANXZ, LK_ESUM, LK_UNKNOWN,
            /*78*/ LK_ESQRT, LK_ERSQRT, LK_ERCPR, LK_WAITP, LK_ESIN, LK_EATAN, LK_EEXP, LK_UNKNOWN,
        };
        d.lk = t2[o2 & 0x7F];
        int is = d.is, it = d.it; u32 ld = d.ldest;
        switch (o2) {
        case 0x30: case 0x35: case 0x37: add_need(d, is, ld); break;
        case 0x31: add_need(d, is, 0xF); break;
        case 0x38: case 0x3A: add_need(d, is, cm(d.fsf)); add_need(d, it, cm(d.ftf)); break;
        case 0x39: add_need(d, it, cm(d.ftf)); break;
        case 0x3C: case 0x42: case 0x43: add_need(d, is, cm(d.fsf)); break;
        case 0x70: case 0x71: case 0x72: case 0x73: add_need(d, is, 0xE); break;
        case 0x74: add_need(d, is, 0xC); break;
        case 0x75: add_need(d, is, 0xA); break;
        case 0x76: add_need(d, is, 0xF); break;
        case 0x78: case 0x79: case 0x7A: case 0x7C: case 0x7D: case 0x7E: add_need(d, is, cm(d.fsf)); break;
        }
        if ((o2 == 0x30 || o2 == 0x31 || o2 == 0x34 || o2 == 0x36 || o2 == 0x3D || o2 == 0x40 || o2 == 0x41 || o2 == 0x64) && it && ld)
            { d.lw_reg = (u8)it; d.lw_mask = (u8)ld; }
        return;
    }
    d.imm = imm11;
    switch (op) {
    case 0x00: d.lk = LK_LQ; if (d.it && d.ldest) { d.lw_reg = d.it; d.lw_mask = d.ldest; } break;
    case 0x01: d.lk = LK_SQ; add_need(d, d.is, d.ldest); break;
    case 0x04: d.lk = LK_ILW; break;     case 0x05: d.lk = LK_ISW; break;
    case 0x08: d.lk = LK_IADDIU; d.uimm = ((w >> 10) & 0x7800) | (w & 0x7FF); break;
    case 0x09: d.lk = LK_ISUBIU; d.uimm = ((w >> 10) & 0x7800) | (w & 0x7FF); break;
    case 0x10: d.lk = LK_FCEQ; d.uimm = w & 0xFFFFFF; break;  case 0x11: d.lk = LK_FCSET; d.uimm = w & 0xFFFFFF; break;
    case 0x12: d.lk = LK_FCAND; d.uimm = w & 0xFFFFFF; break; case 0x13: d.lk = LK_FCOR; d.uimm = w & 0xFFFFFF; break;
    case 0x14: d.lk = LK_FSEQ; d.uimm = ((w >> 10) & 0x800) | (w & 0x7FF); break;
    case 0x15: d.lk = LK_FSSET; d.uimm = ((w >> 10) & 0x800) | (w & 0x7FF); break;
    case 0x16: d.lk = LK_FSAND; d.uimm = ((w >> 10) & 0x800) | (w & 0x7FF); break;
    case 0x17: d.lk = LK_FSOR; d.uimm = ((w >> 10) & 0x800) | (w & 0x7FF); break;
    case 0x18: d.lk = LK_FMEQ; break; case 0x1A: d.lk = LK_FMAND; break; case 0x1B: d.lk = LK_FMOR; break;
    case 0x1C: d.lk = LK_FCGET; break;
    case 0x20: d.lk = LK_B; break;    case 0x21: d.lk = LK_BAL; break;
    case 0x24: d.lk = LK_JR; break;   case 0x25: d.lk = LK_JALR; break;
    case 0x28: d.lk = LK_IBEQ; break; case 0x29: d.lk = LK_IBNE; break;
    case 0x2C: d.lk = LK_IBLTZ; break; case 0x2D: d.lk = LK_IBGTZ; break;
    case 0x2E: d.lk = LK_IBLEZ; break; case 0x2F: d.lk = LK_IBGEZ; break;
    default: d.lk = LK_UNKNOWN; break;
    }
}

template <Op OP>
inline float fop(float acc, float a, float b) {
    switch (OP) {
    case ADD: return a + b; case SUB: return a - b; case MUL: return a * b;
    case MADD: return acc + a * b; case MSUB: return acc - a * b;
    case MAX: return a > b ? a : b; default: return a < b ? a : b;
    }
}
template <Op OP>
void fmac_d(VU& vu, const DPair& d, UpperResult& r) {
    const float* s = vu.vf[d.fs].f;
    float b0, b1, b2, b3;
    switch (d.src) {
    case S_BC: b0 = b1 = b2 = b3 = vu.vf[d.ft].f[d.bc]; break;
    case S_Q: b0 = b1 = b2 = b3 = *vu.Q; break;
    case S_I: b0 = b1 = b2 = b3 = *vu.I; break;
    default: { const float* t = vu.vf[d.ft].f; b0 = t[0]; b1 = t[1]; b2 = t[2]; b3 = t[3]; } break;
    }
    r.kind = d.acc ? 2 : 1; r.reg = d.acc ? 0 : d.fd; r.dest = d.dest; r.flags = d.uflags;
    r.v[0] = clampf(fop<OP>(vu.acc[0], s[0], b0));
    r.v[1] = clampf(fop<OP>(vu.acc[1], s[1], b1));
    r.v[2] = clampf(fop<OP>(vu.acc[2], s[2], b2));
    r.v[3] = clampf(fop<OP>(vu.acc[3], s[3], b3));
}

inline void exec_upper_d(VU& vu, const DPair& d, UpperResult& r) {
    switch (d.uk) {
    case UK_NONE: return;
    case UK_FMAC:
        switch ((Op)d.uop) {
        case ADD: fmac_d<ADD>(vu, d, r); return;   case SUB: fmac_d<SUB>(vu, d, r); return;
        case MADD: fmac_d<MADD>(vu, d, r); return; case MSUB: fmac_d<MSUB>(vu, d, r); return;
        case MUL: fmac_d<MUL>(vu, d, r); return;   case MAX: fmac_d<MAX>(vu, d, r); return;
        default: fmac_d<MINI>(vu, d, r); return;
        }
    default: exec_upper(vu, d.upper, r); return;   // rare kinds: the reference code
    }
}

inline void exec_lower_d(VU& vu, const DPair& d, Branch& br) {
    const int it = d.it, is = d.is, id = d.id; const u32 dest = d.ldest;
    switch (d.lk) {
    case LK_NONE: return;
    case LK_IADD: seti(vu, id, vu.vi[is & 15] + vu.vi[it & 15]); return;
    case LK_ISUB: seti(vu, id, vu.vi[is & 15] - vu.vi[it & 15]); return;
    case LK_IADDI: seti(vu, it, vu.vi[is & 15] + d.imm); return;
    case LK_IAND: seti(vu, id, vu.vi[is & 15] & vu.vi[it & 15]); return;
    case LK_IOR: seti(vu, id, vu.vi[is & 15] | vu.vi[it & 15]); return;
    case LK_MOVE: if (it) { R128 s = vu.vf[is]; for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[it].uw[k] = s.uw[k]; } return;
    case LK_MR32: if (it) { R128 s = vu.vf[is]; u32 rr[4] = {s.uw[1], s.uw[2], s.uw[3], s.uw[0]};
                  for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[it].uw[k] = rr[k]; } return;
    case LK_LQI: { R128* m = qaddr(vu, vu.vi[is & 15]); if (it) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[it].uw[k] = m->uw[k];
                   seti(vu, is, vu.vi[is & 15] + 1); return; }
    case LK_SQI: { R128* m = qaddr(vu, vu.vi[it & 15]); for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vf[is].uw[k];
                   seti(vu, it, vu.vi[it & 15] + 1); return; }
    case LK_LQ: { R128* m = qaddr(vu, vu.vi[is & 15] + d.imm);
                  if (it) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[it].uw[k] = m->uw[k]; return; }
    case LK_SQ: { R128* m = qaddr(vu, vu.vi[it & 15] + d.imm);
                  for (int k = 0; k < 4; k++) if (dest & (8 >> k)) m->uw[k] = vu.vf[is].uw[k]; return; }
    case LK_IADDIU: seti(vu, it, vu.vi[is & 15] + d.uimm); return;
    case LK_ISUBIU: seti(vu, it, vu.vi[is & 15] - d.uimm); return;
    case LK_MFIR: if (it) for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu.vf[it].sw[k] = si(vu, is); return;
    case LK_MTIR: seti(vu, it, vu.vf[is].uw[d.fsf]); return;
    case LK_FCGET: seti(vu, it, (vu.vi[18] & 0xFFFFFF) & 0xFFF); return;
    case LK_B: br.taken = true; br.target = d.target; return;
    case LK_IBEQ: if ((vu.vi[it & 15] & 0xFFFF) == (vu.vi[is & 15] & 0xFFFF)) { br.taken = true; br.target = d.target; } return;
    case LK_IBNE: if ((vu.vi[it & 15] & 0xFFFF) != (vu.vi[is & 15] & 0xFFFF)) { br.taken = true; br.target = d.target; } return;
    case LK_IBLTZ: if (si(vu, is) < 0)  { br.taken = true; br.target = d.target; } return;
    case LK_IBGTZ: if (si(vu, is) > 0)  { br.taken = true; br.target = d.target; } return;
    case LK_IBLEZ: if (si(vu, is) <= 0) { br.taken = true; br.target = d.target; } return;
    case LK_IBGEZ: if (si(vu, is) >= 0) { br.taken = true; br.target = d.target; } return;
    case LK_DIV: q_issue(vu, vdiv(vu, vu.vf[is].f[d.fsf], vu.vf[it].f[d.ftf]), 7); return;
    default: exec_lower(vu, d.lower, br); return;   // less common: the reference code
    }
}
} // namespace

static void vu_run_fast(VU& vu, u32 start_pc) {
    DPair* dc = vu.unit ? g_dc1 : g_dc0;
    vu.pc = start_pc & vu.micro_mask;
    bool end_pending = false, branch_pending = false; u32 branch_target = 0;
    const u64 limit = 50000000;
    u64 n = 0;
    for (;;) {
        u64 raw; memcpy(&raw, vu.micro + vu.pc, 8);
        DPair& d = dc[vu.pc >> 3];
        if (!d.valid || d.raw != raw) decode_pair(d, (u32)(raw >> 32), (u32)raw, vu.pc, vu.micro_mask);

        {   // hazard stalls
            u64 t = vu.cycle;
            for (int k = 0; k < d.nneed; k++) {
                int reg = d.need_reg[k];
                if (vu.vf_ready_max[reg] <= t) continue;
                u32 mask = d.need_mask[k];
                for (int c = 0; c < 4; c++) if ((mask & cm(c)) && vu.vf_ready[reg][c] > t) t = vu.vf_ready[reg][c];
            }
            vu.cycle = t;
        }
        if (vu.q_pend && vu.cycle >= vu.q_ready) { *vu.Q = vu.q_pending; vu.q_pend = false; }
        if (vu.p_pend && vu.cycle >= vu.p_ready) { *vu.P = vu.p_pending; vu.p_pend = false; }

        UpperResult ur;
        exec_upper_d(vu, d, ur);
        if (vu.fq_n && vu.fq[vu.fq_head].ready <= vu.cycle) flags_update(vu);
        Branch br;
        if (!d.ibit) exec_lower_d(vu, d, br);
        commit_upper(vu, ur);
        if (ur.kind == 1 && ur.reg && ur.dest) {
            u64 rdy = vu.cycle + 4;
            for (int c = 0; c < 4; c++) if (ur.dest & cm(c)) vu.vf_ready[ur.reg][c] = rdy;
            vu.vf_ready_max[ur.reg] = rdy;
        }
        if (d.lw_reg) {
            u64 rdy = vu.cycle + 4;
            for (int c = 0; c < 4; c++) if (d.lw_mask & cm(c)) vu.vf_ready[d.lw_reg][c] = rdy;
            vu.vf_ready_max[d.lw_reg] = rdy;
        }
        if (d.ibit) memcpy(vu.I, &d.lower, 4);

        u32 next = (vu.pc + 8) & vu.micro_mask;
        if (branch_pending) { next = branch_target; branch_pending = false; }
        if (br.taken) { branch_pending = true; branch_target = br.target; }

        vu.cycle++;
        if (end_pending) { vu.pc = next; break; }
        if (d.ebit) end_pending = true;
        vu.pc = next;
        if (++n > limit) { LOG("VU%d: program at %04X did not end after %llu pairs, stopping", vu.unit, start_pc, (unsigned long long)n); break; }
    }
    flags_update(vu, true);
    q_commit(vu); p_commit(vu);
    vu.steps += n;
}

// ------------------------------------------------------------------ main loop
void vu_run(VU& vu, u32 start_pc) {
    TScope ts_(T_VU1);
    if (vu.unit == 1 && !g_vu_bench_only) vu_rec_before(vu, start_pc);
    static const bool ref = getenv("CT3_VU_REF") != nullptr;   // reference interpreter (debugging)
    if (!ref) {
        vu_run_fast(vu, start_pc);
        if (vu.unit == 1 && !g_vu_bench_only) vu_rec_after(vu);
        return;
    }
    vu.pc = start_pc & vu.micro_mask;
    bool end_pending = false;     // E bit seen: execute one more pair
    bool branch_pending = false; u32 branch_target = 0;
    const u64 limit = 50000000;   // safety net against runaway programs
    u64 n = 0;
    static int traced = 0;
    static const bool vutrace = getenv("CT3_VUTRACE") != nullptr;
    bool trace = vutrace && vu.unit == 1 && traced < 3;
    if (trace) { traced++; LOG("VU1 start %04X top=%u itop=%u", start_pc, vu.top, vu.itop); }
    for (;;) {
        u32 lower, upper;
        memcpy(&lower, vu.micro + vu.pc, 4);
        memcpy(&upper, vu.micro + vu.pc + 4, 4);
        bool ibit = (upper & 0x80000000u) != 0;
        if (trace && n < 40) LOG("  %04X: U=%08X L=%08X  vi1-7=%u %u %u %u %u %u %u", vu.pc, upper, lower,
                                 vu.vi[1], vu.vi[2], vu.vi[3], vu.vi[4], vu.vi[5], vu.vi[6], vu.vi[7]);

        pair_stall(vu, upper, lower, ibit);
        if (vu.q_pend && vu.cycle >= vu.q_ready) { *vu.Q = vu.q_pending; vu.q_pend = false; }
        if (vu.p_pend && vu.cycle >= vu.p_ready) { *vu.P = vu.p_pending; vu.p_pend = false; }

        UpperResult ur;
        exec_upper(vu, upper, ur);
        flags_update(vu);                   // flags visible to the lower pipe this cycle
        Branch br;
        if (!ibit) exec_lower(vu, lower, br);
        commit_upper(vu, ur);               // flag results become visible 4 cycles from now
        if (ur.kind == 1 && ur.reg)
            { for (int k = 0; k < 4; k++) if (ur.dest & cm(k)) vu.vf_ready[ur.reg][k] = vu.cycle + 4; if (ur.dest) vu.vf_ready_max[ur.reg] = vu.cycle + 4; }
        if (!ibit) lower_writes(vu, lower);
        if (ibit) memcpy(vu.I, &lower, 4);

        u32 next = (vu.pc + 8) & vu.micro_mask;
        if (branch_pending) { next = branch_target; branch_pending = false; }
        if (br.taken) { branch_pending = true; branch_target = br.target; }

        vu.cycle++;
        if (end_pending) { vu.pc = next; break; }   // MSCNT resumes after the E-bit delay slot
        if (upper & 0x40000000u) end_pending = true;   // E bit
        vu.pc = next;
        if (++n > limit) { LOG("VU%d: program at %04X did not end after %llu pairs, stopping", vu.unit, start_pc, (unsigned long long)n); break; }
    }
    // the program has stopped: everything in flight completes
    flags_update(vu, true);
    q_commit(vu); p_commit(vu);
    vu.steps += n;
    if (vu.unit == 1 && !g_vu_bench_only) vu_rec_after(vu);
}
