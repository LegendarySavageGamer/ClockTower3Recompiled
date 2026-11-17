#if defined(__linux__)
#include <execinfo.h>
#include <dlfcn.h>
#endif
#include <time.h>
#include <unordered_map>
// Software Graphics Synthesizer.
//
// * 4 MB of local memory with the GS's swizzled page/block/column layouts for every
//   pixel format (PSMCT32/24/16/16S, PSMT8/4/8H/4HL/4HH, PSMZ32/24/16/16S).
// * Host->local and local->local image transfers, CLUT loading (CSM1).
// * Points, lines, line strips, triangles, strips, fans and sprites with Gouraud shading,
//   perspective-correct (STQ) or affine (UV) texturing, alpha test, destination alpha
//   test, depth test, alpha blending, fog, frame/Z write masks and scissoring.
// * Display circuit read-out (PMODE/DISPFB/DISPLAY) into an RGBA image for the window.
#include "gs.h"
#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#else
#include <sys/stat.h>
#endif
#include <ctime>
#include "runtime.h"
#include "gsgpu.h"
#include <vector>
#include <algorithm>
#include <cmath>
#include <thread>
#include <atomic>
#include <mutex>
#include <condition_variable>
#include <cstdlib>
#include <map>
#include <string>

// ================================================================== local memory + swizzling
static u32 g_vram[1024 * 1024];          // 4 MB as 32-bit words
static inline u8* vram8() { return (u8*)g_vram; }

static const u8 BLK32[4][8] = {
    { 0, 1, 4, 5, 16, 17, 20, 21}, { 2, 3, 6, 7, 18, 19, 22, 23},
    { 8, 9, 12, 13, 24, 25, 28, 29}, {10, 11, 14, 15, 26, 27, 30, 31}};
static const u8 BLK16[8][4] = {
    {0, 2, 8, 10}, {1, 3, 9, 11}, {4, 6, 12, 14}, {5, 7, 13, 15},
    {16, 18, 24, 26}, {17, 19, 25, 27}, {20, 22, 28, 30}, {21, 23, 29, 31}};
static const u8 BLK16S[8][4] = {
    {0, 2, 16, 18}, {1, 3, 17, 19}, {8, 10, 24, 26}, {9, 11, 25, 27},
    {4, 6, 20, 22}, {5, 7, 21, 23}, {12, 14, 28, 30}, {13, 15, 29, 31}};
static u8 COL32[8][8], COL16[8][16], COL8[16][16];
static u16 COL4[16][32];

static void build_tables() {
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 8; x++)
            COL32[y][x] = (u8)(((y >> 1) * 16) + ((y & 1) * 2) + ((x >> 1) * 4) + (x & 1));
    for (int y = 0; y < 8; y++)
        for (int x = 0; x < 16; x++) {
            int xx = x & 7, hi = x >> 3;
            COL16[y][x] = (u8)(((y >> 1) * 32) + ((y & 1) * 4) + ((xx >> 1) * 8) + ((xx & 1) * 2) + hi);
        }
    // PSMT8 / PSMT4: 4 columns of 4 rows; odd columns (and the 2nd half of each column)
    // have their groups of 4 entries swapped.
    static const u8 A8[16] = {0, 4, 16, 20, 32, 36, 48, 52, 2, 6, 18, 22, 34, 38, 50, 54};
    for (int row = 0; row < 16; row++) {
        int col = row >> 2, r = row & 3;
        bool swap = ((col & 1) != 0) ^ (r >= 2);
        for (int x = 0; x < 16; x++) {
            int sx = swap ? (x ^ 4) : x;
            COL8[row][x] = (u8)(A8[sx] + (r >= 2 ? 1 : 0) + ((r & 1) ? 8 : 0) + col * 64);
        }
    }
    static const u8 A4[32] = {0, 8, 32, 40, 64, 72, 96, 104, 2, 10, 34, 42, 66, 74, 98, 106,
                              4, 12, 36, 44, 68, 76, 100, 108, 6, 14, 38, 46, 70, 78, 102, 110};
    for (int row = 0; row < 16; row++) {
        int col = row >> 2, r = row & 3;
        bool swap = ((col & 1) != 0) ^ (r >= 2);
        for (int x = 0; x < 32; x++) {
            int sx = swap ? (x ^ 4) : x;
            COL4[row][x] = (u16)(A4[sx] + (r >= 2 ? 1 : 0) + ((r & 1) ? 16 : 0) + col * 128);
        }
    }
}

enum {
    PSMCT32 = 0x00, PSMCT24 = 0x01, PSMCT16 = 0x02, PSMCT16S = 0x0A, PSMT8 = 0x13, PSMT4 = 0x14,
    PSMT8H = 0x1B, PSMT4HL = 0x24, PSMT4HH = 0x2C, PSMZ32 = 0x30, PSMZ24 = 0x31, PSMZ16 = 0x32, PSMZ16S = 0x3A
};

// Per-format offset tables (position within one page -> offset), built once at start-up.
static u16 OFF32[2][32][64];          // [z][y&31][x&63]  word offset in an 8 KB page
static u16 OFF16[4][64][64];          // [s|z<<1][y&63][x&63] halfword offset
static u16 OFF8[64][128];             // byte offset
static u16 OFF4[128][128];            // nibble offset

static void build_offset_tables() {
    for (int z = 0; z < 2; z++)
        for (int y = 0; y < 32; y++)
            for (int x = 0; x < 64; x++) {
                u32 blk = BLK32[(y >> 3) & 3][(x >> 3) & 7]; if (z) blk ^= 24;
                OFF32[z][y][x] = (u16)(blk * 64 + COL32[y & 7][x & 7]);
            }
    for (int v = 0; v < 4; v++)
        for (int y = 0; y < 64; y++)
            for (int x = 0; x < 64; x++) {
                bool sw = v & 1, z = v & 2;
                u32 blk = sw ? BLK16S[(y >> 3) & 7][(x >> 4) & 3] : BLK16[(y >> 3) & 7][(x >> 4) & 3]; if (z) blk ^= 24;
                OFF16[v][y][x] = (u16)(blk * 128 + COL16[y & 7][x & 15]);
            }
    for (int y = 0; y < 64; y++)
        for (int x = 0; x < 128; x++)
            OFF8[y][x] = (u16)(BLK32[(y >> 4) & 3][(x >> 4) & 7] * 256 + COL8[y & 15][x & 15]);
    for (int y = 0; y < 128; y++)
        for (int x = 0; x < 128; x++)
            OFF4[y][x] = (u16)(BLK16[(y >> 4) & 7][(x >> 5) & 3] * 512 + COL4[y & 15][x & 31]);
}

// The same tables, flattened for the GPU renderer (layout in gsgpu_shared.hlsli).
void gsgpu_offtab_build(std::vector<u32>& out) {
    out.assign(OT_SIZE, 0);
    for (int z = 0; z < 2; z++) for (int y = 0; y < 32; y++) for (int x = 0; x < 64; x++) out[OT_32 + z * 2048 + y * 64 + x] = OFF32[z][y][x];
    for (int v = 0; v < 4; v++) for (int y = 0; y < 64; y++) for (int x = 0; x < 64; x++) out[OT_16 + v * 4096 + y * 64 + x] = OFF16[v][y][x];
    for (int y = 0; y < 64; y++) for (int x = 0; x < 128; x++) out[OT_8 + y * 128 + x] = OFF8[y][x];
    for (int y = 0; y < 128; y++) for (int x = 0; x < 128; x++) out[OT_4 + y * 128 + x] = OFF4[y][x];
}

static inline u32 addr32(u32 bp, u32 bw, u32 x, u32 y, bool z = false) {
    return (bp * 64 + ((x >> 6) + (y >> 5) * bw) * 2048 + OFF32[z][y & 31][x & 63]) & 0xFFFFF;
}
static inline u32 addr16(u32 bp, u32 bw, u32 x, u32 y, bool s, bool z = false) {
    return (bp * 128 + ((x >> 6) + (y >> 6) * bw) * 4096 + OFF16[(s ? 1 : 0) | (z ? 2 : 0)][y & 63][x & 63]) & 0x1FFFFF;
}
static inline u32 addr8(u32 bp, u32 bw, u32 x, u32 y) {
    u32 pw = bw >> 1; if (!pw) pw = 1;
    return (bp * 256 + ((x >> 7) + (y >> 6) * pw) * 8192 + OFF8[y & 63][x & 127]) & 0x3FFFFF;
}
static inline u32 addr4(u32 bp, u32 bw, u32 x, u32 y) {
    u32 pw = bw >> 1; if (!pw) pw = 1;
    return (bp * 512 + ((x >> 7) + (y >> 7) * pw) * 16384 + OFF4[y & 127][x & 127]) & 0x7FFFFF;
}
static inline u16 rd16v(u32 ha) { u16 v; memcpy(&v, vram8() + ha * 2, 2); return v; }
static inline void wr16v(u32 ha, u16 v) { memcpy(vram8() + ha * 2, &v, 2); }
static inline u32 rd4v(u32 na) { u8 b = vram8()[na >> 1]; return (na & 1) ? (b >> 4) : (b & 15); }
static inline void wr4v(u32 na, u32 v) { u8& b = vram8()[na >> 1]; b = (na & 1) ? (u8)((b & 0x0F) | (v << 4)) : (u8)((b & 0xF0) | (v & 15)); }

static u32 px_read(u32 psm, u32 bp, u32 bw, u32 x, u32 y) {
    switch (psm) {
    case PSMCT32: case PSMZ32: return g_vram[addr32(bp, bw, x, y, psm == PSMZ32)];
    case PSMCT24: case PSMZ24: return g_vram[addr32(bp, bw, x, y, psm == PSMZ24)] & 0xFFFFFF;
    case PSMCT16: case PSMZ16: return rd16v(addr16(bp, bw, x, y, false, psm == PSMZ16));
    case PSMCT16S: case PSMZ16S: return rd16v(addr16(bp, bw, x, y, true, psm == PSMZ16S));
    case PSMT8: return vram8()[addr8(bp, bw, x, y)];
    case PSMT4: return rd4v(addr4(bp, bw, x, y));
    case PSMT8H: return g_vram[addr32(bp, bw, x, y)] >> 24;
    case PSMT4HL: return (g_vram[addr32(bp, bw, x, y)] >> 24) & 15;
    case PSMT4HH: return g_vram[addr32(bp, bw, x, y)] >> 28;
    }
    return g_vram[addr32(bp, bw, x, y)];
}
static void px_write(u32 psm, u32 bp, u32 bw, u32 x, u32 y, u32 v) {
    switch (psm) {
    case PSMCT32: case PSMZ32: g_vram[addr32(bp, bw, x, y, psm == PSMZ32)] = v; break;
    case PSMCT24: case PSMZ24: { u32& w = g_vram[addr32(bp, bw, x, y, psm == PSMZ24)]; w = (w & 0xFF000000u) | (v & 0xFFFFFF); break; }
    case PSMCT16: case PSMZ16: wr16v(addr16(bp, bw, x, y, false, psm == PSMZ16), (u16)v); break;
    case PSMCT16S: case PSMZ16S: wr16v(addr16(bp, bw, x, y, true, psm == PSMZ16S), (u16)v); break;
    case PSMT8: vram8()[addr8(bp, bw, x, y)] = (u8)v; break;
    case PSMT4: wr4v(addr4(bp, bw, x, y), v); break;
    case PSMT8H: { u32& w = g_vram[addr32(bp, bw, x, y)]; w = (w & 0x00FFFFFFu) | (v << 24); break; }
    case PSMT4HL: { u32& w = g_vram[addr32(bp, bw, x, y)]; w = (w & 0xF0FFFFFFu) | ((v & 15) << 24); break; }
    case PSMT4HH: { u32& w = g_vram[addr32(bp, bw, x, y)]; w = (w & 0x0FFFFFFFu) | ((v & 15) << 28); break; }
    default: g_vram[addr32(bp, bw, x, y)] = v; break;
    }
}

// ================================================================== multi-threaded rendering
// Draw commands are queued; N worker threads each own every N-th row of the screen and
// replay all commands in order, so the result is identical to drawing on one thread.
static thread_local int t_band_k = 0, t_band_n = 1;
static const int BAND_H = 16;      // rows per band; bands are dealt round-robin to the workers
static inline bool own_row(int y) { return t_band_n == 1 || ((y / BAND_H) % t_band_n) == t_band_k; }
// Does this worker own any row in [y0, y1]?
static inline bool own_any(int y0, int y1) {
    if (t_band_n == 1) return true;
    if (y1 < y0) return false;
    if (y1 - y0 + 1 >= BAND_H * t_band_n) return true;
    for (int b = y0 / BAND_H; b <= y1 / BAND_H; b++) if ((b % t_band_n) == t_band_k) return true;
    return false;
}
static void gs_flush();            // wait until every queued draw is finished
u64 g_flush_why[8];
#define GS_FLUSH(why) do { if (gs_pending()) g_flush_why[why]++; gs_flush(); } while (0)
static bool gs_pending();
static bool g_uncached_pending = false;
static inline void rec_put(u8 kind, u8 reg, const void* data, size_t n);   // GS stream recorder

