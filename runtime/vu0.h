// VU0 macro-mode (COP2) instructions. Included from ee.h.
// dest mask: bit3 = x, bit2 = y, bit1 = z, bit0 = w.
#pragma once
#include <utility>

struct V4 { float v[4]; };

static inline float vu_clamp(float x) { return fpu_clamp(x); }
static inline V4 VU_V(Ctx* c, int r) { V4 o; memcpy(o.v, c->vf[r].f, 16); return o; }
static inline V4 VU_BC(Ctx* c, int r, int bc) { float f = c->vf[r].f[bc]; return V4{{f, f, f, f}}; }
static inline V4 VU_SC(float f) { return V4{{f, f, f, f}}; }

#define VU_DEST_LOOP for (int k = 0; k < 4; k++) if (dest & (8 >> k))
static inline void vu_wr(Ctx* c, int dest, int fd, const float* r) {
    if (fd == 0) return;  // vf0 is hard-wired
    VU_DEST_LOOP c->vf[fd].f[k] = vu_clamp(r[k]);
}
static inline void vu_wracc(Ctx* c, int dest, const float* r) { VU_DEST_LOOP c->vacc[k] = vu_clamp(r[k]); }

#define VU_ARITH(name, EXPR) \
    static inline void vu_##name(Ctx* c, int dest, int fd, int fs, V4 t) { \
        float r[4]; const float* s = c->vf[fs].f; for (int k = 0; k < 4; k++) r[k] = (EXPR); vu_wr(c, dest, fd, r); } \
    static inline void vu_##name##a(Ctx* c, int dest, int, int fs, V4 t) { \
        float r[4]; const float* s = c->vf[fs].f; for (int k = 0; k < 4; k++) r[k] = (EXPR); vu_wracc(c, dest, r); }
VU_ARITH(add,  s[k] + t.v[k])
VU_ARITH(sub,  s[k] - t.v[k])
VU_ARITH(mul,  s[k] * t.v[k])
VU_ARITH(madd, c->vacc[k] + s[k] * t.v[k])
VU_ARITH(msub, c->vacc[k] - s[k] * t.v[k])
VU_ARITH(max,  s[k] > t.v[k] ? s[k] : t.v[k])
VU_ARITH(mini, s[k] < t.v[k] ? s[k] : t.v[k])
#undef VU_ARITH

static inline void vu_opmula(Ctx* c, int fs, int ft) {
    const float* s = c->vf[fs].f; const float* t = c->vf[ft].f;
    c->vacc[0] = vu_clamp(s[1] * t[2]); c->vacc[1] = vu_clamp(s[2] * t[0]); c->vacc[2] = vu_clamp(s[0] * t[1]);
}
static inline void vu_opmsub(Ctx* c, int fd, int fs, int ft) {
    const float* s = c->vf[fs].f; const float* t = c->vf[ft].f;
    float r[4] = { c->vacc[0] - s[1] * t[2], c->vacc[1] - s[2] * t[0], c->vacc[2] - s[0] * t[1], 0 };
    vu_wr(c, 0xE, fd, r);
}
static inline void vu_div(Ctx* c, int fs, int fsf, int ft, int ftf) {
    c->Q = fpu_div(c, c->vf[fs].f[fsf], c->vf[ft].f[ftf]);
}
static inline void vu_sqrt(Ctx* c, int ft, int ftf) { c->Q = std::sqrt(std::fabs(c->vf[ft].f[ftf])); }
static inline void vu_rsqrt(Ctx* c, int fs, int fsf, int ft, int ftf) {
    c->Q = fpu_div(c, c->vf[fs].f[fsf], std::sqrt(std::fabs(c->vf[ft].f[ftf])));
}
static inline void vu_move(Ctx* c, int dest, int ft, int fs) { if (ft) { R128 s = c->vf[fs]; VU_DEST_LOOP c->vf[ft].uw[k] = s.uw[k]; } }
static inline void vu_mr32(Ctx* c, int dest, int ft, int fs) {
    if (!ft) return; R128 s = c->vf[fs]; u32 r[4] = { s.uw[1], s.uw[2], s.uw[3], s.uw[0] };
    VU_DEST_LOOP c->vf[ft].uw[k] = r[k];
}
static inline void vu_abs(Ctx* c, int dest, int ft, int fs) { if (ft) { R128 s = c->vf[fs]; VU_DEST_LOOP c->vf[ft].uw[k] = s.uw[k] & 0x7FFFFFFFu; } }
static inline void vu_itof(Ctx* c, int dest, int ft, int fs, int n) {
    if (!ft) return; static const float sc[16] = {1, 0,0,0, 1.f/16, 0,0,0,0,0,0,0, 1.f/4096, 0,0, 1.f/32768};
    R128 s = c->vf[fs]; VU_DEST_LOOP c->vf[ft].f[k] = (float)s.sw[k] * sc[n];
}
static inline void vu_ftoi(Ctx* c, int dest, int ft, int fs, int n) {
    if (!ft) return; static const float sc[16] = {1, 0,0,0, 16, 0,0,0,0,0,0,0, 4096, 0,0, 32768};
    R128 s = c->vf[fs]; VU_DEST_LOOP c->vf[ft].sw[k] = fpu_cvtw(s.f[k] * sc[n]);
}
static inline void vu_clip(Ctx* c, int fs, int ft) {
    float w = std::fabs(c->vf[ft].f[3]); const float* s = c->vf[fs].f; u32 f = 0;
    if (s[0] > w) f |= 1; if (s[0] < -w) f |= 2;
    if (s[1] > w) f |= 4; if (s[1] < -w) f |= 8;
    if (s[2] > w) f |= 16; if (s[2] < -w) f |= 32;
    c->vi[18] = ((c->vi[18] << 6) | f) & 0xFFFFFF;
}
static inline void vu_iset(Ctx* c, int id, u32 v) { if (id & 15) c->vi[id & 15] = v & 0xFFFF; }
static inline void vu_mfir(Ctx* c, int dest, int ft, int is) { if (ft) { VU_DEST_LOOP c->vf[ft].sw[k] = (s16)c->vi[is & 15]; } }

