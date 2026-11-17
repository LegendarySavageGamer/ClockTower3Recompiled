// Emotion Engine runtime interface used by the recompiled code.
#pragma once
#include <cstdint>
#include <cstring>
#include <cmath>
#include <cfloat>
#include <utility>
#include <algorithm>

typedef uint8_t u8;   typedef int8_t s8;
typedef uint16_t u16; typedef int16_t s16;
typedef uint32_t u32; typedef int32_t s32;
typedef uint64_t u64; typedef int64_t s64;

union alignas(16) R128 {
    u64 ud[2]; s64 sd[2];
    u32 uw[4]; s32 sw[4];
    u16 uh[8]; s16 sh[8];
    u8  ub[16]; s8 sb[16];
    float f[4];
};
union FReg { float f; u32 u; s32 s; };

struct Ctx {
    R128 r[32];          // GPRs (128-bit on the R5900)
    R128 hi, lo;         // HI/LO, upper halves are HI1/LO1
    u64 sa;              // shift amount register (in bits)
    FReg f[32];          // COP1
    FReg facc;           // COP1 accumulator
    u32 fcr31;
    R128 vf[32];         // COP2 (VU0) float regs, vf0 = (0,0,0,1)
    u32 vi[32];          // VU0 integer + control regs (16..31)
    float vacc[4];       // VU0 ACC
    float Q, I, P, R;
    u32 cop0[32];
    u32 pc;              // only updated at syscalls / for diagnostics
    bool cpcond0;        // COP0 condition (DMA idle)
    bool vu0_busy;
    int thread_id;
};

struct FuncEntry { u32 addr; void (*fn)(Ctx*); const char* name; };
extern const FuncEntry g_func_table[];
extern const unsigned g_func_count;
extern const unsigned g_entry_point;

#define GPR(n) (c->r[n].ud[0])
static inline u64 S32(u32 v) { return (u64)(s64)(s32)v; }

#if defined(__GNUC__)
#define LIKELY_(x) __builtin_expect(!!(x), 1)
#define NOINLINE __attribute__((noinline))
#else
#define LIKELY_(x) (x)
#define NOINLINE __declspec(noinline)
#endif

// optional per-function call counters (build with -DCT3_PROFILE)
#ifdef CT3_PROFILE
extern unsigned g_prof[];
#define PROF_HIT(i) (g_prof[i]++)
#else
#define PROF_HIT(i) ((void)0)
#endif

// ---------------------------------------------------------------- memory
extern u8* g_ram;          // 32 MB main RAM
extern u8  g_spr[0x4000];  // scratchpad
u32  hw_read32(u32 a);  void hw_write32(u32 a, u32 v);
u64  hw_read64(u32 a);  void hw_write64(u32 a, u64 v);
void hw_read128(u32 a, R128* v); void hw_write128(u32 a, const R128* v);
u16  hw_read16(u32 a);  void hw_write16(u32 a, u16 v);
u8   hw_read8(u32 a);   void hw_write8(u32 a, u8 v);

// RAM mirrors: 0x0, 0x2 (uncached), 0x3 (uncached accel), 0x8-0xB (kseg0/1)
static inline u8* mem_ptr(u32 a) {
    u32 r = a >> 28, o = a & 0x0FFFFFFF;
    if (LIKELY_(((0x0F0Du >> r) & 1) && o < 0x2000000)) return g_ram + o;
    if (r == 7 && o < 0x4000) return g_spr + o;
    return nullptr;
}
static inline u8  rd8 (u32 a) { u8* p = mem_ptr(a); return p ? *p : hw_read8(a); }
static inline u16 rd16(u32 a) { u8* p = mem_ptr(a); if (p) { u16 v; memcpy(&v, p, 2); return v; } return hw_read16(a); }
static inline u32 rd32(u32 a) { u8* p = mem_ptr(a); if (p) { u32 v; memcpy(&v, p, 4); return v; } return hw_read32(a); }
static inline u64 rd64(u32 a) { u8* p = mem_ptr(a); if (p) { u64 v; memcpy(&v, p, 8); return v; } return hw_read64(a); }
static inline void rd128(u32 a, R128* v) { u8* p = mem_ptr(a); if (p) memcpy(v, p, 16); else hw_read128(a, v); }
static inline void wr8 (u32 a, u8 v)  { u8* p = mem_ptr(a); if (p) *p = v; else hw_write8(a, v); }
static inline void wr16(u32 a, u16 v) { u8* p = mem_ptr(a); if (p) memcpy(p, &v, 2); else hw_write16(a, v); }
static inline void wr32(u32 a, u32 v) { u8* p = mem_ptr(a); if (p) memcpy(p, &v, 4); else hw_write32(a, v); }
static inline void wr64(u32 a, u64 v) { u8* p = mem_ptr(a); if (p) memcpy(p, &v, 8); else hw_write64(a, v); }
static inline void wr128(u32 a, const R128* v) { u8* p = mem_ptr(a); if (p) memcpy(p, v, 16); else hw_write128(a, v); }