// ================================================================== registers / state
static u64 R[0x80];
static GsStats g_st, g_last;
void gs_count_packet() { g_st.packets++; }

#define BITS(v, lo, n) ((u32)(((v) >> (lo)) & ((1ull << (n)) - 1)))

typedef GsVertex Vertex;
static Vertex g_vq[3];
static int g_vcount = 0;
static u64 g_rgbaq = (0x3F800000ull << 32) | 0x80808080u, g_st_reg = 0, g_uv = 0;
static u32 g_fog = 0;

static u32 g_clut[256];
static u64 g_clut_gen = 1;
static u64 g_clut_hash = 0;

// VRAM change tracking per 8 KB page, used to keep decoded textures up to date.
static u64 g_gen = 1;
static u64 g_page_gen[512];
static u64 g_page_dgen[512];      // same, but only writes made by queued draws (transfers land at once)
static u64 g_gen_flushed = 0;     // every queued draw marked up to this generation has landed
static void page_dims(u32 psm, u32 bw, u32* pw, u32* ph, u32* stride) {
    switch (psm) {
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S: *pw = 64; *ph = 64; *stride = bw; break;
    case PSMT8: *pw = 128; *ph = 64; *stride = std::max(1u, bw >> 1); break;
    case PSMT4: *pw = 128; *ph = 128; *stride = std::max(1u, bw >> 1); break;
    default: *pw = 64; *ph = 32; *stride = bw; break;
    }
}
static void mark_rect(u32 psm, u32 bp, u32 bw, int x0, int y0, int x1, int y1, bool by_draw = false) {
    if (x1 < x0 || y1 < y0) return;
    u32 pw, ph, st; page_dims(psm, std::max(1u, bw), &pw, &ph, &st);
    u64 g = ++g_gen;
    for (u32 py = (u32)std::max(0, y0) / ph; py <= (u32)std::max(0, y1) / ph; py++)
        for (u32 px = (u32)std::max(0, x0) / pw; px <= (u32)std::max(0, x1) / pw; px++) {
            u32 p = ((bp >> 5) + px + py * st) & 511;
            g_page_gen[p] = g;
            if (by_draw) g_page_dgen[p] = g;
        }
}
// True if queued draws may still be writing somewhere in the rectangle.
static bool rect_draw_dirty(u32 psm, u32 bp, u32 bw, int x0, int y0, int x1, int y1) {
    if (x1 < x0 || y1 < y0) return false;
    u32 pw, ph, st; page_dims(psm, std::max(1u, bw), &pw, &ph, &st);
    for (u32 py = (u32)std::max(0, y0) / ph; py <= (u32)std::max(0, y1) / ph; py++)
        for (u32 px = (u32)std::max(0, x0) / pw; px <= (u32)std::max(0, x1) / pw; px++)
            if (g_page_dgen[((bp >> 5) + px + py * st) & 511] > g_gen_flushed) return true;
    return false;
}
static u32 g_cbp_loaded[2] = {0xFFFFFFFF, 0xFFFFFFFF};
static bool g_gpu_only = false;      // the GPU renderer draws and the software one is idle
static bool g_gpu_on = false;        // primitives go to the GPU renderer (also in compare mode)

static struct Xfer { bool active = false; u32 dbp, dbw, dpsm, x, y, sx, sy, w, h; } g_xfer;
static std::vector<u32> g_xfer_px;    // pixels of the current transfer, for the GPU renderer
static bool g_xfer_shadow = true;     // also write the CPU copy of VRAM (needed for CLUT loads)
static void gpu_xfer_done() {
    if (g_gpu_on && !g_xfer_px.empty())
        gsgpu_xfer(g_xfer.dpsm, g_xfer.dbp, g_xfer.dbw, g_xfer.sx, g_xfer.sy, g_xfer.w, (u32)g_xfer_px.size(), g_xfer_px.data());
    g_xfer_px.clear();
}

