// R5900 MMI (128-bit integer SIMD) instructions. Included from ee.h.
#pragma once

#define MMI_FN(name) static inline void mmi_##name(Ctx* c, int rd, int rs, int rt, int sa)
#define A (c->r[rs])
#define B (c->r[rt])
#define LANES(N, T, F, EXPR) { R128 o; for (int k = 0; k < N; k++) { T a = A.F[k], b = B.F[k]; (void)a; (void)b; o.F[k] = (EXPR); } c->r[rd] = o; }

template <typename T> static inline T sat_add(T a, T b, long long lo, long long hi) {
    long long r = (long long)a + (long long)b; return (T)(r < lo ? lo : r > hi ? hi : r);
}
template <typename T> static inline T sat_sub(T a, T b, long long lo, long long hi) {
    long long r = (long long)a - (long long)b; return (T)(r < lo ? lo : r > hi ? hi : r);
}

MMI_FN(paddw)  LANES(4, u32, uw, a + b)
MMI_FN(psubw)  LANES(4, u32, uw, a - b)
MMI_FN(paddh)  LANES(8, u16, uh, (u16)(a + b))
MMI_FN(psubh)  LANES(8, u16, uh, (u16)(a - b))
MMI_FN(paddb)  LANES(16, u8, ub, (u8)(a + b))
MMI_FN(psubb)  LANES(16, u8, ub, (u8)(a - b))
MMI_FN(pcgtw)  LANES(4, s32, sw, a > b ? -1 : 0)
MMI_FN(pcgth)  LANES(8, s16, sh, (s16)(a > b ? -1 : 0))
MMI_FN(pcgtb)  LANES(16, s8, sb, (s8)(a > b ? -1 : 0))
MMI_FN(pceqw)  LANES(4, u32, uw, a == b ? 0xFFFFFFFFu : 0)
MMI_FN(pceqh)  LANES(8, u16, uh, (u16)(a == b ? 0xFFFF : 0))
MMI_FN(pceqb)  LANES(16, u8, ub, (u8)(a == b ? 0xFF : 0))
MMI_FN(pmaxw)  LANES(4, s32, sw, a > b ? a : b)
MMI_FN(pmaxh)  LANES(8, s16, sh, a > b ? a : b)
MMI_FN(pminw)  LANES(4, s32, sw, a < b ? a : b)
MMI_FN(pminh)  LANES(8, s16, sh, a < b ? a : b)
MMI_FN(paddsw) LANES(4, s32, sw, sat_add<s32>(a, b, INT32_MIN, INT32_MAX))
MMI_FN(psubsw) LANES(4, s32, sw, sat_sub<s32>(a, b, INT32_MIN, INT32_MAX))
MMI_FN(paddsh) LANES(8, s16, sh, sat_add<s16>(a, b, -32768, 32767))
MMI_FN(psubsh) LANES(8, s16, sh, sat_sub<s16>(a, b, -32768, 32767))
MMI_FN(paddsb) LANES(16, s8, sb, sat_add<s8>(a, b, -128, 127))
MMI_FN(psubsb) LANES(16, s8, sb, sat_sub<s8>(a, b, -128, 127))
MMI_FN(padduw) LANES(4, u32, uw, sat_add<u32>(a, b, 0, 0xFFFFFFFFll))
MMI_FN(psubuw) LANES(4, u32, uw, sat_sub<u32>(a, b, 0, 0xFFFFFFFFll))
MMI_FN(padduh) LANES(8, u16, uh, sat_add<u16>(a, b, 0, 0xFFFF))
MMI_FN(psubuh) LANES(8, u16, uh, sat_sub<u16>(a, b, 0, 0xFFFF))
MMI_FN(paddub) LANES(16, u8, ub, sat_add<u8>(a, b, 0, 0xFF))
MMI_FN(psubub) LANES(16, u8, ub, sat_sub<u8>(a, b, 0, 0xFF))
MMI_FN(pabsw)  LANES(4, s32, sw, b == INT32_MIN ? INT32_MAX : (b < 0 ? -b : b))
MMI_FN(pabsh)  LANES(8, s16, sh, (s16)(b == -32768 ? 32767 : (b < 0 ? -b : b)))
MMI_FN(pand) { R128 o; o.ud[0] = A.ud[0] & B.ud[0]; o.ud[1] = A.ud[1] & B.ud[1]; c->r[rd] = o; }
MMI_FN(por)  { R128 o; o.ud[0] = A.ud[0] | B.ud[0]; o.ud[1] = A.ud[1] | B.ud[1]; c->r[rd] = o; }
MMI_FN(pxor) { R128 o; o.ud[0] = A.ud[0] ^ B.ud[0]; o.ud[1] = A.ud[1] ^ B.ud[1]; c->r[rd] = o; }
MMI_FN(pnor) { R128 o; o.ud[0] = ~(A.ud[0] | B.ud[0]); o.ud[1] = ~(A.ud[1] | B.ud[1]); c->r[rd] = o; }