// ---------------------------------------------------------------- core services
void ee_syscall(Ctx* c);
void ee_break(Ctx* c, u32 pc);
void ee_trap(Ctx* c, u32 pc);
void ee_unimpl(Ctx* c, u32 pc, u32 word);
void ee_call_indirect(Ctx* c, u32 addr);
void ee_fallthrough(Ctx* c, u32 addr);
void ee_spin(Ctx* c, u32 pc);  // called on every iteration of a detected polling loop
void ee_eret(Ctx* c);
u32  ee_mfc0(Ctx* c, int reg);
void ee_mtc0(Ctx* c, int reg, u32 v);

// unaligned loads/stores (little-endian semantics)
static inline void ee_lwl(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, mem = rd32(a & ~3u);
    u32 mask = 0x00FFFFFFu >> sh;
    c->r[rt].ud[0] = S32(((u32)c->r[rt].ud[0] & mask) | (mem << (24 - sh)));
}
static inline void ee_lwr(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, mem = rd32(a & ~3u);
    if (sh == 0) { c->r[rt].ud[0] = S32(mem); return; }
    u32 mask = 0xFFFFFF00u << (24 - sh);
    c->r[rt].ud[0] = (c->r[rt].ud[0] & ~0xFFFFFFFFull) | (((u32)c->r[rt].ud[0] & mask) | (mem >> sh));
}
static inline void ee_ldl(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 mem = rd64(a & ~7u);
    u64 mask = 0x00FFFFFFFFFFFFFFull >> sh;
    c->r[rt].ud[0] = (c->r[rt].ud[0] & mask) | (mem << (56 - sh));
}
static inline void ee_ldr(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 mem = rd64(a & ~7u);
    u64 mask = sh ? (0xFFFFFFFFFFFFFF00ull << (56 - sh)) : 0;
    c->r[rt].ud[0] = (c->r[rt].ud[0] & mask) | (mem >> sh);
}
static inline void ee_swl(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, mem = rd32(a & ~3u), v = (u32)c->r[rt].ud[0];
    u32 mask = 0xFFFFFF00u << sh;
    wr32(a & ~3u, (v >> (24 - sh)) | (mem & mask));
}
static inline void ee_swr(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 3) * 8, mem = rd32(a & ~3u), v = (u32)c->r[rt].ud[0];
    u32 mask = sh ? (0x00FFFFFFu >> (24 - sh)) : 0;
    wr32(a & ~3u, (v << sh) | (mem & mask));
}
static inline void ee_sdl(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 mem = rd64(a & ~7u), v = c->r[rt].ud[0];
    u64 mask = sh == 56 ? 0 : (0xFFFFFFFFFFFFFF00ull << sh);
    wr64(a & ~7u, (v >> (56 - sh)) | (mem & mask));
}
static inline void ee_sdr(Ctx* c, int rt, u32 a) {
    u32 sh = (a & 7) * 8; u64 mem = rd64(a & ~7u), v = c->r[rt].ud[0];
    u64 mask = sh ? (0x00FFFFFFFFFFFFFFull >> (56 - sh)) : 0;
    wr64(a & ~7u, (v << sh) | (mem & mask));
}