static u32 c16to32(u16 c, bool aem, u32 ta0, u32 ta1) {
    u32 r = (c & 0x1F) << 3, g = ((c >> 5) & 0x1F) << 3, b = ((c >> 10) & 0x1F) << 3;
    u32 a = (c & 0x8000) ? ta1 : ((aem && (c & 0x7FFF) == 0) ? 0 : ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
}
static u16 c32to16(u32 c) {
    return (u16)(((c >> 3) & 0x1F) | (((c >> 11) & 0x1F) << 5) | (((c >> 19) & 0x1F) << 10) | ((c >> 31) << 15));
}

static void load_clut(u64 tex0) {
    u32 psm = BITS(tex0, 20, 6), cbp = BITS(tex0, 37, 14), cpsm = BITS(tex0, 51, 4), csa = BITS(tex0, 56, 5);
    u32 cld = BITS(tex0, 61, 3);
    bool is8 = (psm == PSMT8 || psm == PSMT8H), is4 = (psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH);
    if (!is8 && !is4) return;
    switch (cld) {
    case 0: return;
    case 1: break;
    case 2: g_cbp_loaded[0] = cbp; break;
    case 3: g_cbp_loaded[1] = cbp; break;
    case 4: if (g_cbp_loaded[0] == cbp) return; g_cbp_loaded[0] = cbp; break;
    case 5: if (g_cbp_loaded[1] == cbp) return; g_cbp_loaded[1] = cbp; break;
    default: return;
    }
    u64 texa = R[0x3B];
    u32 ta0 = BITS(texa, 0, 8), ta1 = BITS(texa, 32, 8); bool aem = BITS(texa, 15, 1);
    bool c16 = (cpsm == PSMCT16 || cpsm == PSMCT16S);
    u32 cfmt = c16 ? cpsm : PSMCT32;
    if (g_uncached_pending || rect_draw_dirty(cfmt, cbp, 1, 0, 0, 15, 15)) GS_FLUSH(1);
    u32 before[256]; memcpy(before, g_clut, sizeof before);
    if (is8) {
        for (u32 i = 0; i < 256; i++) {
            u32 sw = (i & 0xE7) | ((i & 0x08) << 1) | ((i & 0x10) >> 1);   // bits 3 and 4 swapped
            u32 v = px_read(cfmt, cbp, 1, sw & 15, sw >> 4);
            g_clut[i] = c16 ? c16to32((u16)v, aem, ta0, ta1) : v;
        }
    } else {
        u32 off = (csa & 15) * 16;
        for (u32 i = 0; i < 16; i++) {
            u32 v = px_read(cfmt, cbp, 1, i & 7, i >> 3);
            g_clut[(off + i) & 255] = c16 ? c16to32((u16)v, aem, ta0, ta1) : v;
        }
    }
    if (memcmp(before, g_clut, sizeof before) != 0) {
        g_clut_gen++;
        u64 h = 1469598103934665603ull;
        for (u32 v : g_clut) { h ^= v; h *= 1099511628211ull; }
        g_clut_hash = h;
    }
}

// ================================================================== texturing
struct TexCacheEntry;
static TexCacheEntry* g_cur_entry = nullptr;   // cache entry of the primitive being set up
struct TexState {
    bool on, fst, linear; u32 tbp, tbw, psm, tw, th, tcc, tfx, csa;
    u32 wms, wmt, minu, maxu, minv, maxv; u32 ta0, ta1; bool aem;
    const u32* cache;     // decoded RGBA texels (1 << tw) x (1 << th), or null
};

static inline int wrapc(int c, int size, u32 mode, u32 mn, u32 mx) {
    switch (mode) {
    case 0: return c & (size - 1);
    case 1: return c < 0 ? 0 : c >= size ? size - 1 : c;
    case 2: return c < (int)mn ? (int)mn : c > (int)mx ? (int)mx : c;
    default: return (int)(((u32)c & mn) | mx);
    }
}

static u32 tex_fetch(const TexState& t, int x, int y) {
    x = wrapc(x, 1 << t.tw, t.wms, t.minu, t.maxu);
    y = wrapc(y, 1 << t.th, t.wmt, t.minv, t.maxv);
    if (t.cache) {
        x &= (1 << t.tw) - 1; y &= (1 << t.th) - 1;   // region modes can point outside; stay in the decode
        return t.cache[((size_t)y << t.tw) + x];
    }
    switch (t.psm) {
    case PSMCT32: return px_read(PSMCT32, t.tbp, t.tbw, x, y);
    case PSMCT24: { u32 v = px_read(PSMCT24, t.tbp, t.tbw, x, y); return v | ((t.aem && v == 0) ? 0 : (t.ta0 << 24)); }
    case PSMCT16: case PSMCT16S: return c16to32((u16)px_read(t.psm, t.tbp, t.tbw, x, y), t.aem, t.ta0, t.ta1);
    case PSMT8: case PSMT8H: return g_clut[px_read(t.psm, t.tbp, t.tbw, x, y)];
    case PSMT4: case PSMT4HL: case PSMT4HH: return g_clut[((t.csa & 15) * 16 + px_read(t.psm, t.tbp, t.tbw, x, y)) & 255];
    }
    return px_read(PSMCT32, t.tbp, t.tbw, x, y);
}

// Decoded-texture cache. Textures are converted to RGBA lazily in 8x8 tiles: only the
// tiles a primitive can touch are decoded (on the submitting thread, before the draw is
// queued). Entries are keyed by palette *contents*, so switching between a few palettes
// reuses earlier decodes, and they are refreshed when their VRAM pages change.
struct TexCacheEntry {
    u32 tbp, tbw, psm, tw, th, csa; u64 texa, clut_hash, last_use;
    u32 pw, ph, ppr;                       // page size in texels, pages per row of the texture
    std::vector<u16> pages; std::vector<u64> page_seen; std::vector<u32>* px = nullptr; std::vector<u8> tile_ok; size_t n_ok = 0;
    ~TexCacheEntry() { delete px; }
    u32 clut[256]; u32 ta0, ta1; bool aem;
};
static std::vector<TexCacheEntry*> g_texcache;
static std::vector<std::vector<u32>*> g_tc_retired;   // old texel buffers queued draws may still use
static std::unordered_map<u64, std::vector<TexCacheEntry*>> g_tc_index;
static u64 g_tc_clock = 0;
u64 g_tc_hits = 0, g_tc_stale = 0, g_tc_new = 0, g_tc_texels = 0;

static inline bool is_clut_psm(u32 psm) { return psm == PSMT8 || psm == PSMT8H || psm == PSMT4 || psm == PSMT4HL || psm == PSMT4HH; }

static void decode_tile(TexCacheEntry& e, u32 tx, u32 ty) {
    u32 w = 1u << e.tw, h = 1u << e.th;
    u32 xe = std::min(tx * 8 + 8, w), ye = std::min(ty * 8 + 8, h);
    for (u32 y = ty * 8; y < ye; y++) {
        u32* out = &(*e.px)[(size_t)y * w];
        switch (e.psm) {
        case PSMCT32: for (u32 x = tx * 8; x < xe; x++) out[x] = g_vram[addr32(e.tbp, e.tbw, x, y)]; break;
        case PSMT8: for (u32 x = tx * 8; x < xe; x++) out[x] = e.clut[vram8()[addr8(e.tbp, e.tbw, x, y)]]; break;
        case PSMT4: { const u32* cl = e.clut + e.csa * 16; for (u32 x = tx * 8; x < xe; x++) out[x] = cl[rd4v(addr4(e.tbp, e.tbw, x, y))]; } break;
        case PSMCT24: for (u32 x = tx * 8; x < xe; x++) { u32 r = px_read(PSMCT24, e.tbp, e.tbw, x, y); out[x] = r | ((e.aem && r == 0) ? 0 : (e.ta0 << 24)); } break;
        case PSMCT16: case PSMCT16S: for (u32 x = tx * 8; x < xe; x++) out[x] = c16to32((u16)px_read(e.psm, e.tbp, e.tbw, x, y), e.aem, e.ta0, e.ta1); break;
        case PSMT8H: for (u32 x = tx * 8; x < xe; x++) out[x] = e.clut[px_read(e.psm, e.tbp, e.tbw, x, y) & 255]; break;
        case PSMT4HL: case PSMT4HH: { const u32* cl = e.clut + e.csa * 16; for (u32 x = tx * 8; x < xe; x++) out[x] = cl[px_read(e.psm, e.tbp, e.tbw, x, y) & 15]; } break;
        default: for (u32 x = tx * 8; x < xe; x++) out[x] = px_read(e.psm, e.tbp, e.tbw, x, y); break;
        }
    }
    g_tc_texels += (xe - tx * 8) * (ye - ty * 8);
}

// Forget the decoded tiles of every page whose VRAM changed since it was decoded.
// Returns true if anything was dropped.
static bool tex_cache_refresh(TexCacheEntry& e) {
    bool dropped = false;
    u32 tw8 = ((1u << e.tw) + 7) / 8, th8 = ((1u << e.th) + 7) / 8;
    for (size_t i = 0; i < e.pages.size(); i++) {
        u64 g = g_page_gen[e.pages[i]];
        if (g <= e.page_seen[i]) continue;
        e.page_seen[i] = g;
        u32 px = (u32)(i % e.ppr), py = (u32)(i / e.ppr);
        u32 tx0 = px * e.pw / 8, ty0 = py * e.ph / 8;
        u32 tx1 = std::min(tx0 + (e.pw + 7) / 8, tw8), ty1 = std::min(ty0 + (e.ph + 7) / 8, th8);
        for (u32 ty = ty0; ty < ty1; ty++)
            for (u32 tx = tx0; tx < tx1; tx++) {
                u8& ok = e.tile_ok[(size_t)ty * tw8 + tx];
                if (ok) {
                    if (!dropped && gs_pending()) {   // queued draws may still read the old texels: give them a new buffer
                        auto* fresh = new std::vector<u32>(*e.px);
                        g_tc_retired.push_back(e.px);
                        e.px = fresh;
                    }
                    dropped = true;
                    ok = 0; e.n_ok--;
                }
            }
    }
    return dropped;
}

// Tiles are decoded on this thread, so draws still queued must not be writing the texture.
static void tex_cache_settle(TexCacheEntry& e) {
    for (u16 p : e.pages) if (g_page_dgen[p] > g_gen_flushed) { GS_FLUSH(2); return; }
}

static TexCacheEntry* tex_cache_get(TexState& t, u64 texa) {
    if (t.tw + t.th > 20) return nullptr;              // larger than 1024x1024: sample directly
    bool clut = is_clut_psm(t.psm);
    u64 ch = clut ? g_clut_hash : 0;
    u32 csa = (t.psm == PSMT4 || t.psm == PSMT4HL || t.psm == PSMT4HH) ? (t.csa & 15) : 0;
    u64 tx = (t.psm == PSMCT24 || t.psm == PSMCT16 || t.psm == PSMCT16S) ? texa : 0;
    u64 key = ((u64)t.tbp << 40) ^ ((u64)t.tbw << 32) ^ ((u64)t.psm << 24) ^ ((u64)t.tw << 16) ^ ((u64)t.th << 8) ^ csa ^ (ch * 0x9E3779B97F4A7C15ull) ^ (tx * 0xC2B2AE3D27D4EB4Full);
    auto& bucket = g_tc_index[key];
    for (auto* e : bucket) {
        if (e->tbp != t.tbp || e->tbw != t.tbw || e->psm != t.psm || e->tw != t.tw || e->th != t.th ||
            e->csa != csa || e->texa != tx || e->clut_hash != ch) continue;
        e->last_use = ++g_tc_clock;
        if (tex_cache_refresh(*e)) g_tc_stale++; else g_tc_hits++;
        tex_cache_settle(*e);
        return e;
    }
    g_tc_new++;
    if (g_texcache.size() >= 256) {                     // evict the least recently used entry
        gs_flush();
        size_t victim = 0;
        for (size_t i = 1; i < g_texcache.size(); i++) if (g_texcache[i]->last_use < g_texcache[victim]->last_use) victim = i;
        TexCacheEntry* v = g_texcache[victim];
        for (auto& kv : g_tc_index) { auto& b = kv.second; b.erase(std::remove(b.begin(), b.end(), v), b.end()); }
        delete v;
        g_texcache.erase(g_texcache.begin() + victim);
    }
    TexCacheEntry* e = new TexCacheEntry();
    e->tbp = t.tbp; e->tbw = t.tbw; e->psm = t.psm; e->tw = t.tw; e->th = t.th; e->csa = csa; e->texa = tx; e->clut_hash = ch;
    e->last_use = ++g_tc_clock;
    e->ta0 = t.ta0; e->ta1 = t.ta1; e->aem = t.aem;
    if (clut) memcpy(e->clut, g_clut, sizeof e->clut);
    u32 w = 1u << t.tw, h = 1u << t.th;
    u32 pw, ph, st; page_dims(t.psm, t.tbw, &pw, &ph, &st);
    e->pw = pw; e->ph = ph; e->ppr = (w - 1) / pw + 1;
    for (u32 py = 0; py <= (h - 1) / ph; py++)
        for (u32 px = 0; px < e->ppr; px++) e->pages.push_back((u16)(((t.tbp >> 5) + px + py * st) & 511));
    e->page_seen.assign(e->pages.size(), g_gen);
    e->px = new std::vector<u32>((size_t)w * h, 0);
    e->tile_ok.assign((size_t)((w + 7) / 8) * ((h + 7) / 8), 0);
    g_texcache.push_back(e);
    bucket.push_back(e);
    tex_cache_settle(*e);
    return e;
}

// Decode every tile in the texel rectangle [u0,u1] x [v0,v1] (inclusive, already wrapped/clamped).
static void tex_cache_prepare_rect(TexCacheEntry& e, int u0, int v0, int u1, int v1) {
    if (e.n_ok == e.tile_ok.size()) return;            // fully decoded
    u32 tw8 = ((1u << e.tw) + 7) / 8;
    int tx0 = u0 / 8, tx1 = u1 / 8;
    for (int ty = v0 / 8; ty <= v1 / 8; ty++) {
        u8* row = &e.tile_ok[(size_t)ty * tw8];
        u8* p = row + tx0; u8* end = row + tx1 + 1;
        while ((p = (u8*)memchr(p, 0, end - p)) != nullptr) {
            decode_tile(e, (u32)(p - row), (u32)ty); *p = 1; e.n_ok++;
            if (++p >= end) break;
        }
    }
}

// Texel range [lo, hi] along one axis -> list of in-texture ranges according to the wrap mode.
static int axis_ranges(float lo, float hi, int size, u32 mode, int out[4]) {
    int a = (int)std::floor(lo) - 2, b = (int)std::ceil(hi) + 2;
    if (mode == 1) { a = std::max(a, 0); b = std::min(b, size - 1); if (a > b) a = b = std::min(std::max(a, 0), size - 1); out[0] = a; out[1] = b; return 1; }
    if (mode != 0 || b - a + 1 >= size) { out[0] = 0; out[1] = size - 1; return 1; }   // region modes / wide: all
    int am = ((a % size) + size) % size, bm = am + (b - a);
    if (bm < size) { out[0] = am; out[1] = bm; return 1; }
    out[0] = am; out[1] = size - 1; out[2] = 0; out[3] = bm - size; return 2;
}

static void tex_coords_raw(bool fst, int tw, int th, const Vertex& v, float& tu, float& tv, bool& ok) {
    if (fst) { tu = v.u; tv = v.v; return; }
    if (!(v.q > 0) || !std::isfinite(v.q)) { ok = false; tu = tv = 0; return; }
    tu = v.s / v.q * (1 << tw); tv = v.t / v.q * (1 << th);
    if (!std::isfinite(tu) || !std::isfinite(tv)) ok = false;
}

// Make sure every tile the primitive (vertices g_vq[0..n-1]) can sample is decoded.
static void tex_cache_prepare(TexCacheEntry& e, const TexState& t, const Vertex* v, int n) {
    float u0 = 1e30f, u1 = -1e30f, v0 = 1e30f, v1 = -1e30f; bool ok = true;
    for (int k = 0; k < n; k++) {
        float tu, tv; tex_coords_raw(t.fst, t.tw, t.th, v[k], tu, tv, ok);
        u0 = std::min(u0, tu); u1 = std::max(u1, tu); v0 = std::min(v0, tv); v1 = std::max(v1, tv);
    }
    int w = 1 << t.tw, h = 1 << t.th;
    int ur[4], vr[4], nu, nvr;
    if (!ok) { ur[0] = 0; ur[1] = w - 1; nu = 1; vr[0] = 0; vr[1] = h - 1; nvr = 1; }
    else { nu = axis_ranges(u0, u1, w, t.wms, ur); nvr = axis_ranges(v0, v1, h, t.wmt, vr); }
    for (int i = 0; i < nu; i++)
        for (int j = 0; j < nvr; j++)
            tex_cache_prepare_rect(e, ur[2 * i], vr[2 * j], ur[2 * i + 1], vr[2 * j + 1]);
}

static u32 tex_sample(const TexState& t, float u, float v) {
    if (!t.linear) return tex_fetch(t, (int)std::floor(u), (int)std::floor(v));
    u -= 0.5f; v -= 0.5f;
    int x0 = (int)std::floor(u), y0 = (int)std::floor(v);
    float fx = u - x0, fy = v - y0;
    u32 c00 = tex_fetch(t, x0, y0), c10 = tex_fetch(t, x0 + 1, y0), c01 = tex_fetch(t, x0, y0 + 1), c11 = tex_fetch(t, x0 + 1, y0 + 1);
    u32 out = 0;
    for (int sh = 0; sh < 32; sh += 8) {
        float a = ((c00 >> sh) & 255) * (1 - fx) + ((c10 >> sh) & 255) * fx;
        float b = ((c01 >> sh) & 255) * (1 - fx) + ((c11 >> sh) & 255) * fx;
        out |= (u32)(a * (1 - fy) + b * fy + 0.5f) << sh;
    }
    return out;
}

// ================================================================== pixel pipeline
struct DrawEnv {
    u32 fbp, fbw, fpsm, fbmsk;
    u32 zbp, zpsm; bool zmsk;
    int scx0, scx1, scy0, scy1;
    bool ate; u32 atst, aref, afail;
    bool date, datm, zte; u32 ztst;
    bool abe, pabe, colclamp; u32 ba, bb, bc, bd, fix, fba;
    bool fge, iip; u32 fogcol;
    bool zonly, skip;     // only Z is written / nothing is written
    TexState tex;
};

static inline int clamp255(int v) { return v < 0 ? 0 : v > 255 ? 255 : v; }
static inline bool is16(u32 psm) { return psm == PSMCT16 || psm == PSMCT16S; }

static void put_pixel(const DrawEnv& e, int x, int y, u32 z, int r, int g, int b, int a, int fog) {
    if (x < e.scx0 || x > e.scx1 || y < e.scy0 || y > e.scy1 || !own_row(y)) return;
    bool fb_write = !e.zonly, z_write = !e.zmsk, rgb_only = false;
    if (e.ate) {
        bool pass;
        switch (e.atst) {
        case 0: pass = false; break; case 1: pass = true; break;
        case 2: pass = (u32)a < e.aref; break; case 3: pass = (u32)a <= e.aref; break;
        case 4: pass = (u32)a == e.aref; break; case 5: pass = (u32)a >= e.aref; break;
        case 6: pass = (u32)a > e.aref; break; default: pass = (u32)a != e.aref; break;
        }
        if (!pass) {
            switch (e.afail) {
            case 0: return;                                   // KEEP
            case 1: z_write = false; break;                   // FB_ONLY
            case 2: fb_write = false; break;                  // ZB_ONLY
            case 3: z_write = false; rgb_only = true; break;  // RGB_ONLY
            }
        }
    }
    if (e.zte) {
        u32 zmax = (e.zpsm == PSMZ32) ? 0xFFFFFFFFu : (e.zpsm == PSMZ24) ? 0xFFFFFFu : 0xFFFFu;
        if (z > zmax) z = zmax;
        if (e.ztst == 0) return;
        if (e.ztst >= 2) {
            u32 zcur = px_read(e.zpsm, e.zbp, e.fbw, x, y);
            if (e.ztst == 2 ? (z < zcur) : (z <= zcur)) return;
        }
    } else z_write = false;
    u32 dst = 0; bool have_dst = false;
    auto read_dst = [&]() {
        if (have_dst) return;
        u32 v = px_read(e.fpsm, e.fbp, e.fbw, x, y);
        dst = is16(e.fpsm) ? c16to32((u16)v, false, 0, 0x80) : (e.fpsm == PSMCT24 ? (v | 0x80000000u) : v);
        have_dst = true;
    };
    if (e.date) { read_dst(); if (((dst >> 31) & 1) != (u32)e.datm) return; }
    if (fb_write) {
        if (e.fge) {
            int fr = e.fogcol & 255, fg = (e.fogcol >> 8) & 255, fb = (e.fogcol >> 16) & 255;
            r = (r * fog + fr * (255 - fog)) >> 8; g = (g * fog + fg * (255 - fog)) >> 8; b = (b * fog + fb * (255 - fog)) >> 8;
        }
        if (e.abe && !(e.pabe && a < 0x80)) {
            read_dst();
            int cs[3] = {r, g, b}, cd[3] = {(int)(dst & 255), (int)((dst >> 8) & 255), (int)((dst >> 16) & 255)};
            int C = e.bc == 0 ? a : e.bc == 1 ? (int)(dst >> 24) : (int)e.fix;
            int out[3];
            for (int k = 0; k < 3; k++) {
                int A = e.ba == 0 ? cs[k] : e.ba == 1 ? cd[k] : 0;
                int B = e.bb == 0 ? cs[k] : e.bb == 1 ? cd[k] : 0;
                int D = e.bd == 0 ? cs[k] : e.bd == 1 ? cd[k] : 0;
                out[k] = (((A - B) * C) >> 7) + D;
            }
            r = out[0]; g = out[1]; b = out[2];
        }
        if (e.colclamp) { r = clamp255(r); g = clamp255(g); b = clamp255(b); }
        else { r &= 255; g &= 255; b &= 255; }
        u32 aa = ((u32)clamp255(a) & 0xFF) | e.fba;
        u32 c = (u32)r | ((u32)g << 8) | ((u32)b << 16) | (aa << 24);
        u32 msk = e.fbmsk | (rgb_only ? 0xFF000000u : 0);
        if (is16(e.fpsm)) {
            u16 c16 = c32to16(c), m16 = (u16)(c32to16(msk) | ((msk >> 31) << 15));
            if (m16) { u16 old = (u16)px_read(e.fpsm, e.fbp, e.fbw, x, y); c16 = (u16)((c16 & ~m16) | (old & m16)); }
            px_write(e.fpsm, e.fbp, e.fbw, x, y, c16);
        } else {
            if (msk) { u32 old = px_read(PSMCT32, e.fbp, e.fbw, x, y); c = (c & ~msk) | (old & msk); }
            px_write(e.fpsm, e.fbp, e.fbw, x, y, c);
        }
    }
    if (z_write) px_write(e.zpsm, e.zbp, e.fbw, x, y, z);
}

static inline void shade(const DrawEnv& e, int& r, int& g, int& b, int& a, float u, float v) {
    if (!e.tex.on) return;
    u32 t = tex_sample(e.tex, u, v);
    int tr = t & 255, tg = (t >> 8) & 255, tb = (t >> 16) & 255, ta = t >> 24;
    switch (e.tex.tfx) {
    case 0: r = std::min(255, (r * tr) >> 7); g = std::min(255, (g * tg) >> 7); b = std::min(255, (b * tb) >> 7);
            if (e.tex.tcc) a = std::min(255, (a * ta) >> 7); break;                  // MODULATE
    case 1: r = tr; g = tg; b = tb; if (e.tex.tcc) a = ta; break;                    // DECAL
    case 2: r = std::min(255, ((r * tr) >> 7) + a); g = std::min(255, ((g * tg) >> 7) + a);
            b = std::min(255, ((b * tb) >> 7) + a); if (e.tex.tcc) a = std::min(255, a + ta); break; // HIGHLIGHT
    case 3: r = std::min(255, ((r * tr) >> 7) + a); g = std::min(255, ((g * tg) >> 7) + a);
            b = std::min(255, ((b * tb) >> 7) + a); if (e.tex.tcc) a = ta; break;  // HIGHLIGHT2
    }
}

static DrawEnv make_env(u64 prim) {
    DrawEnv e;
    int c = BITS(prim, 9, 1);
    u64 frame = R[0x4C + c], zbuf = R[0x4E + c], sc = R[0x40 + c], test = R[0x47 + c], alpha = R[0x42 + c];
    u64 tex0 = R[0x06 + c], tex1 = R[0x14 + c], clamp = R[0x08 + c], texa = R[0x3B];
    e.fbp = BITS(frame, 0, 9) * 32; e.fbw = std::max(1u, BITS(frame, 16, 6)); e.fpsm = BITS(frame, 24, 6); e.fbmsk = (u32)(frame >> 32);
    e.zbp = BITS(zbuf, 0, 9) * 32; e.zpsm = BITS(zbuf, 24, 4) | 0x30; e.zmsk = BITS(zbuf, 32, 1);
    e.scx0 = BITS(sc, 0, 11); e.scx1 = BITS(sc, 16, 11); e.scy0 = BITS(sc, 32, 11); e.scy1 = BITS(sc, 48, 11);
    e.ate = BITS(test, 0, 1); e.atst = BITS(test, 1, 3); e.aref = BITS(test, 4, 8); e.afail = BITS(test, 12, 2);
    e.date = BITS(test, 14, 1); e.datm = BITS(test, 15, 1); e.zte = BITS(test, 16, 1); e.ztst = BITS(test, 17, 2);
    e.abe = BITS(prim, 6, 1);
    e.ba = BITS(alpha, 0, 2); e.bb = BITS(alpha, 2, 2); e.bc = BITS(alpha, 4, 2); e.bd = BITS(alpha, 6, 2); e.fix = BITS(alpha, 32, 8);
    e.pabe = BITS(R[0x49], 0, 1); e.colclamp = BITS(R[0x46], 0, 1); e.fba = BITS(R[0x4A + c], 0, 1) << 7;
    e.fge = BITS(prim, 5, 1); e.fogcol = (u32)R[0x3D]; e.iip = BITS(prim, 3, 1);
    TexState& t = e.tex;
    t.on = BITS(prim, 4, 1); t.fst = BITS(prim, 8, 1);
    t.tbp = BITS(tex0, 0, 14); t.tbw = std::max(1u, BITS(tex0, 14, 6));
    t.psm = BITS(tex0, 20, 6); t.tw = std::min(BITS(tex0, 26, 4), 10u); t.th = std::min(BITS(tex0, 30, 4), 10u);
    t.tcc = BITS(tex0, 34, 1); t.tfx = BITS(tex0, 35, 2); t.csa = BITS(tex0, 56, 5);
    t.wms = BITS(clamp, 0, 2); t.wmt = BITS(clamp, 2, 2);
    t.minu = BITS(clamp, 4, 10); t.maxu = BITS(clamp, 14, 10); t.minv = BITS(clamp, 24, 10); t.maxv = BITS(clamp, 34, 10);
    t.ta0 = BITS(texa, 0, 8); t.ta1 = BITS(texa, 32, 8); t.aem = BITS(texa, 15, 1);
    t.linear = BITS(tex1, 5, 1);
    t.cache = nullptr;
    g_cur_entry = (t.on && !g_gpu_only) ? tex_cache_get(t, texa) : nullptr;
    if (g_cur_entry) t.cache = g_cur_entry->px->data();
    e.zonly = false; e.skip = false;
    // --- simplify equivalent states so more draws hit the fast paths ---
    if (e.ate && e.atst == 1) e.ate = false;                       // ALWAYS
    if (e.ate && e.atst == 0) {                                     // NEVER: only the AFAIL action happens
        switch (e.afail) {
        case 0: e.skip = true; break;                               // KEEP: nothing is written
        case 1: e.ate = false; e.zmsk = true; break;                // FB_ONLY
        case 2: e.ate = false; e.zonly = true; break;               // ZB_ONLY
        case 3: e.ate = false; e.zmsk = true; e.fbmsk |= 0xFF000000u; break; // RGB_ONLY
        }
    }
    if (e.abe && e.bc == 2 && e.fix == 0x80 && e.ba == 0 && e.bb == 1 && e.bd == 1) e.abe = false;  // Cs exactly
    if (e.abe && e.ba == e.bb && e.bd == 0) e.abe = false;          // (X-X)*C + Cs = Cs
    if (e.zte && e.ztst == 1 && e.zmsk) e.zte = false;              // depth test off in effect
    return e;
}

// ================================================================== rasterisers
static inline void tex_coords(const DrawEnv& e, const Vertex& v, float& tu, float& tv) {
    if (e.tex.fst) { tu = v.u; tv = v.v; }
    else { float iq = (v.q != 0.0f) ? 1.0f / v.q : 1.0f; tu = v.s * iq * (1 << e.tex.tw); tv = v.t * iq * (1 << e.tex.th); }
}

// True when a pixel only needs "write color (and maybe Z)": no tests, blending, fog or masks.
static inline bool plain_pixels(const DrawEnv& e) {
    bool alpha_ok = !e.ate || e.atst == 1;
    bool z_ok = !e.zte || e.ztst == 1;
    return alpha_ok && z_ok && !e.date && !e.fge && !e.abe && e.fbmsk == 0 &&
           (e.fpsm == PSMCT32 || e.fpsm == PSMCT24) && e.colclamp;
}

static void draw_sprite(const DrawEnv& e, const Vertex& a, const Vertex& b) {
    float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x), y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
    int ix0 = std::max((int)std::ceil(x0 - 0.5f), e.scx0), ix1 = std::min((int)std::ceil(x1 - 0.5f) - 1, e.scx1);
    int iy0 = std::max((int)std::ceil(y0 - 0.5f), e.scy0), iy1 = std::min((int)std::ceil(y1 - 0.5f) - 1, e.scy1);
    if (ix0 > ix1 || iy0 > iy1) return;
    float au, av, bu, bv;
    tex_coords(e, a, au, av); tex_coords(e, b, bu, bv);
    float dx = b.x - a.x, dy = b.y - a.y;
    float du = dx != 0 ? (bu - au) / dx : 0, dv = dy != 0 ? (bv - av) / dy : 0;

    // Bilinear filtering of a 1:1, texel-aligned copy gives exactly the nearest texel.
    DrawEnv ee = e;
    if (ee.tex.on && ee.tex.linear && std::fabs(du - 1.0f) < 1e-4f && std::fabs(dv - 1.0f) < 1e-4f) {
        float fu = au + ((ix0 + 0.5f) - a.x) * du - 0.5f, fv = av + ((iy0 + 0.5f) - a.y) * dv - 0.5f;
        if (std::fabs(fu - std::round(fu)) < 0.01f && std::fabs(fv - std::round(fv)) < 0.01f) ee.tex.linear = false;
    }

    if (ee.zonly) {                         // depth clear: only Z is written
        if (!(ee.zte && !ee.zmsk)) return;
        bool test = ee.ztst >= 2;
        u32 zmax = (ee.zpsm == PSMZ32) ? 0xFFFFFFFFu : (ee.zpsm == PSMZ24) ? 0xFFFFFFu : 0xFFFFu;
        u32 z = std::min(b.z, zmax);
        if (ee.ztst == 0) return;
        for (int y = iy0; y <= iy1; y++) if (own_row(y))
            for (int x = ix0; x <= ix1; x++) {
                if (test) { u32 zc = px_read(ee.zpsm, ee.zbp, ee.fbw, x, y); if (ee.ztst == 2 ? z < zc : z <= zc) continue; }
                px_write(ee.zpsm, ee.zbp, ee.fbw, x, y, z);
            }
        return;
    }
    if (!ee.tex.on && ee.abe && !ee.ate && !ee.date && !ee.fge && !ee.zte && ee.fbmsk == 0 &&
        ee.fpsm == PSMCT32 && ee.colclamp && !(ee.pabe)) {     // full-screen fades etc.
        int cs[3] = {b.r, b.g, b.b};
        for (int y = iy0; y <= iy1; y++) if (own_row(y))
            for (int x = ix0; x <= ix1; x++) {
                u32& w = g_vram[addr32(ee.fbp, ee.fbw, x, y)];
                u32 dst = w;
                int cd[3] = {(int)(dst & 255), (int)((dst >> 8) & 255), (int)((dst >> 16) & 255)};
                int C = ee.bc == 0 ? b.a : ee.bc == 1 ? (int)(dst >> 24) : (int)ee.fix;
                u32 out = 0;
                for (int k = 0; k < 3; k++) {
                    int A = ee.ba == 0 ? cs[k] : ee.ba == 1 ? cd[k] : 0;
                    int B = ee.bb == 0 ? cs[k] : ee.bb == 1 ? cd[k] : 0;
                    int D = ee.bd == 0 ? cs[k] : ee.bd == 1 ? cd[k] : 0;
                    out |= (u32)clamp255((((A - B) * C) >> 7) + D) << (k * 8);
                }
                w = out | (((u32)clamp255(b.a) | ee.fba) << 24);
            }
        return;
    }
    if (plain_pixels(ee)) {
        bool zw = ee.zte && !ee.zmsk;
        u32 zmax = (ee.zpsm == PSMZ32) ? 0xFFFFFFFFu : (ee.zpsm == PSMZ24) ? 0xFFFFFFu : 0xFFFFu;
        u32 z = std::min(b.z, zmax);
        bool keep_top = (ee.fpsm == PSMCT24);
        if (!ee.tex.on) {   // solid fill
            u32 c = (u32)b.r | ((u32)b.g << 8) | ((u32)b.b << 16) | (((u32)b.a | ee.fba) << 24);
            for (int y = iy0; y <= iy1; y++) if (own_row(y))
                for (int x = ix0; x <= ix1; x++) {
                    u32& w = g_vram[addr32(ee.fbp, ee.fbw, x, y)];
                    w = keep_top ? ((w & 0xFF000000u) | (c & 0xFFFFFF)) : c;
                    if (zw) px_write(ee.zpsm, ee.zbp, ee.fbw, x, y, z);
                }
            return;
        }
        for (int y = iy0; y <= iy1; y++) if (own_row(y)) {
            float tv = av + ((y + 0.5f) - a.y) * dv;
            for (int x = ix0; x <= ix1; x++) {
                float tu = au + ((x + 0.5f) - a.x) * du;
                int r = b.r, g = b.g, bb = b.b, al = b.a;
                shade(ee, r, g, bb, al, tu, tv);
                u32 c = (u32)r | ((u32)g << 8) | ((u32)bb << 16) | ((((u32)al & 0xFF) | ee.fba) << 24);
                u32& w = g_vram[addr32(ee.fbp, ee.fbw, x, y)];
                w = keep_top ? ((w & 0xFF000000u) | (c & 0xFFFFFF)) : c;
                if (zw) px_write(ee.zpsm, ee.zbp, ee.fbw, x, y, z);
            }
        }
        return;
    }
    for (int y = iy0; y <= iy1; y++) if (own_row(y)) {
        float tv = av + ((y + 0.5f) - a.y) * dv;
        for (int x = ix0; x <= ix1; x++) {
            float tu = au + ((x + 0.5f) - a.x) * du;
            int r = b.r, g = b.g, bb = b.b, al = b.a;
            shade(ee, r, g, bb, al, tu, tv);
            put_pixel(ee, x, y, b.z, r, g, bb, al, b.f);
        }
    }
}

