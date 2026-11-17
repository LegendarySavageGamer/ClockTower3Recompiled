// GS rasteriser core shared by the Direct3D 11 compute shaders and the C++ reference
// executor (gsgpu.cpp). Written in the common subset of HLSL and C++: 32-bit scalars only,
// no pointers, references through INOUT().
//
// The host must define before including:
//   VRAM_LD(i), VRAM_ST(i, v), VRAM_AND(i, m), VRAM_OR(i, m)   (i = 32-bit word index)
//   OFFTAB(i)      swizzle offset table (see gsgpu_offtab_build)
//   PAL(i)         palette words
//   PRIM(i), ENV(i)  primitive / environment records
//   REP(i), REPTEX(i)  HD texture replacements (GpuRep records, their RGBA texels)
//   FN             function qualifier ("static inline" in C++, nothing in HLSL)
//   LOOP           [loop] in HLSL (keeps a loop rolled), nothing in C++
//   INOUT(T)       in/out parameter ("T&" in C++, "inout T" in HLSL)
//   FLOORF, CEILF  float floor / ceil
//   HD_S           internal resolution multiplier (1 = PS2 resolution)
//   G_SUB          current sub-sample, 0 .. HD_S*HD_S-1 (a per-thread variable)
//
// Internal resolution (HD_S > 1): every 32-bit word of GS memory has HD_S*HD_S sub-samples,
// one per sub-pixel of the pixel(s) it holds. The host's VRAM_* macros address sub-sample
// G_SUB of word i. Drawing runs once per sub-pixel with the exact PS2 pixel pipeline, so
// depth tests, blending, masks, 16-bit formats and the game's own render-to-texture effects
// all behave as at 1x, just with HD_S times the detail. Uploads write every sub-sample (an
// HD texture replacement can later write real detail there). At HD_S = 1 every path below
// reduces exactly to the original 1x arithmetic.

#define G_PSMCT32 0x00
#define G_PSMCT24 0x01
#define G_PSMCT16 0x02
#define G_PSMCT16S 0x0A
#define G_PSMT8 0x13
#define G_PSMT4 0x14
#define G_PSMT8H 0x1B
#define G_PSMT4HL 0x24
#define G_PSMT4HH 0x2C
#define G_PSMZ32 0x30
#define G_PSMZ24 0x31
#define G_PSMZ16 0x32
#define G_PSMZ16S 0x3A

// offset table layout (in OFFTAB entries)
#define OT_32 0        // [2][32][64]
#define OT_16 4096     // [4][64][64]
#define OT_8 20480     // [64][128]
#define OT_4 28672     // [128][128]
#define OT_SIZE 45056

#ifndef GSGPU_SHARED_TYPES
#define GSGPU_SHARED_TYPES
// GpuEnv.flags
#define EF_ZMSK (1u << 0)
#define EF_ATE (1u << 1)
#define EF_DATE (1u << 2)
#define EF_DATM (1u << 3)
#define EF_ZTE (1u << 4)
#define EF_ABE (1u << 5)
#define EF_PABE (1u << 6)
#define EF_COLCLAMP (1u << 7)
#define EF_FGE (1u << 8)
#define EF_IIP (1u << 9)
#define EF_ZONLY (1u << 10)
#define EF_TEX (1u << 11)
#define EF_FST (1u << 12)
#define EF_LINEAR (1u << 13)
#define EF_TCC (1u << 14)
#define EF_AEM (1u << 15)
#define EF_HDTEX (1u << 16)   // the texture was drawn at internal resolution: sample its sub-texels

struct GpuEnv {
    uint fbp, fbw, fpsm, fbmsk;
    uint zbp, zpsm, flags, atst;
    uint aref, afail, ztst, ba;
    uint bb, bc, bd, fix;
    uint fba, fogcol, tbp, tbw;
    uint tpsm, tw, th, tfx;
    uint csa, wms, wmt, minu;
    uint maxu, minv, maxv, ta0;
    uint ta1, pal, rep, pad1;          // rep: HD replacement texture (index + 1), 0 = none
};

// An HD replacement texture: k times the size of the uploaded rectangle (sx, sy, uw x uh) of
// the texture it replaces; texels at REPTEX(off + y * w + x), PS2 colours (alpha 0..128).
struct GpuRep { uint off, w, h, k, sx, sy, uw, uh; };