// shifts by immediate (sa) on rt
MMI_FN(psllh) { R128 o; for (int k = 0; k < 8; k++) o.uh[k] = (u16)(B.uh[k] << (sa & 15)); c->r[rd] = o; }
MMI_FN(psrlh) { R128 o; for (int k = 0; k < 8; k++) o.uh[k] = (u16)(B.uh[k] >> (sa & 15)); c->r[rd] = o; }
MMI_FN(psrah) { R128 o; for (int k = 0; k < 8; k++) o.sh[k] = (s16)(B.sh[k] >> (sa & 15)); c->r[rd] = o; }
MMI_FN(psllw) { R128 o; for (int k = 0; k < 4; k++) o.uw[k] = B.uw[k] << sa; c->r[rd] = o; }
MMI_FN(psrlw) { R128 o; for (int k = 0; k < 4; k++) o.uw[k] = B.uw[k] >> sa; c->r[rd] = o; }
MMI_FN(psraw) { R128 o; for (int k = 0; k < 4; k++) o.sw[k] = B.sw[k] >> sa; c->r[rd] = o; }
MMI_FN(psllvw) { R128 o; o.sd[0] = (s64)(s32)(B.uw[0] << (A.uw[0] & 31)); o.sd[1] = (s64)(s32)(B.uw[2] << (A.uw[2] & 31)); c->r[rd] = o; }
MMI_FN(psrlvw) { R128 o; o.sd[0] = (s64)(s32)(B.uw[0] >> (A.uw[0] & 31)); o.sd[1] = (s64)(s32)(B.uw[2] >> (A.uw[2] & 31)); c->r[rd] = o; }
MMI_FN(psravw) { R128 o; o.sd[0] = (s64)(B.sw[0] >> (A.uw[0] & 31)); o.sd[1] = (s64)(B.sw[2] >> (A.uw[2] & 31)); c->r[rd] = o; }