// Scanline triangle rasteriser: for each row the covered span is computed from the three
// edge equations, and every attribute is stepped incrementally across the span using its
// screen-space plane gradients (no per-pixel barycentric recomputation).
static void draw_triangle(const DrawEnv& e, const Vertex& v0, const Vertex& v1, const Vertex& v2) {
    double area = (double)(v1.x - v0.x) * (v2.y - v0.y) - (double)(v2.x - v0.x) * (v1.y - v0.y);
    if (area == 0 || !std::isfinite(area)) return;
    const Vertex* p[3] = {&v0, &v1, &v2};
    if (area < 0) { std::swap(p[1], p[2]); area = -area; }
    const Vertex &A = *p[0], &B = *p[1], &C = *p[2];
    int miny = std::max((int)std::floor(std::min({A.y, B.y, C.y})), e.scy0);
    int maxy = std::min((int)std::ceil(std::max({A.y, B.y, C.y})), e.scy1);
    if (miny > maxy) return;

    // attribute planes: f(x,y) = f(A) + dx*(x-A.x) + dy*(y-A.y)
    double bx = B.x - A.x, by = B.y - A.y, cx = C.x - A.x, cy = C.y - A.y, inv = 1.0 / area;
    auto plane = [&](double fa, double fb, double fc, double& dx, double& dy) {
        dx = ((fb - fa) * cy - (fc - fa) * by) * inv;
        dy = ((fc - fa) * bx - (fb - fa) * cx) * inv;
    };
    enum { R, G, Bc, Al, S, T, Q, U, V, F, NA };
    double f0[NA], fdx[NA], fdy[NA];
    float au, av, bu, bv, cu, cv;
    tex_coords(e, A, au, av); tex_coords(e, B, bu, bv); tex_coords(e, C, cu, cv);
    bool persp = e.tex.on && !e.tex.fst;
    double va[NA] = {(double)A.r, (double)A.g, (double)A.b, (double)A.a, A.s, A.t, A.q, au, av, (double)A.f};
    double vb[NA] = {(double)B.r, (double)B.g, (double)B.b, (double)B.a, B.s, B.t, B.q, bu, bv, (double)B.f};
    double vc[NA] = {(double)C.r, (double)C.g, (double)C.b, (double)C.a, C.s, C.t, C.q, cu, cv, (double)C.f};
    for (int k = 0; k < NA; k++) { f0[k] = va[k]; plane(va[k], vb[k], vc[k], fdx[k], fdy[k]); }
    double zdx, zdy; plane((double)A.z, (double)B.z, (double)C.z, zdx, zdy);
    const double tws = (double)(1 << e.tex.tw), ths = (double)(1 << e.tex.th);

    struct Edge { double ax, ay, dx, dy; bool tl; };
    auto mk = [](const Vertex& P, const Vertex& Qv) {
        Edge E; E.ax = P.x; E.ay = P.y; E.dx = Qv.x - P.x; E.dy = Qv.y - P.y;
        E.tl = (E.dy < 0) || (E.dy == 0 && E.dx > 0); return E;
    };
    Edge ed[3] = {mk(B, C), mk(C, A), mk(A, B)};

    for (int y = miny; y <= maxy; y++) {
        if (!own_row(y)) continue;
        double py = y + 0.5;
        // E(x) = dx*(py-ay) - dy*(x-ax) >= 0  ->  bound on x for each edge
        double lo = -1e30, hi = 1e30;
        bool empty = false;
        for (auto& E : ed) {
            double k = E.dx * (py - E.ay);          // E(x) = k - E.dy*(x - E.ax)
            if (E.dy == 0) { if (k < 0 || (k == 0 && !E.tl)) { empty = true; break; } continue; }
            double xb = E.ax + k / E.dy;            // where E(x) == 0
            if (E.dy < 0) lo = std::max(lo, xb);    // E grows with x: x >= xb
            else          hi = std::min(hi, xb);    // E shrinks with x: x <= xb
        }
        if (empty || lo > hi) continue;
        int x0 = (int)std::ceil(lo - 0.5), x1 = (int)std::floor(hi - 0.5);
        if (x0 + 0.5 == lo) { /* on an edge: keep (top-left) */ }
        if (x1 + 0.5 == hi && x1 >= x0) x1--;       // right/bottom edges exclude their pixels
        x0 = std::max(x0, e.scx0); x1 = std::min(x1, e.scx1);
        if (x0 > x1) continue;
        double px0 = x0 + 0.5 - A.x, pyd = py - A.y;
        double f[NA];
        for (int k = 0; k < NA; k++) f[k] = f0[k] + fdx[k] * px0 + fdy[k] * pyd;
        double z = (double)A.z + zdx * px0 + zdy * pyd;
        for (int x = x0; x <= x1; x++) {
            int r, g, b, a;
            if (e.iip) { r = (int)f[R]; g = (int)f[G]; b = (int)f[Bc]; a = (int)f[Al]; }
            else { r = v2.r; g = v2.g; b = v2.b; a = v2.a; }
            u32 zi = z <= 0 ? 0 : z >= 4294967295.0 ? 0xFFFFFFFFu : (u32)z;
            float tu = 0, tv = 0;
            if (e.tex.on) {
                if (persp) { double iq = f[Q] != 0 ? 1.0 / f[Q] : 1.0; tu = (float)(f[S] * iq * tws); tv = (float)(f[T] * iq * ths); }
                else { tu = (float)f[U]; tv = (float)f[V]; }
            }
            shade(e, r, g, b, a, tu, tv);
            put_pixel(e, x, y, zi, r, g, b, a, (int)f[F]);
            for (int k = 0; k < NA; k++) f[k] += fdx[k];
            z += zdx;
        }
    }
}