// VU0 data memory (4 KB) is shared with the hardware model in hw.cpp
extern u8 g_vu0_mem[0x1000];
static inline R128* vu0_q(u32 qaddr) { return (R128*)(g_vu0_mem + ((qaddr * 16) & 0xFFF)); }
static inline void vu_lqi(Ctx* c, int dest, int ft, int is, int)  { if (ft) { R128* m = vu0_q(c->vi[is & 15]); VU_DEST_LOOP c->vf[ft].uw[k] = m->uw[k]; } vu_iset(c, is, c->vi[is & 15] + 1); }
static inline void vu_sqi(Ctx* c, int dest, int fs, int it, int)  { R128* m = vu0_q(c->vi[it & 15]); VU_DEST_LOOP m->uw[k] = c->vf[fs].uw[k]; vu_iset(c, it, c->vi[it & 15] + 1); }
static inline void vu_lqd(Ctx* c, int dest, int ft, int is, int)  { vu_iset(c, is, c->vi[is & 15] - 1); if (ft) { R128* m = vu0_q(c->vi[is & 15]); VU_DEST_LOOP c->vf[ft].uw[k] = m->uw[k]; } }
static inline void vu_sqd(Ctx* c, int dest, int fs, int it, int)  { vu_iset(c, it, c->vi[it & 15] - 1); R128* m = vu0_q(c->vi[it & 15]); VU_DEST_LOOP m->uw[k] = c->vf[fs].uw[k]; }
static inline void vu_ilwr(Ctx* c, int dest, int it, int is, int) { R128* m = vu0_q(c->vi[is & 15]); for (int k = 0; k < 4; k++) if (dest & (8 >> k)) vu_iset(c, it, m->uw[k] & 0xFFFF); }
static inline void vu_iswr(Ctx* c, int dest, int it, int is, int) { R128* m = vu0_q(c->vi[is & 15]); VU_DEST_LOOP m->uw[k] = c->vi[it & 15] & 0xFFFF; }
static inline void vu_rinit(Ctx* c, int, int, int fs, int fsf) { c->R = c->vf[fs].f[fsf]; }
static inline void vu_rxor(Ctx* c, int, int, int fs, int fsf) { u32 r, s; memcpy(&r, &c->R, 4); memcpy(&s, &c->vf[fs].f[fsf], 4); r = ((r ^ s) & 0x7FFFFF) | 0x3F800000; memcpy(&c->R, &r, 4); }
static inline void vu_rnext(Ctx* c, int dest, int ft, int, int) {
    u32 r; memcpy(&r, &c->R, 4); int x = (r >> 4) & 1, y = (r >> 22) & 1; r <<= 1; r ^= x ^ y; r = (r & 0x7FFFFF) | 0x3F800000;
    memcpy(&c->R, &r, 4); if (ft) { VU_DEST_LOOP c->vf[ft].f[k] = c->R; }
}
static inline void vu_rget(Ctx* c, int dest, int ft, int, int) { if (ft) { VU_DEST_LOOP c->vf[ft].f[k] = c->R; } }

u32  vu0_cfc2(Ctx* c, int reg);
void vu0_ctc2(Ctx* c, int reg, u32 v);
void vu0_callms(Ctx* c, u32 addr);
#undef VU_DEST_LOOP