// interleave / pack
MMI_FN(pextlw) { R128 o; o.uw[0] = B.uw[0]; o.uw[1] = A.uw[0]; o.uw[2] = B.uw[1]; o.uw[3] = A.uw[1]; c->r[rd] = o; }
MMI_FN(pextuw) { R128 o; o.uw[0] = B.uw[2]; o.uw[1] = A.uw[2]; o.uw[2] = B.uw[3]; o.uw[3] = A.uw[3]; c->r[rd] = o; }
MMI_FN(pextlh) { R128 o; for (int k = 0; k < 4; k++) { o.uh[2*k] = B.uh[k]; o.uh[2*k+1] = A.uh[k]; } c->r[rd] = o; }
MMI_FN(pextuh) { R128 o; for (int k = 0; k < 4; k++) { o.uh[2*k] = B.uh[k+4]; o.uh[2*k+1] = A.uh[k+4]; } c->r[rd] = o; }
MMI_FN(pextlb) { R128 o; for (int k = 0; k < 8; k++) { o.ub[2*k] = B.ub[k]; o.ub[2*k+1] = A.ub[k]; } c->r[rd] = o; }
MMI_FN(pextub) { R128 o; for (int k = 0; k < 8; k++) { o.ub[2*k] = B.ub[k+8]; o.ub[2*k+1] = A.ub[k+8]; } c->r[rd] = o; }
MMI_FN(ppacw) { R128 o; o.uw[0] = B.uw[0]; o.uw[1] = B.uw[2]; o.uw[2] = A.uw[0]; o.uw[3] = A.uw[2]; c->r[rd] = o; }
MMI_FN(ppach) { R128 o; for (int k = 0; k < 4; k++) { o.uh[k] = B.uh[2*k]; o.uh[k+4] = A.uh[2*k]; } c->r[rd] = o; }
MMI_FN(ppacb) { R128 o; for (int k = 0; k < 8; k++) { o.ub[k] = B.ub[2*k]; o.ub[k+8] = A.ub[2*k]; } c->r[rd] = o; }
MMI_FN(pcpyld) { R128 o; o.ud[0] = B.ud[0]; o.ud[1] = A.ud[0]; c->r[rd] = o; }
MMI_FN(pcpyud) { R128 o; o.ud[0] = A.ud[1]; o.ud[1] = B.ud[1]; c->r[rd] = o; }
MMI_FN(pcpyh) { R128 o; for (int k = 0; k < 4; k++) { o.uh[k] = B.uh[0]; o.uh[k+4] = B.uh[4]; } c->r[rd] = o; }
MMI_FN(pinth) { R128 o; for (int k = 0; k < 4; k++) { o.uh[2*k] = B.uh[k]; o.uh[2*k+1] = A.uh[k+4]; } c->r[rd] = o; }
MMI_FN(pinteh) { R128 o; for (int k = 0; k < 4; k++) { o.uh[2*k] = B.uh[2*k]; o.uh[2*k+1] = A.uh[2*k]; } c->r[rd] = o; }
MMI_FN(pexeh) { R128 o = B; std::swap(o.uh[0], o.uh[2]); std::swap(o.uh[4], o.uh[6]); c->r[rd] = o; }
MMI_FN(pexch) { R128 o = B; std::swap(o.uh[1], o.uh[2]); std::swap(o.uh[5], o.uh[6]); c->r[rd] = o; }
MMI_FN(prevh) { R128 o; for (int k = 0; k < 4; k++) { o.uh[k] = B.uh[3-k]; o.uh[k+4] = B.uh[7-k]; } c->r[rd] = o; }
MMI_FN(pexew) { R128 o = B; std::swap(o.uw[0], o.uw[2]); c->r[rd] = o; }
MMI_FN(pexcw) { R128 o = B; std::swap(o.uw[1], o.uw[2]); c->r[rd] = o; }
MMI_FN(prot3w) { R128 o = B; o.uw[0] = B.uw[1]; o.uw[1] = B.uw[2]; o.uw[2] = B.uw[0]; c->r[rd] = o; }
MMI_FN(pext5) { R128 o; for (int k = 0; k < 4; k++) { u32 v = B.uw[k];
    o.uw[k] = ((v & 0x1F) << 3) | ((v & 0x3E0) << 6) | ((v & 0x7C00) << 9) | ((v & 0x8000) << 16); } c->r[rd] = o; }
MMI_FN(ppac5) { R128 o; for (int k = 0; k < 4; k++) { u32 v = B.uw[k];
    o.uw[k] = ((v >> 3) & 0x1F) | ((v >> 6) & 0x3E0) | ((v >> 9) & 0x7C00) | ((v >> 16) & 0x8000); } c->r[rd] = o; }