// GpuPrim.type
#define PT_TRIANGLE 0
#define PT_SPRITE 1
// GpuPrim.flags
#define PF_TL0 (1u << 0)
#define PF_TL1 (1u << 1)
#define PF_TL2 (1u << 2)
#define PF_BIG (1u << 3)      // too large for exact integer edges: evaluate them in float

struct GpuPrim {
    uint type, env;
    int x0, y0, x1, y1;            // pixel bounding box (inclusive), clipped to the scissor
    int ox, oy;                    // triangle: origin of the subpixel vertex coordinates
    int vx0, vy0, vx1, vy1, vx2, vy2;   // triangle vertices A, B, C (counter-clockwise), 1/16 px
    uint flags, flatcol;
    float ax, ay;                  // attribute planes are relative to this point (pixels)
    float f0[8];                   // r, g, b, a, s|u, t|v, q, fog at (ax, ay)
    float fdx[8];
    float fdy[8];
    uint z0; float zdx, zdy;
    uint pad;
};

struct GpuTile { uint x, y, first, count; };
#endif // GSGPU_SHARED_TYPES

#ifndef GSGPU_TYPES_ONLY
#ifndef GSGPU_SHARED_FUNCS
#define GSGPU_SHARED_FUNCS

// ------------------------------------------------------------------ helpers
FN int imin2(int a, int b) { return a < b ? a : b; }
FN int imax2(int a, int b) { return a > b ? a : b; }
FN uint umin2(uint a, uint b) { return a < b ? a : b; }
FN int clamp255(int v) { return v < 0 ? 0 : (v > 255 ? 255 : v); }
FN bool is16fmt(uint psm) { return psm == G_PSMCT16 || psm == G_PSMCT16S; }

// ------------------------------------------------------------------ swizzled addressing
FN uint g_addr32(uint bp, uint bw, uint x, uint y, uint z) {
    return (bp * 64u + ((x >> 6) + (y >> 5) * bw) * 2048u + OFFTAB(OT_32 + z * 2048u + (y & 31u) * 64u + (x & 63u))) & 0xFFFFFu;
}
FN uint g_addr16(uint bp, uint bw, uint x, uint y, uint v) {   // v = swizzle(S) | z << 1; halfword index
    return (bp * 128u + ((x >> 6) + (y >> 6) * bw) * 4096u + OFFTAB(OT_16 + v * 4096u + (y & 63u) * 64u + (x & 63u))) & 0x1FFFFFu;
}
FN uint g_pw(uint bw) { uint pw = bw >> 1; return pw == 0u ? 1u : pw; }
FN uint g_addr8(uint bp, uint bw, uint x, uint y) {             // byte index
    return (bp * 256u + ((x >> 7) + (y >> 6) * g_pw(bw)) * 8192u + OFFTAB(OT_8 + (y & 63u) * 128u + (x & 127u))) & 0x3FFFFFu;
}
FN uint g_addr4(uint bp, uint bw, uint x, uint y) {             // nibble index
    return (bp * 512u + ((x >> 7) + (y >> 7) * g_pw(bw)) * 16384u + OFFTAB(OT_4 + (y & 127u) * 128u + (x & 127u))) & 0x7FFFFFu;
}
FN uint g16v(uint psm) { return ((psm == G_PSMCT16S || psm == G_PSMZ16S) ? 1u : 0u) | ((psm & 0x30u) == 0x30u ? 2u : 0u); }

FN uint g_px_read(uint psm, uint bp, uint bw, uint x, uint y) {
    switch (psm) {
    case G_PSMCT32: return VRAM_LD(g_addr32(bp, bw, x, y, 0u));
    case G_PSMZ32: return VRAM_LD(g_addr32(bp, bw, x, y, 1u));
    case G_PSMCT24: return VRAM_LD(g_addr32(bp, bw, x, y, 0u)) & 0xFFFFFFu;
    case G_PSMZ24: return VRAM_LD(g_addr32(bp, bw, x, y, 1u)) & 0xFFFFFFu;
    case G_PSMCT16: case G_PSMCT16S: case G_PSMZ16: case G_PSMZ16S: {
        uint ha = g_addr16(bp, bw, x, y, g16v(psm));
        return (VRAM_LD(ha >> 1) >> ((ha & 1u) * 16u)) & 0xFFFFu; }
    case G_PSMT8: { uint ba = g_addr8(bp, bw, x, y); return (VRAM_LD(ba >> 2) >> ((ba & 3u) * 8u)) & 255u; }
    case G_PSMT4: { uint na = g_addr4(bp, bw, x, y); return (VRAM_LD(na >> 3) >> ((na & 7u) * 4u)) & 15u; }
    case G_PSMT8H: return VRAM_LD(g_addr32(bp, bw, x, y, 0u)) >> 24;
    case G_PSMT4HL: return (VRAM_LD(g_addr32(bp, bw, x, y, 0u)) >> 24) & 15u;
    case G_PSMT4HH: return VRAM_LD(g_addr32(bp, bw, x, y, 0u)) >> 28;
    }
    return VRAM_LD(g_addr32(bp, bw, x, y, 0u));
}