// multiply / divide (R5900: mult also writes rd)
#define EE_MULDIV_PIPE(N) ((N) ? 1 : 0)
static inline void ee_mul_store(Ctx* c, int pipe, int rd, s64 p) {
    c->lo.ud[pipe] = S32((u32)p); c->hi.ud[pipe] = S32((u32)(p >> 32));
    if (rd) c->r[rd].ud[0] = c->lo.ud[pipe];
}
static inline void ee_mult  (Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 0, rd, (s64)(s32)GPR(rs) * (s32)GPR(rt)); }
static inline void ee_multu (Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 0, rd, (s64)((u64)(u32)GPR(rs) * (u32)GPR(rt))); }
static inline void ee_mult1 (Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 1, rd, (s64)(s32)GPR(rs) * (s32)GPR(rt)); }
static inline void ee_multu1(Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 1, rd, (s64)((u64)(u32)GPR(rs) * (u32)GPR(rt))); }
static inline s64 ee_hilo(Ctx* c, int p) { return (s64)(((u64)(u32)c->hi.ud[p] << 32) | (u32)c->lo.ud[p]); }
static inline void ee_madd  (Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 0, rd, ee_hilo(c, 0) + (s64)(s32)GPR(rs) * (s32)GPR(rt)); }
static inline void ee_maddu (Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 0, rd, (s64)((u64)ee_hilo(c, 0) + (u64)(u32)GPR(rs) * (u32)GPR(rt))); }
static inline void ee_madd1 (Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 1, rd, ee_hilo(c, 1) + (s64)(s32)GPR(rs) * (s32)GPR(rt)); }
static inline void ee_maddu1(Ctx* c, int rd, int rs, int rt) { ee_mul_store(c, 1, rd, (s64)((u64)ee_hilo(c, 1) + (u64)(u32)GPR(rs) * (u32)GPR(rt))); }
static inline void ee_divp(Ctx* c, int p, s32 n, s32 d) {
    if (d == 0) { c->lo.ud[p] = S32(n >= 0 ? (u32)-1 : 1u); c->hi.ud[p] = S32((u32)n); return; }
    if (n == INT32_MIN && d == -1) { c->lo.ud[p] = S32((u32)INT32_MIN); c->hi.ud[p] = 0; return; }
    c->lo.ud[p] = S32((u32)(n / d)); c->hi.ud[p] = S32((u32)(n % d));
}
static inline void ee_divup(Ctx* c, int p, u32 n, u32 d) {
    if (d == 0) { c->lo.ud[p] = S32(0xFFFFFFFFu); c->hi.ud[p] = S32(n); return; }
    c->lo.ud[p] = S32(n / d); c->hi.ud[p] = S32(n % d);
}
static inline void ee_div  (Ctx* c, int, int rs, int rt) { ee_divp (c, 0, (s32)GPR(rs), (s32)GPR(rt)); }
static inline void ee_divu (Ctx* c, int, int rs, int rt) { ee_divup(c, 0, (u32)GPR(rs), (u32)GPR(rt)); }
static inline void ee_div1 (Ctx* c, int, int rs, int rt) { ee_divp (c, 1, (s32)GPR(rs), (s32)GPR(rt)); }
static inline void ee_divu1(Ctx* c, int, int rs, int rt) { ee_divup(c, 1, (u32)GPR(rs), (u32)GPR(rt)); }
static inline void ee_plzcw(Ctx* c, int rd, int rs) {
    for (int k = 0; k < 2; k++) {
        u32 v = c->r[rs].uw[k]; if ((s32)v < 0) v = ~v;
        int n = 0; for (u32 b = 0x40000000u; b && !(v & b); b >>= 1) n++;
        if (rd) c->r[rd].uw[k] = n;
    }
}

// ---------------------------------------------------------------- FPU
// The PS2 FPU has no Inf/NaN: results saturate to +/-FLT_MAX.
static inline float fpu_clamp(float x) {
    u32 u; memcpy(&u, &x, 4);
    if ((u & 0x7F800000u) == 0x7F800000u) { u = (u & 0x80000000u) | 0x7F7FFFFFu; memcpy(&x, &u, 4); }
    else if ((u & 0x7F800000u) == 0) { u &= 0x80000000u; memcpy(&x, &u, 4); }  // flush denormals
    return x;
}
static inline float fpu_add(float a, float b) { return fpu_clamp(a + b); }
static inline float fpu_sub(float a, float b) { return fpu_clamp(a - b); }
static inline float fpu_mul(float a, float b) { return fpu_clamp(a * b); }
static inline float fpu_div(Ctx*, float a, float b) {
    if (b == 0.0f) { u32 s = ((*(u32*)&a ^ *(u32*)&b) & 0x80000000u) | 0x7F7FFFFFu; float r; memcpy(&r, &s, 4); return r; }
    return fpu_clamp(a / b);
}
static inline float fpu_sqrt(float a) { return std::sqrt(std::fabs(a)); }
static inline float fpu_rsqrt(Ctx* c, float a, float b) { return fpu_div(c, a, fpu_sqrt(b)); }
static inline float fpu_max(float a, float b) { return a > b ? a : b; }
static inline float fpu_min(float a, float b) { return a < b ? a : b; }
static inline s32 fpu_cvtw(float a) {
    if (a >= 2147483520.0f) return INT32_MAX;
    if (a <= -2147483648.0f) return INT32_MIN;
    return (s32)a;
}
#define FPU_C ((c->fcr31 >> 23) & 1)
#define FPU_SETC(x) (c->fcr31 = (x) ? (c->fcr31 | 0x800000u) : (c->fcr31 & ~0x800000u))

#include "mmi.h"
#include "vu0.h"