// funnel shift: rd = (rs:rt) >> SA
MMI_FN(qfsrv) {
    u32 s = (u32)c->sa & 0x7F; R128 o;
    if (s == 0) o = B;
    else if (s < 64) { o.ud[0] = (B.ud[0] >> s) | (B.ud[1] << (64 - s)); o.ud[1] = (B.ud[1] >> s) | (A.ud[0] << (64 - s)); }
    else if (s == 64) { o.ud[0] = B.ud[1]; o.ud[1] = A.ud[0]; }
    else { s -= 64; o.ud[0] = (B.ud[1] >> s) | (A.ud[0] << (64 - s)); o.ud[1] = (A.ud[0] >> s) | (A.ud[1] << (64 - s)); }
    c->r[rd] = o;
}

// HI/LO
MMI_FN(pmfhi) { c->r[rd] = c->hi; }
MMI_FN(pmflo) { c->r[rd] = c->lo; }
MMI_FN(pmthi) { c->hi = A; }
MMI_FN(pmtlo) { c->lo = A; }
MMI_FN(pmfhl) {  // only .lw / .uw forms handled
    R128 o;
    if (sa == 0) { o.uw[0] = c->lo.uw[0]; o.uw[1] = c->hi.uw[0]; o.uw[2] = c->lo.uw[2]; o.uw[3] = c->hi.uw[2]; }
    else { o.uw[0] = c->lo.uw[1]; o.uw[1] = c->hi.uw[1]; o.uw[2] = c->lo.uw[3]; o.uw[3] = c->hi.uw[3]; }
    c->r[rd] = o;
}
MMI_FN(pmthl) { c->lo.uw[0] = A.uw[0]; c->hi.uw[0] = A.uw[1]; c->lo.uw[2] = A.uw[2]; c->hi.uw[2] = A.uw[3]; }
MMI_FN(pmultw) { for (int k = 0; k < 2; k++) { s64 p = (s64)A.sw[2*k] * B.sw[2*k];
    c->lo.sd[k] = (s32)p; c->hi.sd[k] = (s32)(p >> 32); if (rd) c->r[rd].sd[k] = p; } }
MMI_FN(pmultuw) { for (int k = 0; k < 2; k++) { u64 p = (u64)A.uw[2*k] * B.uw[2*k];
    c->lo.sd[k] = (s32)p; c->hi.sd[k] = (s32)(p >> 32); if (rd) c->r[rd].ud[k] = p; } }
MMI_FN(pmaddw) { for (int k = 0; k < 2; k++) { s64 p = (s64)(((u64)c->hi.uw[2*k] << 32) | c->lo.uw[2*k]) + (s64)A.sw[2*k] * B.sw[2*k];
    c->lo.sd[k] = (s32)p; c->hi.sd[k] = (s32)(p >> 32); if (rd) c->r[rd].sd[k] = p; } }
MMI_FN(pmadduw) { for (int k = 0; k < 2; k++) { u64 p = (((u64)c->hi.uw[2*k] << 32) | c->lo.uw[2*k]) + (u64)A.uw[2*k] * B.uw[2*k];
    c->lo.sd[k] = (s32)p; c->hi.sd[k] = (s32)(p >> 32); if (rd) c->r[rd].ud[k] = p; } }
MMI_FN(pmulth) {
    s32 p[8]; for (int k = 0; k < 8; k++) p[k] = (s32)A.sh[k] * B.sh[k];
    c->lo.sw[0] = p[0]; c->lo.sw[1] = p[1]; c->hi.sw[0] = p[2]; c->hi.sw[1] = p[3];
    c->lo.sw[2] = p[4]; c->lo.sw[3] = p[5]; c->hi.sw[2] = p[6]; c->hi.sw[3] = p[7];
    if (rd) { c->r[rd].sw[0] = p[0]; c->r[rd].sw[1] = p[2]; c->r[rd].sw[2] = p[4]; c->r[rd].sw[3] = p[6]; }
}

#undef A
#undef B
#undef LANES
#undef MMI_FN