static void draw_line(const DrawEnv& e, const Vertex& a, const Vertex& b) {
    float dx = b.x - a.x, dy = b.y - a.y;
    int steps = (int)std::max(std::fabs(dx), std::fabs(dy));
    if (steps <= 0) steps = 1;
    float au, av, bu, bv;
    tex_coords(e, a, au, av); tex_coords(e, b, bu, bv);
    for (int i = 0; i < steps; i++) {
        float k = (float)i / steps;
        int x = (int)(a.x + dx * k), y = (int)(a.y + dy * k);
        int r = e.iip ? (int)(a.r + (b.r - a.r) * k) : b.r, g = e.iip ? (int)(a.g + (b.g - a.g) * k) : b.g;
        int bb = e.iip ? (int)(a.b + (b.b - a.b) * k) : b.b, al = e.iip ? (int)(a.a + (b.a - a.a) * k) : b.a;
        u32 z = (u32)(a.z + ((double)b.z - a.z) * k);
        shade(e, r, g, bb, al, au + (bu - au) * k, av + (bv - av) * k);
        put_pixel(e, x, y, z, r, g, bb, al, b.f);
    }
}

// ---- command queue
struct DrawCmd { DrawEnv e; Vertex v[3]; u8 type; };
static void exec_cmd(const DrawCmd& c) {
    const DrawEnv& e = c.e;
    if (t_band_n > 1) {   // skip primitives that don't touch this worker's rows before any setup work
        int nv = (c.type == 0 || c.type == 7) ? 1 : (c.type == 1 || c.type == 2 || c.type == 6) ? 2 : 3;
        float mn = c.v[0].y, mx = c.v[0].y;
        for (int k = 1; k < nv; k++) { mn = std::min(mn, c.v[k].y); mx = std::max(mx, c.v[k].y); }
        int y0 = std::max(e.scy0, (int)std::floor(mn) - 1), y1 = std::min(e.scy1, (int)std::ceil(mx) + 1);
        if (!own_any(y0, y1)) return;
    }
    switch (c.type) {
    case 0: case 7: { const Vertex& p = c.v[0]; int r = p.r, g = p.g, b = p.b, a = p.a;
              float tu, tv; tex_coords(e, p, tu, tv); shade(e, r, g, b, a, tu, tv);
              put_pixel(e, (int)p.x, (int)p.y, p.z, r, g, b, a, p.f); break; }
    case 1: case 2: draw_line(e, c.v[0], c.v[1]); break;
    case 3: case 4: case 5: draw_triangle(e, c.v[0], c.v[1], c.v[2]); break;
    case 6: draw_sprite(e, c.v[0], c.v[1]); break;
    }
}

static const u64 QCAP = 8192;
static DrawCmd* g_ring = nullptr;
static std::atomic<u64> g_wr{0};
static u64 g_flushed = 0;
struct RenderWorker { std::thread th; std::atomic<u64> done{0}; int k = 0; };
static std::vector<RenderWorker*> g_workers;
static std::mutex g_qmx;
static std::condition_variable g_cv_work, g_cv_done;
static std::atomic<int> g_sleeping{0};
static bool g_quit = false;

static u64 min_done() { u64 m = ~0ull; for (auto* w : g_workers) m = std::min(m, w->done.load()); return m; }

static void worker_main(RenderWorker* me, int n) {
    t_band_k = me->k; t_band_n = n;
    for (;;) {
        u64 w = g_wr.load(), d = me->done.load();
        if (d < w) {
            for (; d < w; d++) exec_cmd(g_ring[d % QCAP]);
            me->done.store(d);
            { std::lock_guard<std::mutex> lk(g_qmx); }
            g_cv_done.notify_all();
            continue;
        }
        // spin briefly before sleeping: draw commands usually arrive in quick bursts
        bool got = false;
        for (int i = 0; i < 20000 && !got; i++) { if (g_wr.load() > me->done.load()) got = true; else std::this_thread::yield(); }
        if (got) continue;
        std::unique_lock<std::mutex> lk(g_qmx);
        g_sleeping++;
        g_cv_work.wait(lk, [&] { return g_quit || g_wr.load() > me->done.load(); });
        g_sleeping--;
        if (g_quit) return;
    }
}

static void wake_workers() {
    if (g_sleeping.load() > 0) { { std::lock_guard<std::mutex> lk(g_qmx); } g_cv_work.notify_all(); }
}

static bool gs_pending() { return !g_workers.empty() && g_wr.load() != g_flushed; }

u64 g_flush_count = 0;
static void free_retired() { for (auto* v : g_tc_retired) delete v; g_tc_retired.clear(); }
static void gs_flush() {
    g_gen_flushed = g_gen;
    if (g_workers.empty()) return;
    u64 w = g_wr.load();
    if (w == g_flushed) { free_retired(); return; }
    g_flush_count++;
    { std::lock_guard<std::mutex> lk(g_qmx); }
    g_cv_work.notify_all();
    std::unique_lock<std::mutex> lk(g_qmx);
    g_cv_done.wait(lk, [&] { return min_done() >= w; });
    g_flushed = w;
    g_uncached_pending = false;
    free_retired();
}

static void gs_enqueue(const DrawEnv& e, u8 type) {
    if (g_workers.empty()) {
        DrawCmd c; c.e = e; c.type = type; c.v[0] = g_vq[0]; c.v[1] = g_vq[1]; c.v[2] = g_vq[2];
        exec_cmd(c);
        return;
    }
    u64 w = g_wr.load();
    if (w - min_done() >= QCAP) {          // ring full: wait for the slowest worker
        wake_workers();
        std::unique_lock<std::mutex> lk(g_qmx);
        g_cv_done.wait(lk, [&] { return w - min_done() < QCAP; });
    }
    DrawCmd& c = g_ring[w % QCAP];
    c.e = e; c.type = type; c.v[0] = g_vq[0]; c.v[1] = g_vq[1]; c.v[2] = g_vq[2];
    g_wr.store(w + 1);
    wake_workers();
}