// Writes that cover only part of a 32-bit word use atomic AND/OR: neighbouring pixels that
// share the word may be written by other threads at the same time.
FN void g_put_bits(uint word, uint shift, uint mask, uint v) {
    VRAM_AND(word, ~(mask << shift));
    VRAM_OR(word, (v & mask) << shift);
}
FN void g_px_write(uint psm, uint bp, uint bw, uint x, uint y, uint v) {
    switch (psm) {
    case G_PSMCT32: VRAM_ST(g_addr32(bp, bw, x, y, 0u), v); return;
    case G_PSMZ32: VRAM_ST(g_addr32(bp, bw, x, y, 1u), v); return;
    case G_PSMCT24: { uint a = g_addr32(bp, bw, x, y, 0u); VRAM_ST(a, (VRAM_LD(a) & 0xFF000000u) | (v & 0xFFFFFFu)); return; }
    case G_PSMZ24: { uint a = g_addr32(bp, bw, x, y, 1u); VRAM_ST(a, (VRAM_LD(a) & 0xFF000000u) | (v & 0xFFFFFFu)); return; }
    case G_PSMCT16: case G_PSMCT16S: case G_PSMZ16: case G_PSMZ16S: {
        uint ha = g_addr16(bp, bw, x, y, g16v(psm)); g_put_bits(ha >> 1, (ha & 1u) * 16u, 0xFFFFu, v); return; }
    case G_PSMT8: { uint ba = g_addr8(bp, bw, x, y); g_put_bits(ba >> 2, (ba & 3u) * 8u, 255u, v); return; }
    case G_PSMT4: { uint na = g_addr4(bp, bw, x, y); g_put_bits(na >> 3, (na & 7u) * 4u, 15u, v); return; }
    case G_PSMT8H: g_put_bits(g_addr32(bp, bw, x, y, 0u), 24u, 255u, v); return;
    case G_PSMT4HL: g_put_bits(g_addr32(bp, bw, x, y, 0u), 24u, 15u, v); return;
    case G_PSMT4HH: g_put_bits(g_addr32(bp, bw, x, y, 0u), 28u, 15u, v); return;
    }
    VRAM_ST(g_addr32(bp, bw, x, y, 0u), v);
}