static void gs_start_threads() {
    int n = (int)std::thread::hardware_concurrency() - 1;
    if (const char* t = getenv("CT3_THREADS")) n = atoi(t);
    n = std::max(0, std::min(n, 16));
    if (n < 2) { LOG("renderer: single-threaded"); return; }
    g_ring = new DrawCmd[QCAP];
    for (int k = 0; k < n; k++) {
        RenderWorker* w = new RenderWorker(); w->k = k;
        g_workers.push_back(w);
    }
    for (auto* w : g_workers) w->th = std::thread(worker_main, w, n);
    for (auto* w : g_workers) w->th.detach();
    LOG("renderer: %d threads", n);
}

// ================================================================== GPU renderer hand-off
static void gpu_submit(const DrawEnv& d, u64 prim, u32 type) {
    GpuEnv e; memset(&e, 0, sizeof e);
    e.fbp = d.fbp; e.fbw = d.fbw; e.fpsm = d.fpsm; e.fbmsk = d.fbmsk;
    e.zbp = d.zbp; e.zpsm = d.zpsm;
    u32 f = 0;
    if (d.zmsk) f |= EF_ZMSK;   if (d.ate) f |= EF_ATE;   if (d.date) f |= EF_DATE; if (d.datm) f |= EF_DATM;
    if (d.zte) f |= EF_ZTE;     if (d.abe) f |= EF_ABE;   if (d.pabe) f |= EF_PABE; if (d.colclamp) f |= EF_COLCLAMP;
    if (d.fge) f |= EF_FGE;     if (d.iip) f |= EF_IIP;   if (d.zonly) f |= EF_ZONLY;
    const TexState& t = d.tex;
    if (t.on) {
        f |= EF_TEX;
        if (t.fst) f |= EF_FST; if (t.linear) f |= EF_LINEAR; if (t.tcc) f |= EF_TCC; if (t.aem) f |= EF_AEM;
        e.tbp = t.tbp; e.tbw = t.tbw; e.tpsm = t.psm; e.tw = t.tw; e.th = t.th; e.tfx = t.tfx; e.csa = t.csa;
        e.wms = t.wms; e.wmt = t.wmt; e.minu = t.minu; e.maxu = t.maxu; e.minv = t.minv; e.maxv = t.maxv;
        e.ta0 = t.ta0; e.ta1 = t.ta1;
    }
    e.flags = f;
    e.atst = d.atst; e.aref = d.aref; e.afail = d.afail; e.ztst = d.ztst;
    e.ba = d.ba; e.bb = d.bb; e.bc = d.bc; e.bd = d.bd; e.fix = d.fix; e.fba = d.fba; e.fogcol = d.fogcol & 0xFFFFFF;
    (void)prim;
    gsgpu_prim(e, g_clut, g_clut_hash, (int)type, g_vq, d.scx0, d.scy0, d.scx1, d.scy1);
}

// ================================================================== vertex kick
static u64 cur_prim() {
    u64 prim = R[0x00];
    if (!(R[0x1A] & 1)) prim = (prim & 7) | (R[0x1B] & ~7ull);   // PRMODECONT=0: attributes from PRMODE
    return prim;
}

static void vertex_kick(u64 xyz, bool has_fog, bool draw) {
    u64 prim = cur_prim();
    int ctx = BITS(prim, 9, 1);
    u64 ofs = R[0x18 + ctx];
    Vertex v;
    v.x = ((float)BITS(xyz, 0, 16) - (float)BITS(ofs, 0, 16)) / 16.0f;
    v.y = ((float)BITS(xyz, 16, 16) - (float)BITS(ofs, 32, 16)) / 16.0f;
    v.z = has_fog ? BITS(xyz, 32, 24) : (u32)(xyz >> 32);
    v.f = has_fog ? (int)BITS(xyz, 56, 8) : (int)g_fog;
    v.r = BITS(g_rgbaq, 0, 8); v.g = BITS(g_rgbaq, 8, 8); v.b = BITS(g_rgbaq, 16, 8); v.a = BITS(g_rgbaq, 24, 8);
    u32 qb = (u32)(g_rgbaq >> 32); memcpy(&v.q, &qb, 4);
    u32 sb = (u32)g_st_reg, tb = (u32)(g_st_reg >> 32); memcpy(&v.s, &sb, 4); memcpy(&v.t, &tb, 4);
    v.u = BITS(g_uv, 0, 14) / 16.0f; v.v = BITS(g_uv, 16, 14) / 16.0f;
    if (!std::isfinite(v.q)) v.q = 1.0f;
    if (!std::isfinite(v.s)) v.s = 0; if (!std::isfinite(v.t)) v.t = 0;

    u32 type = prim & 7;
    int need = (type == 0 || type == 7) ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : 3;
    g_vq[g_vcount++] = v;
    if (g_vcount < need) return;
    if (draw) {
        DrawEnv e = make_env(prim);
        g_st.prims_drawn++;
        if (e.skip) goto queue;
        static const bool nodraw = getenv("CT3_NODRAW") != nullptr;   // benchmarking: CPU cost without drawing
        if (nodraw) goto queue;
        if (g_gpu_on) {
            gpu_submit(e, prim, type);
            if (g_gpu_only) goto queue;
        }
        {   // invalidate decoded textures that live where this primitive draws
            int nv = (type == 0 || type == 7) ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : 3;
            float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
            for (int k = 0; k < nv; k++) { mnx = std::min(mnx, g_vq[k].x); mxx = std::max(mxx, g_vq[k].x); mny = std::min(mny, g_vq[k].y); mxy = std::max(mxy, g_vq[k].y); }
            int x0 = std::max(e.scx0, (int)std::floor(mnx)), x1 = std::min(e.scx1, (int)std::ceil(mxx));
            int y0 = std::max(e.scy0, (int)std::floor(mny)), y1 = std::min(e.scy1, (int)std::ceil(mxy));
            if (!e.zonly) mark_rect(e.fpsm, e.fbp, e.fbw, x0, y0, x1, y1, true);
            if (e.zte && !e.zmsk) mark_rect(e.zpsm, e.zbp, e.fbw, x0, y0, x1, y1, true);
        }
        static const char* hist_env = getenv("CT3_DRAWHIST");
        if (hist_env) {   // debugging: which kinds of draw cost the most pixels
            static std::map<std::string, std::pair<u64, u64>> hist;
            int n = (type == 6 || type >= 3) ? 3 : 1;
            float mnx = 1e9f, mxx = -1e9f, mny = 1e9f, mxy = -1e9f;
            for (int k = 0; k < std::min(n, g_vcount); k++) { mnx = std::min(mnx, g_vq[k].x); mxx = std::max(mxx, g_vq[k].x); mny = std::min(mny, g_vq[k].y); mxy = std::max(mxy, g_vq[k].y); }
            u64 area = (u64)std::max(0.0f, (mxx - mnx) * (mxy - mny)) / (type == 6 ? 1 : 2);
            char key[160];
            snprintf(key, sizeof key, "t%u tex%d psm%02X lin%d tfx%u abe%d(%llX) ate%d/%u date%d zte%d/%u zm%d fpsm%02X msk%d fge%d",
                     type, e.tex.on, e.tex.on ? e.tex.psm : 0, e.tex.on && e.tex.linear, e.tex.tfx, e.abe,
                     (unsigned long long)(e.abe ? (R[0x42 + BITS(prim, 9, 1)] & 0xFFFFFFFFFFull) : 0), e.ate, e.atst, e.date,
                     e.zte, e.ztst, e.zmsk, e.fpsm, e.fbmsk != 0, e.fge);
            auto& h = hist[key]; h.first++; h.second += area;
            static u32 last_dump = 0;
            if (g_frame_count >= last_dump + 300) {
                last_dump = g_frame_count;
                std::vector<std::pair<u64, std::string>> v;
                for (auto& kv : hist) v.push_back({kv.second.second, kv.first + "  draws=" + std::to_string(kv.second.first)});
                std::sort(v.rbegin(), v.rend());
                LOG("--- draw histogram (frame %u) ---", g_frame_count);
                for (size_t k = 0; k < v.size() && k < 12; k++) LOG("  %10llu px  %s", (unsigned long long)v[k].first, v[k].second.c_str());
                hist.clear();
            }
        }
        static const char* env_dbg = getenv("CT3_GSLOG");
        if (env_dbg && g_frame_count == (u32)atoi(env_dbg)) {
            u64 alpha = R[0x42 + BITS(prim, 9, 1)];
            LOG("prim t=%u tex=%d psm=%02X tbp=%u tbw=%u tw=%u th=%u tfx=%u tcc=%u fst=%d abe=%d alpha=%llX ate=%d atst=%u aref=%u afail=%u zte=%d "
                "fb=%u/%u psm%02X msk=%08X sc=%d,%d-%d,%d v0=(%.1f,%.1f) v1=(%.1f,%.1f) rgba=%d,%d,%d,%d uv0=(%.1f,%.1f) uv1=(%.1f,%.1f)",
                type, e.tex.on, e.tex.psm, e.tex.tbp, e.tex.tbw, e.tex.tw, e.tex.th, e.tex.tfx, e.tex.tcc, e.tex.fst, e.abe,
                (unsigned long long)alpha, e.ate, e.atst, e.aref, e.afail, e.zte, e.fbp, e.fbw, e.fpsm, e.fbmsk,
                e.scx0, e.scy0, e.scx1, e.scy1, g_vq[0].x, g_vq[0].y, g_vq[1].x, g_vq[1].y,
                g_vq[1].r, g_vq[1].g, g_vq[1].b, g_vq[1].a, g_vq[0].u, g_vq[0].v, g_vq[1].u, g_vq[1].v);
        }
        if (e.tex.on && !e.tex.cache) { GS_FLUSH(4); g_uncached_pending = true; }
        if (e.tex.on && g_cur_entry) {
            int nv = (type == 0 || type == 7) ? 1 : (type == 1 || type == 2 || type == 6) ? 2 : 3;
            tex_cache_prepare(*g_cur_entry, e.tex, g_vq, nv);
        }
        gs_enqueue(e, (u8)type);
    }
queue:
    switch (type) {
    case 2: g_vq[0] = g_vq[1]; g_vcount = 1; break;                       // line strip
    case 4: g_vq[0] = g_vq[1]; g_vq[1] = g_vq[2]; g_vcount = 2; break;    // triangle strip
    case 5: g_vq[1] = g_vq[2]; g_vcount = 2; break;                       // triangle fan keeps vertex 0
    default: g_vcount = 0; break;
    }
}

// ================================================================== image transfers
static void xfer_start() {
    u64 bb = R[0x50], pos = R[0x51], reg = R[0x52];
    u32 dir = BITS(R[0x53], 0, 2);
    // Transfers touch VRAM directly: wait for queued draws only if they could read the
    // destination (uncached texturing) or still write the area involved.
    if (g_uncached_pending || dir != 0 ||
        rect_draw_dirty(BITS(bb, 56, 6), BITS(bb, 32, 14), std::max(1u, BITS(bb, 48, 6)), BITS(pos, 32, 11), BITS(pos, 48, 11),
                        BITS(pos, 32, 11) + BITS(reg, 0, 12) - 1, BITS(pos, 48, 11) + BITS(reg, 32, 12) - 1))
        GS_FLUSH(5);
    if (g_xfer.active) gpu_xfer_done();     // previous transfer cut short
    if (dir == 0) {        // host -> local
        g_xfer.active = true;
        g_xfer.dbp = BITS(bb, 32, 14); g_xfer.dbw = std::max(1u, BITS(bb, 48, 6)); g_xfer.dpsm = BITS(bb, 56, 6);
        g_xfer.sx = BITS(pos, 32, 11); g_xfer.sy = BITS(pos, 48, 11);
        g_xfer.w = BITS(reg, 0, 12); g_xfer.h = BITS(reg, 32, 12);
        g_xfer.x = 0; g_xfer.y = 0;
        // With the GPU renderer the CPU copy only serves CLUT loads, which never read 4/8-bit data.
        u32 dp = g_xfer.dpsm;
        g_xfer_shadow = !g_gpu_only || !(dp == PSMT8 || dp == PSMT4 || dp == PSMT8H || dp == PSMT4HL || dp == PSMT4HH);
        if (g_gpu_on) g_xfer_px.reserve((size_t)g_xfer.w * g_xfer.h);
        static const bool xstat = getenv("CT3_XFERSTAT") != nullptr;
        if (xstat) {
            static std::map<u32, u64> px; static u64 n = 0;
            px[dp] += (u64)g_xfer.w * g_xfer.h;
            if (++n % 2000 == 0) { std::string o; for (auto& kv : px) { char t[48]; snprintf(t, sizeof t, " psm%02X:%llu", kv.first, (unsigned long long)kv.second); o += t; } LOG("transfer pixels by format:%s", o.c_str()); }
        }
        if (!g_xfer.w || !g_xfer.h) g_xfer.active = false;
        else mark_rect(g_xfer.dpsm, g_xfer.dbp, g_xfer.dbw, g_xfer.sx, g_xfer.sy, g_xfer.sx + g_xfer.w - 1, g_xfer.sy + g_xfer.h - 1);
    } else if (dir == 2) { // local -> local
        u32 sbp = BITS(bb, 0, 14), sbw = std::max(1u, BITS(bb, 16, 6)), spsm = BITS(bb, 24, 6);
        u32 dbp = BITS(bb, 32, 14), dbw = std::max(1u, BITS(bb, 48, 6)), dpsm = BITS(bb, 56, 6);
        u32 ssx = BITS(pos, 0, 11), ssy = BITS(pos, 16, 11), dsx = BITS(pos, 32, 11), dsy = BITS(pos, 48, 11);
        u32 w = BITS(reg, 0, 12), h = BITS(reg, 32, 12);
        mark_rect(dpsm, dbp, dbw, dsx, dsy, dsx + w - 1, dsy + h - 1);
        if (g_gpu_on) gsgpu_copy(spsm, sbp, sbw, ssx, ssy, dpsm, dbp, dbw, dsx, dsy, w, h);
        std::vector<u32> tmp((size_t)w * h);
        for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) tmp[y * w + x] = px_read(spsm, sbp, sbw, (ssx + x) & 2047, (ssy + y) & 2047);
        for (u32 y = 0; y < h; y++) for (u32 x = 0; x < w; x++) px_write(dpsm, dbp, dbw, (dsx + x) & 2047, (dsy + y) & 2047, tmp[y * w + x]);
    }
}