FN uint g_c16to32(uint c, bool aem, uint ta0, uint ta1) {
    uint r = (c & 0x1Fu) << 3, g = ((c >> 5) & 0x1Fu) << 3, b = ((c >> 10) & 0x1Fu) << 3;
    uint a = (c & 0x8000u) != 0u ? ta1 : ((aem && (c & 0x7FFFu) == 0u) ? 0u : ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
}
FN uint g_c32to16(uint c) {
    return ((c >> 3) & 0x1Fu) | (((c >> 11) & 0x1Fu) << 5) | (((c >> 19) & 0x1Fu) << 10) | ((c >> 31) << 15);
}

// ------------------------------------------------------------------ texturing
FN int g_wrap(int c, int size, uint mode, uint mn, uint mx) {
    if (mode == 0u) return c & (size - 1);
    if (mode == 1u) return c < 0 ? 0 : (c >= size ? size - 1 : c);
    if (mode == 2u) return c < (int)mn ? (int)mn : (c > (int)mx ? (int)mx : c);
    return (int)(((uint)c & mn) | mx);
}

FN uint g_tex_fetch_1x(GpuEnv e, int x, int y) {
    uint ux = (uint)g_wrap(x, (int)(1u << e.tw), e.wms, e.minu, e.maxu) & 2047u;
    uint uy = (uint)g_wrap(y, (int)(1u << e.th), e.wmt, e.minv, e.maxv) & 2047u;
    bool aem = (e.flags & EF_AEM) != 0u;
    switch (e.tpsm) {
    case G_PSMCT32: return g_px_read(G_PSMCT32, e.tbp, e.tbw, ux, uy);
    case G_PSMCT24: { uint v = g_px_read(G_PSMCT24, e.tbp, e.tbw, ux, uy); return v | ((aem && v == 0u) ? 0u : (e.ta0 << 24)); }
    case G_PSMCT16: case G_PSMCT16S: return g_c16to32(g_px_read(e.tpsm, e.tbp, e.tbw, ux, uy), aem, e.ta0, e.ta1);
    case G_PSMT8: case G_PSMT8H: return PAL(e.pal + g_px_read(e.tpsm, e.tbp, e.tbw, ux, uy));
    case G_PSMT4: case G_PSMT4HL: case G_PSMT4HH: return PAL(e.pal + (((e.csa & 15u) * 16u + g_px_read(e.tpsm, e.tbp, e.tbw, ux, uy)) & 255u));
    }
    return g_px_read(G_PSMCT32, e.tbp, e.tbw, ux, uy);
}
// Texture sampling. One texel routine serves all cases and the taps run in a loop, so the
// (large) texel decode exists once in the compiled shader (the D3D compiler otherwise inlines
// it a dozen times and takes forever):
//   - an HD replacement: its k-times finer grid (wrap modes on the original coordinates;
//     texels outside the replaced rectangle come from GS memory);
//   - a texture drawn at internal resolution: the HD_S-times finer grid of its sub-samples;
//   - otherwise the PS2 texture (sub-sample 0 at internal resolution).
FN int g_fdiv(int a, int b) { return a >= 0 ? a / b : -((-a + b - 1) / b); }
FN int g_tex_grid(GpuEnv e) {
    if (e.rep != 0u) return (int)REP(e.rep - 1u).k;
    if (HD_S > 1u && (e.flags & EF_HDTEX) != 0u) return (int)HD_S;
    return 1;
}
FN uint g_tex_texel(GpuEnv e, int X, int Y, int k) {
    int x = g_fdiv(X, k), y = g_fdiv(Y, k), fx = X - x * k, fy = Y - y * k;
    uint sub = 0u;
    if (e.rep != 0u) {
        GpuRep r = REP(e.rep - 1u);
        int xw = (int)((uint)g_wrap(x, (int)(1u << e.tw), e.wms, e.minu, e.maxu) & 2047u);
        int yw = (int)((uint)g_wrap(y, (int)(1u << e.th), e.wmt, e.minv, e.maxv) & 2047u);
        int lx = xw - (int)r.sx, ly = yw - (int)r.sy;
        if (lx >= 0 && ly >= 0 && lx < (int)r.uw && ly < (int)r.uh)
            return REPTEX(r.off + (uint)(ly * k + fy) * r.w + (uint)(lx * k + fx));
        x = xw; y = yw;
    } else if (k > 1) sub = (uint)(fy * k + fx);
    uint keep = G_SUB;
    G_SUB = sub;
    uint c = g_tex_fetch_1x(e, x, y);
    G_SUB = keep;
    return c;
}
FN uint g_tex_sample(GpuEnv e, bool lin, float u, float v) {
    int k = g_tex_grid(e);
    u *= (float)k; v *= (float)k;
    if (lin) { u -= 0.5f; v -= 0.5f; }
    int x0 = (int)FLOORF(u), y0 = (int)FLOORF(v);
    float fx = u - (float)x0, fy = v - (float)y0;
    uint c[4] = {0u, 0u, 0u, 0u};
    uint taps = lin ? 4u : 1u;
    LOOP for (uint t = 0u; t < taps; t++) c[t] = g_tex_texel(e, x0 + (int)(t & 1u), y0 + (int)(t >> 1), k);
    if (!lin) return c[0];
    uint outc = 0u;
    for (uint sh = 0u; sh < 32u; sh += 8u) {
        float a = (float)((c[0] >> sh) & 255u) * (1.0f - fx) + (float)((c[1] >> sh) & 255u) * fx;
        float b = (float)((c[2] >> sh) & 255u) * (1.0f - fx) + (float)((c[3] >> sh) & 255u) * fx;
        outc |= (uint)(a * (1.0f - fy) + b * fy + 0.5f) << sh;
    }
    return outc;
}

FN void g_shade(GpuEnv e, bool lin, INOUT(int) r, INOUT(int) g, INOUT(int) b, INOUT(int) a, float u, float v) {
    uint t = g_tex_sample(e, lin, u, v);
    int tr = (int)(t & 255u), tg = (int)((t >> 8) & 255u), tb = (int)((t >> 16) & 255u), ta = (int)(t >> 24);
    bool tcc = (e.flags & EF_TCC) != 0u;
    if (e.tfx == 0u) {          // MODULATE
        r = imin2(255, (r * tr) >> 7); g = imin2(255, (g * tg) >> 7); b = imin2(255, (b * tb) >> 7);
        if (tcc) a = imin2(255, (a * ta) >> 7);
    } else if (e.tfx == 1u) {   // DECAL
        r = tr; g = tg; b = tb; if (tcc) a = ta;
    } else if (e.tfx == 2u) {   // HIGHLIGHT
        r = imin2(255, ((r * tr) >> 7) + a); g = imin2(255, ((g * tg) >> 7) + a); b = imin2(255, ((b * tb) >> 7) + a);
        if (tcc) a = imin2(255, a + ta);
    } else {                    // HIGHLIGHT2
        r = imin2(255, ((r * tr) >> 7) + a); g = imin2(255, ((g * tg) >> 7) + a); b = imin2(255, ((b * tb) >> 7) + a);
        if (tcc) a = ta;
    }
}

// ------------------------------------------------------------------ pixel pipeline
FN void g_put_pixel(GpuEnv e, int x, int y, uint z, int r, int g, int b, int a, int fog) {
    bool fb_write = (e.flags & EF_ZONLY) == 0u, z_write = (e.flags & EF_ZMSK) == 0u, rgb_only = false;
    uint ux = (uint)x, uy = (uint)y;
    if ((e.flags & EF_ATE) != 0u) {
        uint ua = (uint)a; bool apass;
        switch (e.atst) {
        case 0u: apass = false; break;
        case 1u: apass = true; break;
        case 2u: apass = ua < e.aref; break;
        case 3u: apass = ua <= e.aref; break;
        case 4u: apass = ua == e.aref; break;
        case 5u: apass = ua >= e.aref; break;
        case 6u: apass = ua > e.aref; break;
        default: apass = ua != e.aref; break;
        }
        if (!apass) {
            if (e.afail == 0u) return;
            if (e.afail == 1u) z_write = false;
            else if (e.afail == 2u) fb_write = false;
            else { z_write = false; rgb_only = true; }
        }
    }
    if ((e.flags & EF_ZTE) != 0u) {
        uint zmax = (e.zpsm == G_PSMZ32) ? 0xFFFFFFFFu : ((e.zpsm == G_PSMZ24) ? 0xFFFFFFu : 0xFFFFu);
        if (z > zmax) z = zmax;
        if (e.ztst == 0u) return;
        if (e.ztst >= 2u) {
            uint zcur = g_px_read(e.zpsm, e.zbp, e.fbw, ux, uy);
            if (e.ztst == 2u ? (z < zcur) : (z <= zcur)) return;
        }
    } else z_write = false;
    uint dst = 0u; bool have_dst = false;
    if ((e.flags & EF_DATE) != 0u) {
        uint v = g_px_read(e.fpsm, e.fbp, e.fbw, ux, uy);
        dst = is16fmt(e.fpsm) ? g_c16to32(v, false, 0u, 0x80u) : (e.fpsm == G_PSMCT24 ? (v | 0x80000000u) : v);
        have_dst = true;
        if (((dst >> 31) & 1u) != ((e.flags & EF_DATM) != 0u ? 1u : 0u)) return;
    }
    if (fb_write) {
        if ((e.flags & EF_FGE) != 0u) {
            int fr = (int)(e.fogcol & 255u), fg = (int)((e.fogcol >> 8) & 255u), fbb = (int)((e.fogcol >> 16) & 255u);
            r = (r * fog + fr * (255 - fog)) >> 8; g = (g * fog + fg * (255 - fog)) >> 8; b = (b * fog + fbb * (255 - fog)) >> 8;
        }
        if ((e.flags & EF_ABE) != 0u && !((e.flags & EF_PABE) != 0u && a < 0x80)) {
            if (!have_dst) {
                uint v = g_px_read(e.fpsm, e.fbp, e.fbw, ux, uy);
                dst = is16fmt(e.fpsm) ? g_c16to32(v, false, 0u, 0x80u) : (e.fpsm == G_PSMCT24 ? (v | 0x80000000u) : v);
            }
            int cd0 = (int)(dst & 255u), cd1 = (int)((dst >> 8) & 255u), cd2 = (int)((dst >> 16) & 255u);
            int C = e.bc == 0u ? a : (e.bc == 1u ? (int)(dst >> 24) : (int)e.fix);
            int A0 = e.ba == 0u ? r : (e.ba == 1u ? cd0 : 0), B0 = e.bb == 0u ? r : (e.bb == 1u ? cd0 : 0), D0 = e.bd == 0u ? r : (e.bd == 1u ? cd0 : 0);
            int A1 = e.ba == 0u ? g : (e.ba == 1u ? cd1 : 0), B1 = e.bb == 0u ? g : (e.bb == 1u ? cd1 : 0), D1 = e.bd == 0u ? g : (e.bd == 1u ? cd1 : 0);
            int A2 = e.ba == 0u ? b : (e.ba == 1u ? cd2 : 0), B2 = e.bb == 0u ? b : (e.bb == 1u ? cd2 : 0), D2 = e.bd == 0u ? b : (e.bd == 1u ? cd2 : 0);
            r = (((A0 - B0) * C) >> 7) + D0;
            g = (((A1 - B1) * C) >> 7) + D1;
            b = (((A2 - B2) * C) >> 7) + D2;
        }
        if ((e.flags & EF_COLCLAMP) != 0u) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
        else { r &= 255; g &= 255; b &= 255; }
        uint aa = ((uint)clamp255(a) & 0xFFu) | e.fba;
        uint c = (uint)r | ((uint)g << 8) | ((uint)b << 16) | (aa << 24);
        uint msk = e.fbmsk | (rgb_only ? 0xFF000000u : 0u);
        if (is16fmt(e.fpsm)) {
            uint c16 = g_c32to16(c), m16 = (g_c32to16(msk) | ((msk >> 31) << 15)) & 0xFFFFu;
            if (m16 != 0u) { uint old = g_px_read(e.fpsm, e.fbp, e.fbw, ux, uy); c16 = (c16 & ~m16) | (old & m16); }
            g_px_write(e.fpsm, e.fbp, e.fbw, ux, uy, c16);
        } else {
            if (msk != 0u) { uint old = g_px_read(G_PSMCT32, e.fbp, e.fbw, ux, uy); c = (c & ~msk) | (old & msk); }
            g_px_write(e.fpsm, e.fbp, e.fbw, ux, uy, c);
        }
    }
    if (z_write) g_px_write(e.zpsm, e.zbp, e.fbw, ux, uy, z);
}

// ------------------------------------------------------------------ primitives
FN bool g_edge_in(int px, int py, int ax, int ay, int bx, int by, bool tl, bool big) {
    int dx = bx - ax, dy = by - ay;
    if (big) {
        float ef = (float)dx * (float)(py - ay) - (float)dy * (float)(px - ax);
        return ef > 0.0f || (ef == 0.0f && tl);
    }
    int ev = dx * (py - ay) - dy * (px - ax);
    return ev > 0 || (ev == 0 && tl);
}

// Draw primitive p at sample (X, Y) of the HD_S-times finer grid, if it covers it. The sample
// sits at the centre of its sub-pixel; with HD_S = 1 this is the PS2's pixel centre.
FN void g_raster_pixel(uint pi, int X, int Y) {
    GpuPrim p = PRIM(pi);
    int S = (int)HD_S;
    int x = X / S, y = Y / S, sx = X - x * S, sy = Y - y * S;
    if (x < p.x0 || x > p.x1 || y < p.y0 || y > p.y1) return;
    // sample position relative to the pixel's corner, in pixels
    float ox = ((float)sx + 0.5f) / (float)S, oy = ((float)sy + 0.5f) / (float)S;
    if (p.type == PT_TRIANGLE) {
        // edges in 1/(16 S) pixel units: exact integers for every sample position
        int px = (x - p.ox) * 16 * S + sx * 16 + 8, py = (y - p.oy) * 16 * S + sy * 16 + 8;
        bool big = (p.flags & PF_BIG) != 0u;
        if (!g_edge_in(px, py, p.vx1 * S, p.vy1 * S, p.vx2 * S, p.vy2 * S, (p.flags & PF_TL0) != 0u, big)) return;
        if (!g_edge_in(px, py, p.vx2 * S, p.vy2 * S, p.vx0 * S, p.vy0 * S, (p.flags & PF_TL1) != 0u, big)) return;
        if (!g_edge_in(px, py, p.vx0 * S, p.vy0 * S, p.vx1 * S, p.vy1 * S, (p.flags & PF_TL2) != 0u, big)) return;
    } else {
        // sprite: covered when the sample lies in [x0, x1) x [y0, y1) (f0[0..3]); at 1x this is
        // exactly the PS2's pixel-centre rule the bounding box was made with
        float fx = (float)x + ox, fy = (float)y + oy;
        if (fx < p.f0[0] || fx >= p.f0[2] || fy < p.f0[1] || fy >= p.f0[3]) return;
    }
    G_SUB = (uint)(sy * S + sx);
    GpuEnv e = ENV(p.env);
    float dxp = ((float)x + ox) - p.ax, dyp = ((float)y + oy) - p.ay;
    int r, g, b, a;
    if ((e.flags & EF_IIP) != 0u && p.type == PT_TRIANGLE) {
        r = (int)(p.f0[0] + p.fdx[0] * dxp + p.fdy[0] * dyp);
        g = (int)(p.f0[1] + p.fdx[1] * dxp + p.fdy[1] * dyp);
        b = (int)(p.f0[2] + p.fdx[2] * dxp + p.fdy[2] * dyp);
        a = (int)(p.f0[3] + p.fdx[3] * dxp + p.fdy[3] * dyp);
    } else {
        r = (int)(p.flatcol & 255u); g = (int)((p.flatcol >> 8) & 255u); b = (int)((p.flatcol >> 16) & 255u); a = (int)(p.flatcol >> 24);
    }
    // depth: exact base value plus a float offset
    float zd = p.zdx * dxp + p.zdy * dyp;
    uint z = p.z0;
    if (zd != 0.0f) {
        float zf = FLOORF(zd);
        if (zf < 0.0f) z = (-zf >= (float)p.z0) ? 0u : p.z0 - (uint)(-zf);
        else z = (zf >= (float)(0xFFFFFFFFu - p.z0)) ? 0xFFFFFFFFu : p.z0 + (uint)zf;
    }
    int fog = (int)(p.f0[7] + p.fdx[7] * dxp + p.fdy[7] * dyp);
    if ((e.flags & EF_TEX) != 0u) {
        float s = p.f0[4] + p.fdx[4] * dxp + p.fdy[4] * dyp;
        float t = p.f0[5] + p.fdx[5] * dxp + p.fdy[5] * dyp;
        float tu, tv;
        if ((e.flags & EF_FST) == 0u && p.type == PT_TRIANGLE) {
            float q = p.f0[6] + p.fdx[6] * dxp + p.fdy[6] * dyp;
            float iq = q != 0.0f ? 1.0f / q : 1.0f;
            tu = s * iq * (float)(1u << e.tw); tv = t * iq * (float)(1u << e.th);
        } else { tu = s; tv = t; }
        bool lin = (e.flags & EF_LINEAR) != 0u;
        g_shade(e, lin, r, g, b, a, tu, tv);
    }
    g_put_pixel(e, x, y, z, r, g, b, a, fog);
}

// ------------------------------------------------------------------ transfers / display
// Host->local transfer: pixel i of a w x h rectangle at (sx, sy).
FN void g_xfer_pixel(uint dpsm, uint dbp, uint dbw, uint sx, uint sy, uint w, uint i, uint v) {
    uint x = (sx + i % w) & 2047u, y = (sy + i / w) & 2047u;
    for (uint k = 0u; k < HD_S * HD_S; k++) { G_SUB = k; g_px_write(dpsm, dbp, dbw, x, y, v); }
    G_SUB = 0u;
}

// Display read-out: pixel (x, y) of the visible picture as 0xAABBGGRR (alpha forced to 255).
// At internal resolution the host sets G_SUB to the sub-pixel it wants.
FN uint g_display_pixel(uint fbp, uint fbw, uint psm, uint dbx, uint dby, uint x, uint y) {
    uint sx = (dbx + x) & 2047u, sy = (dby + y) & 2047u;
    if (psm == G_PSMCT32 || psm == G_PSMCT24) return g_px_read(G_PSMCT32, fbp, fbw, sx, sy) | 0xFF000000u;
    return g_c16to32(g_px_read(psm, fbp, fbw, sx, sy), false, 0u, 0x80u) | 0xFF000000u;
}
#endif // GSGPU_SHARED_FUNCS
#endif // GSGPU_TYPES_ONLY