static inline void xfer_put(u32 v) {
    if (!g_xfer.active) return;
    if (g_xfer_shadow) px_write(g_xfer.dpsm, g_xfer.dbp, g_xfer.dbw, (g_xfer.sx + g_xfer.x) & 2047, (g_xfer.sy + g_xfer.y) & 2047, v);
    if (g_gpu_on) g_xfer_px.push_back(v);
    if (++g_xfer.x >= g_xfer.w) { g_xfer.x = 0; if (++g_xfer.y >= g_xfer.h) { g_xfer.active = false; gpu_xfer_done(); } }
}

void gs_image_qword(const u8* q) {
    rec_put(2, 0, q, 16);
    g_st.image_qw++;
    if (g_uncached_pending) gs_flush();   // otherwise xfer_start already waited if it had to
    if (!g_xfer.active) return;
    if (!g_xfer_shadow) {   // GPU renderer only: no CPU copy, so whole quadwords are appended at once
        u32 v[32]; int n = 0;
        switch (g_xfer.dpsm) {
        case PSMT8: case PSMT8H: for (int i = 0; i < 16; i++) v[n++] = q[i]; break;
        case PSMT4: case PSMT4HL: case PSMT4HH: for (int i = 0; i < 16; i++) { v[n++] = q[i] & 15; v[n++] = q[i] >> 4; } break;
        default: n = 0; break;
        }
        if (n) {
            u64 done = (u64)g_xfer.y * g_xfer.w + g_xfer.x, total = (u64)g_xfer.w * g_xfer.h;
            u64 take = std::min<u64>((u64)n, total - done);
            g_xfer_px.insert(g_xfer_px.end(), v, v + take);
            done += take;
            g_xfer.y = (u32)(done / g_xfer.w); g_xfer.x = (u32)(done % g_xfer.w);
            if (done >= total) { g_xfer.active = false; gpu_xfer_done(); }
            return;
        }
    }
    switch (g_xfer.dpsm) {
    case PSMCT24: case PSMZ24: {
        static u8 carry[3]; static int ncarry = 0;
        u8 buf[19]; memcpy(buf, carry, ncarry); memcpy(buf + ncarry, q, 16);
        int n = ncarry + 16, i = 0;
        for (; i + 3 <= n; i += 3) xfer_put(buf[i] | (buf[i + 1] << 8) | (buf[i + 2] << 16));
        ncarry = n - i; memcpy(carry, buf + i, ncarry);
        if (!g_xfer.active) ncarry = 0;
        break; }
    case PSMCT16: case PSMCT16S: case PSMZ16: case PSMZ16S:
        for (int i = 0; i < 8; i++) { u16 v; memcpy(&v, q + i * 2, 2); xfer_put(v); } break;
    case PSMT8: case PSMT8H: for (int i = 0; i < 16; i++) xfer_put(q[i]); break;
    case PSMT4: case PSMT4HL: case PSMT4HH: for (int i = 0; i < 16; i++) { xfer_put(q[i] & 15); xfer_put(q[i] >> 4); } break;
    default:
        if ((g_xfer.dpsm == PSMCT32 || g_xfer.dpsm == PSMZ32) && g_xfer.x + 4 <= g_xfer.w) {   // fast path: 4 whole pixels in one row
            u32 v[4]; memcpy(v, q, 16);
            u32 y = (g_xfer.sy + g_xfer.y) & 2047;
            if (g_xfer_shadow) {
                bool z = g_xfer.dpsm == PSMZ32;
                for (int i = 0; i < 4; i++) g_vram[addr32(g_xfer.dbp, g_xfer.dbw, (g_xfer.sx + g_xfer.x + i) & 2047, y, z)] = v[i];
            }
            if (g_gpu_on) g_xfer_px.insert(g_xfer_px.end(), v, v + 4);
            g_xfer.x += 4;
            if (g_xfer.x >= g_xfer.w) { g_xfer.x = 0; if (++g_xfer.y >= g_xfer.h) { g_xfer.active = false; gpu_xfer_done(); } }
            break;
        }
        for (int i = 0; i < 4; i++) { u32 v; memcpy(&v, q + i * 4, 4); xfer_put(v); } break;
    }
}

// ================================================================== register writes
void gs_signal_event(int bit);   // hw.cpp: CSR SIGNAL/FINISH + interrupt

// ---- GS stream recording / replay (renderer test bench)
static FILE* g_rec = nullptr;
static void rec_init() { if (const char* f = getenv("CT3_GSREC")) { g_rec = fopen(f, "wb"); LOG("recording GS stream to %s", f); } }
static inline void rec_put(u8 kind, u8 reg, const void* data, size_t n) {
    if (!g_rec) return;
    fputc(kind, g_rec); fputc(reg, g_rec); fwrite(data, 1, n, g_rec);
}

// Last value written to every GS register (frame captures start from this state).
static u64 g_reg_shadow[128]; static bool g_reg_valid[128];
static int g_rec_frames_left = -1;           // frames still to record (-1: use CT3_GSREC_FRAMES)
static bool g_capture_req = false, g_capture_png = false;
static std::string g_capture_name;
void gs_request_capture() { g_capture_req = true; }

// F9 frame capture: VRAM snapshot + register state + the next frames' GS stream, and a
// screenshot, written to captures/. Replay with:  ct3 --gs-replay <file> sums.txt
static void capture_start() {
    g_capture_req = false;
    if (g_rec) return;
    GS_FLUSH(7);
    std::vector<u8> vram;
    if (g_gpu_only) { if (!gsgpu_backend() || !gsgpu_backend()->read_vram(vram)) { LOG("capture: cannot read the GPU memory"); return; } }
    else vram.assign(vram8(), vram8() + (4 << 20));
#ifdef _WIN32
    CreateDirectoryA("captures", nullptr);
#else
    mkdir("captures", 0755);
#endif
    time_t t = time(nullptr); struct tm lt;
#ifdef _WIN32
    localtime_s(&lt, &t);
#else
    localtime_r(&t, &lt);
#endif
    char name[96]; strftime(name, sizeof name, "captures/ct3_capture_%Y%m%d_%H%M%S", &lt);
    g_capture_name = name;
    g_rec = fopen((g_capture_name + ".gsrec").c_str(), "wb");
    if (!g_rec) { LOG("capture: cannot write %s", name); return; }
    rec_put(4, 0, vram.data(), vram.size());
    // registers whose write has side effects (vertex kicks, transfers, signals) are not replayed
    for (u32 r = 0; r < 128; r++) {
        if (!g_reg_valid[r]) continue;
        if (r == 0x04 || r == 0x05 || r == 0x0C || r == 0x0D || r == 0x53 || r == 0x54 || r == 0x60 || r == 0x61 || r == 0x62) continue;
        rec_put(1, (u8)r, &g_reg_shadow[r], 8);
    }
    g_rec_frames_left = 4;
    g_capture_png = true;
    LOG("capture: recording %s.gsrec", name);
    void overlay_notice(const std::string&, int); overlay_notice("Frame capture saved to " + g_capture_name + ".gsrec", 4);
}

void gs_write_reg(u32 reg, u64 v) {
    reg &= 0x7F;
    g_reg_shadow[reg] = v; g_reg_valid[reg] = true;
    rec_put(1, (u8)reg, &v, 8);
    g_st.regs++;
    switch (reg) {
    case 0x00: R[0] = v; g_vcount = 0; g_st.prims++; return;              // PRIM resets the vertex queue
    case 0x01: g_rgbaq = v; return;
    case 0x02: g_st_reg = v; return;
    case 0x03: g_uv = v; return;
    case 0x04: g_st.verts++; vertex_kick(v, true, true); return;            // XYZF2
    case 0x05: g_st.verts++; vertex_kick(v, false, true); return;           // XYZ2
    case 0x0C: g_st.verts++; vertex_kick(v, true, false); return;           // XYZF3
    case 0x0D: g_st.verts++; vertex_kick(v, false, false); return;          // XYZ3
    case 0x0A: g_fog = BITS(v, 56, 8); return;
    case 0x06: case 0x07: R[reg] = v; load_clut(v); return;                 // TEX0_1/2
    case 0x16: case 0x17: {                                                 // TEX2: CLUT fields of TEX0
        u64 mask = (0x3Full << 20) | (0x7FFFFFFFull << 37);
        u32 t0 = 0x06 + (reg - 0x16);
        R[t0] = (R[t0] & ~mask) | (v & mask);
        load_clut(R[t0]); return; }
    case 0x53: R[reg] = v; xfer_start(); return;                            // TRXDIR
    case 0x54: xfer_put((u32)v); xfer_put((u32)(v >> 32)); return;          // HWREG
    case 0x60: R[reg] = v; gs_signal_event(0); return;                      // SIGNAL
    case 0x61: R[reg] = v; gs_signal_event(1); return;                      // FINISH
    }
    R[reg] = v;
}

// ================================================================== display read-out
u64 gs_priv_reg(u32 off);   // hw.cpp

static std::vector<u32> g_frame;
static int g_frame_w = 640, g_frame_h = 448;

static bool g_replaying = false;
static u64 g_cmp_frames = 0, g_cmp_bad = 0;

static GpuDisplay display_params() {
    GpuDisplay d = {};
    u64 pmode = gs_priv_reg(0x0000);
    bool en1 = pmode & 1, en2 = (pmode >> 1) & 1;
    int circ = en2 ? 2 : (en1 ? 1 : 0);
    d.off = circ == 0;
    u64 dispfb = gs_priv_reg(circ == 1 ? 0x0070 : 0x0090);
    u64 display = gs_priv_reg(circ == 1 ? 0x0080 : 0x00A0);
    d.fbp = BITS(dispfb, 0, 9) * 32; d.fbw = std::max(1u, BITS(dispfb, 9, 6)); d.psm = BITS(dispfb, 15, 5);
    d.dbx = BITS(dispfb, 32, 11); d.dby = BITS(dispfb, 43, 11);
    u32 magh = BITS(display, 23, 4), magv = BITS(display, 27, 2);
    u32 dw = BITS(display, 32, 12), dh = BITS(display, 44, 11);
    int w = (int)((dw + 1) / (magh + 1)), h = (int)((dh + 1) / (magv + 1));
    if (w < 64 || w > 1024) w = 640;
    if (h < 64 || h > 1024) h = 448;
    if (d.off) { w = g_frame_w; h = g_frame_h; }
    d.w = (u32)w; d.h = (u32)h;
    // interlaced field mode: the frame buffer holds one field (every other output line). The
    // field being shown is the one the vblank handler saw, i.e. before gs_present_frame's toggle.
    if ((gs_priv_reg(0x0020) & 3) == 3 && !d.off) d.field = ((((u32)gs_priv_reg(0x1000) >> 13) & 1) ^ 1) + 1;
    static const bool ddbg = getenv("CT3_DISPDBG") != nullptr;
    static u64 last[4];
    if (ddbg && (last[0] != pmode || last[1] != dispfb || last[2] != display || last[3] != gs_priv_reg(0x0020))) {
        last[0] = pmode; last[1] = dispfb; last[2] = display; last[3] = gs_priv_reg(0x0020);
        LOG("display: pmode=%llX smode2=%llX dispfb=%llX display=%llX -> %dx%d fbp=%X dby=%u",
            (unsigned long long)pmode, (unsigned long long)last[3], (unsigned long long)dispfb, (unsigned long long)display, w, h, d.fbp, d.dby);
    }
    // replay test bench: show a chosen frame buffer (the one the recorded frames draw into;
    // a 4-frame capture ends before the game flips to it)
    if (g_replaying) if (const char* fb = getenv("CT3_REPLAY_SHOWFB")) d.fbp = (u32)strtoul(fb, nullptr, 16);
    return d;
}

static void build_display() {
    GpuDisplay d = display_params();
    if (g_gpu_only) {
        bool need = !gsgpu_presents() || g_cfg.dump_every || g_replaying || g_capture_png;
        { TScope ts_(T_RENDER); if (need) gsgpu_frame(d, &g_frame); else gsgpu_frame(d, nullptr); }
        g_frame_w = (int)d.w * gsgpu_hd_scale(); g_frame_h = (int)d.h * gsgpu_hd_scale();
        if (need && (int)g_frame.size() != g_frame_w * g_frame_h) g_frame.assign((size_t)g_frame_w * g_frame_h, 0xFF000000u);
        return;
    }
    GS_FLUSH(7);
    int w = (int)d.w, h = (int)d.h;
    if ((int)g_frame.size() != w * h) g_frame.assign((size_t)w * h, 0);
    g_frame_w = w; g_frame_h = h;
    if (d.off) std::fill(g_frame.begin(), g_frame.end(), 0xFF000000u);
    else if (d.psm == PSMCT32 || d.psm == PSMCT24) {
        for (int y = 0; y < h; y++) {
            int fy = y;
            if (d.field) { if ((y & 1) != (int)d.field - 1) continue; fy = y >> 1; }
            u32 sy = (d.dby + fy) & 2047;
            u32* row = &g_frame[(size_t)y * w];
            for (int x = 0; x < w; x++) row[x] = g_vram[addr32(d.fbp, d.fbw, (d.dbx + x) & 2047, sy)] | 0xFF000000u;
        }
    } else {
        for (int y = 0; y < h; y++)
            for (int x = 0; x < w; x++) {
                if (d.field && (y & 1) != (int)d.field - 1) continue;
                u32 sx = (d.dbx + x) & 2047, sy = (d.dby + (d.field ? y >> 1 : y)) & 2047;
                g_frame[(size_t)y * w + x] = c16to32((u16)px_read(d.psm, d.fbp, d.fbw, sx, sy), false, 0, 0x80) | 0xFF000000u;
            }
    }
    if (g_gpu_on) {   // compare mode: the GPU path must produce (nearly) the same picture
        std::vector<u32> gf;
        gsgpu_frame(d, &gf);
        u64 bad = 0, maxd = 0;
        for (size_t i = 0; i < gf.size() && i < g_frame.size(); i++) {
            u32 a = gf[i], b = g_frame[i]; if (a == b) continue;
            u64 md = 0;
            for (int sh = 0; sh < 24; sh += 8) { int dd = std::abs((int)((a >> sh) & 255) - (int)((b >> sh) & 255)); md = std::max<u64>(md, dd); }
            if (md > 2) bad++;
            maxd = std::max(maxd, md);
        }
        g_cmp_frames++;
        if (bad) g_cmp_bad++;
        static const char* cmpdump = getenv("CT3_CMPDUMP");
        if (bad > 0 && (bad > 50 || getenv("CT3_CMPVERBOSE"))) LOG("compare frame %u: %llu pixels differ (max %llu)", g_frame_count, (unsigned long long)bad, (unsigned long long)maxd);
        if (cmpdump && bad > 50) {
            static int dumped = 0;
            if (dumped++ < 20) {
                void png_write(const char* path, const u32* rgba, int w, int h);
                char nm[256];
                snprintf(nm, sizeof nm, "%s/cmp_%06u_sw.png", cmpdump, g_frame_count); png_write(nm, g_frame.data(), w, h);
                snprintf(nm, sizeof nm, "%s/cmp_%06u_gpu.png", cmpdump, g_frame_count); png_write(nm, gf.data(), w, h);
            }
        }
    }
}

void platform_present(const u32* rgba, int w, int h);   // platform.cpp
void frame_dump(const u32* rgba, int w, int h);          // platform.cpp

void gs_frame_end() {
    if (g_rec) {   // frame marker + display registers
        u64 regs[5] = {gs_priv_reg(0x0000), gs_priv_reg(0x0070), gs_priv_reg(0x0080), gs_priv_reg(0x0090), gs_priv_reg(0x00A0)};
        rec_put(3, 0, regs, sizeof regs);
        if (g_rec_frames_left < 0) g_rec_frames_left = getenv("CT3_GSREC_FRAMES") ? atoi(getenv("CT3_GSREC_FRAMES")) : 600;
        if (--g_rec_frames_left <= 0) { fclose(g_rec); g_rec = nullptr; g_rec_frames_left = -1; LOG("GS recording finished"); }
    }
    {   // testing aid: CT3_CAPTURE_AT=<vblank> takes a frame capture without a keyboard
        static const char* at = getenv("CT3_CAPTURE_AT");
        if (at && g_frame_count == (u32)atoi(at)) g_capture_req = true;
        static const char* atg = getenv("CT3_CAPTURE_GAMEFRAME");   // same, by game frame (comma list)
        extern u64 g_game_frames;
        static u64 last_gf = 0;
        if (atg && g_game_frames != last_gf) {
            last_gf = g_game_frames;
            for (const char* q = atg; *q;) { if (strtoull(q, (char**)&q, 10) == g_game_frames) g_capture_req = true; if (*q == ',') q++; else break; }
        }
    }
    if (g_capture_req) capture_start();
    if ((g_frame_count % 600) == 0) { void sampler_dump(); sampler_dump(); if (getenv("CT3_SPINLOG")) { void spin_dump(); spin_dump(); } }
    build_display();
    if (g_capture_png && !g_frame.empty()) {      // the screenshot that goes with a frame capture
        g_capture_png = false;
        void png_write(const char*, const u32*, int, int);
        png_write((g_capture_name + ".png").c_str(), g_frame.data(), g_frame_w, g_frame_h);
    }
    platform_present(g_frame.data(), g_frame_w, g_frame_h);
    frame_dump(g_frame.data(), g_frame_w, g_frame_h);
    {   // game frame rate (main-loop iterations per wall-clock second), printed every 5 s
        extern u64 g_game_frames; static u64 last_frames = 0, last_us = 0;
        u64 now = rt_time_us();
        if (now - last_us >= 5000000) {
            extern u64 g_flush_count; static u64 last_fl = 0;
            if (last_us) LOG("game speed: %.1f fps  (renderer syncs/s: %.0f, game frame %llu)", (g_game_frames - last_frames) * 1e6 / (double)(now - last_us),
                             (g_flush_count - last_fl) * 1e6 / (double)(now - last_us), (unsigned long long)g_game_frames);
            last_fl = g_flush_count;
            // watchdog: the game loop has not advanced for a while -> report what it waits on
            static int stuck = 0;
            stuck = (g_game_frames == last_frames && last_us) ? stuck + 1 : 0;
            if (stuck == 3) {
                LOG("=== watchdog: game loop not advancing ===");
                void kernel_dump_threads(); kernel_dump_threads();
                void spin_dump(); spin_dump();
                void mfifo_debug(const char*); mfifo_debug("watchdog");
                void kernel_debug_state(); kernel_debug_state();
#if defined(__linux__)
                {   // native call chain of the stuck code (resolve with addr2line -f -C -e ct3)
                    void* bt[48]; int n = backtrace(bt, 48);
                    Dl_info di; dladdr((void*)&build_display, &di);
                    std::string s; for (int i = 0; i < n; i++) { char b[24]; snprintf(b, sizeof b, " 0x%lx", (unsigned long)((uintptr_t)bt[i] - (uintptr_t)di.dli_fbase)); s += b; }
                    LOG("  backtrace:%s", s.c_str());
                }
#endif
            }
            last_frames = g_game_frames; last_us = now;
        }
    }
    if (g_cfg.trace_dma && (g_frame_count % 60) == 0) {
        LOG("frame %u: +%llu GIF packets, +%llu prims drawn, +%llu verts, +%llu image qwords",
            g_frame_count,
            (unsigned long long)(g_st.packets - g_last.packets),
            (unsigned long long)(g_st.prims_drawn - g_last.prims_drawn),
            (unsigned long long)(g_st.verts - g_last.verts),
            (unsigned long long)(g_st.image_qw - g_last.image_qw));
        g_last = g_st;
        if ((g_frame_count % 600) == 0) { void kernel_dump_threads(); kernel_dump_threads(); void vif_debug_dump(); vif_debug_dump();
                                           void prof_dump(const char*); prof_dump("last 10 s"); }
    }
}

GsStats gs_stats() { return g_st; }

static struct GsInit { GsInit() { build_tables(); build_offset_tables(); rec_init(); g_frame.assign(640 * 448, 0xFF000000u); } } g_gs_init;

// Called once at start-up, after the window exists (the D3D11 backend draws into it).
void gs_init_renderer() {
    gsgpu_init();
    g_gpu_on = gsgpu_enabled();
    g_gpu_only = g_gpu_on && g_gpu_mode != GPU_COMPARE;
    if (!g_gpu_only) gs_start_threads();
}

// Replays a recorded GS stream and writes a checksum of every displayed frame (plus optional
// PNG dumps). Used to verify renderer changes (threads, GPU backend) against each other.
void hw_set_gs_priv(u32 off, u64 v);
void frame_dump(const u32* rgba, int w, int h);
int gs_replay(const char* path, const char* sums_out) {
    void sampler_init(); void sampler_dump(); sampler_init();
    g_replaying = true;
    FILE* f = fopen(path, "rb"); if (!f) { LOG("cannot open %s", path); return 1; }
    FILE* out = fopen(sums_out, "w");
    int frame = 0;
    for (;;) {
        int kind = fgetc(f); if (kind == EOF) break;
        int reg = fgetc(f);
        if (kind == 1) { u64 v; if (fread(&v, 8, 1, f) != 1) break; gs_write_reg((u32)reg, v); }
        else if (kind == 2) { u8 q[16]; if (fread(q, 16, 1, f) != 1) break; gs_image_qword(q); }
        else if (kind == 4) {                     // VRAM snapshot (frame capture)
            std::vector<u8> v(4 << 20);
            if (fread(v.data(), 1, v.size(), f) != v.size()) break;
            GS_FLUSH(7);
            memcpy(vram8(), v.data(), v.size());
            for (int p = 0; p < 512; p++) g_page_gen[p] = ++g_gen;
            if (g_gpu_on && gsgpu_backend()) gsgpu_backend()->write_vram(v.data());
        }
        else if (kind == 3) {
            u64 r[5]; if (fread(r, sizeof r, 1, f) != 1) break;
            hw_set_gs_priv(0x0000, r[0]); hw_set_gs_priv(0x0070, r[1]); hw_set_gs_priv(0x0080, r[2]);
            hw_set_gs_priv(0x0090, r[3]); hw_set_gs_priv(0x00A0, r[4]);
            build_display();
            u64 h = 1469598103934665603ull;
            for (u32 px : g_frame) { h ^= px; h *= 1099511628211ull; }
            if (out) fprintf(out, "%d %016llx\n", frame, (unsigned long long)h);
            g_frame_count = frame;
            frame_dump(g_frame.data(), g_frame_w, g_frame_h);
            frame++;
            static int limit = getenv("CT3_REPLAY_FRAMES") ? atoi(getenv("CT3_REPLAY_FRAMES")) : 0;
            if (limit && frame >= limit) break;
        } else { LOG("bad record kind %d", kind); break; }
    }
    if (out) fclose(out);
    fclose(f);
    LOG("replayed %d frames", frame);
    if (g_gpu_on && !g_gpu_only) LOG("compare: %llu of %llu frames differ noticeably", (unsigned long long)g_cmp_bad, (unsigned long long)g_cmp_frames);
#ifndef _WIN32
    { timespec ts; clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts); LOG("main thread cpu %.1f s", ts.tv_sec + ts.tv_nsec * 1e-9); }
#endif
    LOG("flushes: clut %llu settle %llu evict %llu uncached %llu xfer %llu display %llu", (unsigned long long)g_flush_why[1], (unsigned long long)g_flush_why[2],
        (unsigned long long)g_flush_why[3], (unsigned long long)g_flush_why[4], (unsigned long long)g_flush_why[5], (unsigned long long)g_flush_why[7]);
    LOG("texture cache: %llu hits, %llu stale re-decodes, %llu new decodes, %llu texels decoded",
        (unsigned long long)g_tc_hits, (unsigned long long)g_tc_stale, (unsigned long long)g_tc_new, (unsigned long long)g_tc_texels);
    sampler_dump();
    return 0;
}
