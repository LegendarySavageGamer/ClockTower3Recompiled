// GPU GS renderer, CPU side.
//
// Primitives are converted into fixed records (GpuPrim + GpuEnv), binned into 16x16-pixel
// tiles and grouped into ordered "operations": raster batches, host->local transfers and
// local->local copies. A raster batch is drawn by one thread group per tile, each walking
// its primitives in submission order, so the result matches drawing sequentially. A batch is
// closed whenever ordering across tiles could matter: a primitive samples a texture that the
// batch has drawn into, draws over a texture the batch has sampled, or writes memory that
// the batch wrote with a different frame/Z buffer layout.
//
// Backends: the reference executor below runs the shared rasteriser (gsgpu_shared.hlsli) in
// C++; gsgpu_d3d11.cpp runs the same code as Direct3D 11 compute shaders.
#include "gsgpu.h"
#include <cmath>
#include <cstring>
#include <cstdlib>
#include <algorithm>
#include <unordered_map>

int g_gpu_mode = GPU_OFF;
// Internal resolution multiplier (1 = PS2 resolution). Read once at start-up from
// CT3_HD_SCALE / settings; the backends size their memory from it.
static int g_hd_scale = 1;
int gsgpu_hd_scale() { return g_hd_scale; }
void gsgpu_set_hd_scale(int s) { g_hd_scale = std::max(1, std::min(4, s)); }
// Pages (8 KB) whose current contents were drawn by the GPU renderer, i.e. hold real detail
// in their sub-samples at internal resolution. Uploads replace a page with PS2-resolution
// data; textures read from drawn pages are sampled at internal resolution (EF_HDTEX).
static u8 g_page_hd[512];
static bool g_force_bilinear = false;
static std::unordered_map<int, u32> g_rep_frame;   // replacement -> index + 1 in g_fd.reps
void gsgpu_set_texture_filter(int mode) { g_force_bilinear = mode == 1; }
GpuBackend* gsgpu_make_null();
static GpuBackend* g_backend = nullptr;
static GpuFrameData g_fd;

// ------------------------------------------------------------------ batch state
static const int TILE = 16, TILES_X = 2048 / TILE;
static std::vector<std::pair<u32, u32>> g_bin_entries;   // (tile, prim) in submission order
static u32 g_batch_written[512];      // per 8 KB page: 0 = untouched, else layout id + 1
static u8 g_batch_read[512];          // pages sampled as textures by this batch
static std::vector<u16> g_touched;    // pages to clear when the batch ends
static std::vector<u64> g_layouts;    // frame/Z layout keys used in this batch
static std::unordered_map<u64, u32> g_env_index;   // env dedup within the frame
static std::unordered_map<u64, u32> g_pal_index;   // palette dedup within the frame
static u64 g_stat_batches = 0, g_stat_prims = 0, g_stat_frames = 0;

static void close_batch() {
    if (g_bin_entries.empty()) return;
    // stable counting sort by tile keeps primitive order within each tile; only the range of
    // tiles actually touched is scanned
    u32 tmin = ~0u, tmax = 0;
    for (auto& e : g_bin_entries) { tmin = std::min(tmin, e.first); tmax = std::max(tmax, e.first); }
    static std::vector<u32> count(TILES_X * TILES_X + 1);
    std::fill(count.begin() + tmin, count.begin() + tmax + 2, 0);
    for (auto& e : g_bin_entries) count[e.first + 1]++;
    for (u32 i = tmin + 1; i <= tmax + 1; i++) count[i] += count[i - 1];
    size_t base = g_fd.bins.size();
    g_fd.bins.resize(base + g_bin_entries.size());
    static std::vector<u32> pos(TILES_X * TILES_X);
    for (u32 t = tmin; t <= tmax; t++) pos[t] = count[t];
    for (auto& e : g_bin_entries) g_fd.bins[base + pos[e.first]++] = e.second;
    GpuOp op = {}; op.kind = OP_RASTER; op.p[0] = (u32)g_fd.tiles.size();
    for (u32 t = tmin; t <= tmax; t++) {
        u32 n = count[t + 1] - count[t];
        if (!n) continue;
        GpuTile gt; gt.x = t % TILES_X; gt.y = t / TILES_X; gt.first = (u32)base + count[t]; gt.count = n;
        g_fd.tiles.push_back(gt);
    }
    op.p[1] = (u32)g_fd.tiles.size() - op.p[0];
    g_fd.ops.push_back(op);
    g_bin_entries.clear();
    for (u16 p : g_touched) { g_batch_written[p] = 0; g_batch_read[p] = 0; }
    g_touched.clear();
    g_layouts.clear();
    g_stat_batches++;
}

static void page_dims(u32 psm, u32 bw, u32* pw, u32* ph, u32* stride) {
    switch (psm) {
    case G_PSMCT16: case G_PSMCT16S: case G_PSMZ16: case G_PSMZ16S: *pw = 64; *ph = 64; *stride = bw; break;
    case G_PSMT8: *pw = 128; *ph = 64; *stride = std::max(1u, bw >> 1); break;
    case G_PSMT4: *pw = 128; *ph = 128; *stride = std::max(1u, bw >> 1); break;
    default: *pw = 64; *ph = 32; *stride = bw; break;
    }
}
template <typename F> static void for_pages(u32 psm, u32 bp, u32 bw, int x0, int y0, int x1, int y1, F f) {
    if (x1 < x0 || y1 < y0) return;
    u32 pw, ph, st; page_dims(psm, std::max(1u, bw), &pw, &ph, &st);
    x0 = std::max(0, x0); y0 = std::max(0, y0); x1 = std::min(2047, x1); y1 = std::min(2047, y1);
    for (u32 py = (u32)y0 / ph; py <= (u32)y1 / ph; py++)
        for (u32 px = (u32)x0 / pw; px <= (u32)x1 / pw; px++)
            f((u16)(((bp >> 5) + px + py * st) & 511));
}

static u32 layout_id(const GpuEnv& e) {
    u64 key = (u64)e.fbp | ((u64)e.fbw << 14) | ((u64)e.fpsm << 20) | ((u64)e.zbp << 26) | ((u64)(e.zpsm & 15) << 40);
    for (size_t i = 0; i < g_layouts.size(); i++) if (g_layouts[i] == key) return (u32)i + 1;
    g_layouts.push_back(key);
    return (u32)g_layouts.size();
}

// Order this primitive against the open batch; closes the batch when needed.
static void batch_hazards(const GpuEnv& e, int x0, int y0, int x1, int y1) {
    bool tex = (e.flags & EF_TEX) != 0;
    bool fbw = (e.flags & EF_ZONLY) == 0, zacc = (e.flags & EF_ZTE) != 0;
    int tw = 1 << e.tw, th = 1 << e.th;
    if (e.wms >= 2) tw = std::max(tw, (int)e.maxu + 1);
    if (e.wmt >= 2) th = std::max(th, (int)e.maxv + 1);
    for (int pass = 0; pass < 2; pass++) {
        bool conflict = false;
        u32 lid = layout_id(e);
        if (tex) for_pages(e.tpsm, e.tbp, e.tbw, 0, 0, tw - 1, th - 1, [&](u16 p) { if (g_batch_written[p]) conflict = true; });
        auto chk = [&](u16 p) { if (g_batch_read[p] || (g_batch_written[p] && g_batch_written[p] != lid)) conflict = true; };
        if (fbw) for_pages(e.fpsm, e.fbp, e.fbw, x0, y0, x1, y1, chk);
        if (zacc) for_pages(e.zpsm, e.zbp, e.fbw, x0, y0, x1, y1, chk);
        if (!conflict || pass == 1) {
            auto mark_w = [&](u16 p) { if (!g_batch_written[p] && !g_batch_read[p]) g_touched.push_back(p); g_batch_written[p] = lid; g_page_hd[p] = 1; hdtex_page_written(p); };
            if (fbw) for_pages(e.fpsm, e.fbp, e.fbw, x0, y0, x1, y1, mark_w);
            if (zacc) for_pages(e.zpsm, e.zbp, e.fbw, x0, y0, x1, y1, mark_w);
            if (tex) for_pages(e.tpsm, e.tbp, e.tbw, 0, 0, tw - 1, th - 1, [&](u16 p) {
                if (!g_batch_written[p] && !g_batch_read[p]) g_touched.push_back(p); g_batch_read[p] = 1; });
            return;
        }
        close_batch();
    }
}

static u32 env_index(const GpuEnv& e) {
    u64 h = 1469598103934665603ull;
    const u32* w = (const u32*)&e;
    for (size_t i = 0; i < sizeof(GpuEnv) / 4; i++) { h ^= w[i]; h *= 1099511628211ull; }
    auto it = g_env_index.find(h);
    if (it != g_env_index.end() && memcmp(&g_fd.envs[it->second], &e, sizeof e) == 0) return it->second;
    u32 idx = (u32)g_fd.envs.size();
    g_fd.envs.push_back(e);
    g_env_index[h] = idx;
    return idx;
}

static u32 pal_offset(const u32* clut, u64 hash) {
    auto it = g_pal_index.find(hash);
    if (it != g_pal_index.end() && memcmp(&g_fd.pal[it->second], clut, 1024) == 0) return it->second;
    u32 off = (u32)g_fd.pal.size();
    g_fd.pal.insert(g_fd.pal.end(), clut, clut + 256);
    g_pal_index[hash] = off;
    return off;
}

static void add_prim(const GpuPrim& p) {
    u32 idx = (u32)g_fd.prims.size();
    g_fd.prims.push_back(p);
    for (int ty = p.y0 / TILE; ty <= p.y1 / TILE; ty++)
        for (int tx = p.x0 / TILE; tx <= p.x1 / TILE; tx++)
            g_bin_entries.push_back({(u32)(ty * TILES_X + tx), idx});
    g_stat_prims++;
}

static inline void tex_coords(const GpuEnv& e, const GsVertex& v, float& tu, float& tv) {
    if (e.flags & EF_FST) { tu = v.u; tv = v.v; }
    else { float iq = (v.q != 0.0f) ? 1.0f / v.q : 1.0f; tu = v.s * iq * (float)(1 << e.tw); tv = v.t * iq * (float)(1 << e.th); }
}

static GpuPrim blank_prim(u32 env) {
    GpuPrim p; memset(&p, 0, sizeof p);
    p.env = env;
    return p;
}

// A point, or one pixel of a line: a 1x1 sprite with constant attributes.
static void emit_point(const GpuEnv& e, u32 env, int x, int y, u32 z, int r, int g, int b, int a, float tu, float tv, int fog,
                       int scx0, int scy0, int scx1, int scy1) {
    if (x < scx0 || x > scx1 || y < scy0 || y > scy1) return;
    GpuPrim p = blank_prim(env);
    p.type = PT_SPRITE; p.x0 = p.x1 = x; p.y0 = p.y1 = y;
    p.f0[0] = (float)x; p.f0[1] = (float)y; p.f0[2] = (float)(x + 1); p.f0[3] = (float)(y + 1);
    p.flatcol = (u32)(r & 255) | ((u32)(g & 255) << 8) | ((u32)(b & 255) << 16) | ((u32)(a & 255) << 24);
    p.f0[4] = tu; p.f0[5] = tv; p.f0[7] = (float)fog; p.z0 = z;
    batch_hazards(e, x, y, x, y);
    add_prim(p);
}

// Was any page of the texture drawn (not uploaded)? Uploaded data sits identically in every
// sub-sample, so sampling a mixed texture at internal resolution reads its uploaded parts
// exactly as at 1x (nearest) and its drawn parts with their full detail.
static bool texture_is_hd(const GpuEnv& e) {
    if (g_hd_scale <= 1 || !(e.flags & EF_TEX)) return false;
    int tw = 1 << e.tw, th = 1 << e.th;
    if (e.wms >= 2) tw = std::max(tw, (int)e.maxu + 1);
    if (e.wmt >= 2) th = std::max(th, (int)e.maxv + 1);
    bool any = false;
    for_pages(e.tpsm, e.tbp, e.tbw, 0, 0, tw - 1, th - 1, [&](u16 p) { if (g_page_hd[p]) any = true; });
    return any;
}

void gsgpu_prim(const GpuEnv& env_in, const u32* clut, u64 clut_hash, int type, const GsVertex* v,
                int scx0, int scy0, int scx1, int scy1) {
    GpuEnv e = env_in;
    if (texture_is_hd(e)) e.flags |= EF_HDTEX;
    if (e.flags & EF_TEX) e.rep = hdtex_lookup(e, clut, g_fd.reps, g_rep_frame);   // HD texture pack
    bool clutfmt = e.tpsm == G_PSMT8 || e.tpsm == G_PSMT8H || e.tpsm == G_PSMT4 || e.tpsm == G_PSMT4HL || e.tpsm == G_PSMT4HH;
    e.pal = ((e.flags & EF_TEX) && clutfmt) ? pal_offset(clut, clut_hash) : 0;
    switch (type) {
    case 0: case 7: {     // point
        const GsVertex& pt = v[0];
        float tu = 0, tv = 0; if (e.flags & EF_TEX) tex_coords(e, pt, tu, tv);
        emit_point(e, env_index(e), (int)pt.x, (int)pt.y, pt.z, pt.r, pt.g, pt.b, pt.a, tu, tv, pt.f, scx0, scy0, scx1, scy1);
        return; }
    case 1: case 2: {     // line: same stepping as the software renderer, one point per step
        const GsVertex &a = v[0], &b = v[1];
        u32 ei = env_index(e);
        bool iip = (e.flags & EF_IIP) != 0;
        float dx = b.x - a.x, dy = b.y - a.y;
        int steps = (int)std::max(std::fabs(dx), std::fabs(dy));
        if (steps <= 0) steps = 1;
        float au = 0, av = 0, bu = 0, bv = 0;
        if (e.flags & EF_TEX) { tex_coords(e, a, au, av); tex_coords(e, b, bu, bv); }
        for (int i = 0; i < steps; i++) {
            float k = (float)i / steps;
            int x = (int)(a.x + dx * k), y = (int)(a.y + dy * k);
            int r = iip ? (int)(a.r + (b.r - a.r) * k) : b.r, g = iip ? (int)(a.g + (b.g - a.g) * k) : b.g;
            int bb = iip ? (int)(a.b + (b.b - a.b) * k) : b.b, al = iip ? (int)(a.a + (b.a - a.a) * k) : b.a;
            u32 z = (u32)(a.z + ((double)b.z - a.z) * k);
            emit_point(e, ei, x, y, z, r, g, bb, al, au + (bu - au) * k, av + (bv - av) * k, b.f, scx0, scy0, scx1, scy1);
        }
        return; }
    case 6: {             // sprite
        const GsVertex &a = v[0], &b = v[1];
        float x0 = std::min(a.x, b.x), x1 = std::max(a.x, b.x), y0 = std::min(a.y, b.y), y1 = std::max(a.y, b.y);
        int ix0 = std::max((int)std::ceil(x0 - 0.5f), scx0), ix1 = std::min((int)std::ceil(x1 - 0.5f) - 1, scx1);
        int iy0 = std::max((int)std::ceil(y0 - 0.5f), scy0), iy1 = std::min((int)std::ceil(y1 - 0.5f) - 1, scy1);
        if (ix0 > ix1 || iy0 > iy1) return;
        float au = 0, av = 0, bu = 0, bv = 0;
        if (e.flags & EF_TEX) { tex_coords(e, a, au, av); tex_coords(e, b, bu, bv); }
        float dx = b.x - a.x, dy = b.y - a.y;
        float du = dx != 0 ? (bu - au) / dx : 0, dv = dy != 0 ? (bv - av) / dy : 0;
        // bilinear filtering of a 1:1 texel-aligned copy is exactly the nearest texel
        if ((e.flags & EF_TEX) && (e.flags & EF_LINEAR) && std::fabs(du - 1.0f) < 1e-4f && std::fabs(dv - 1.0f) < 1e-4f) {
            float fu = au + ((ix0 + 0.5f) - a.x) * du - 0.5f, fv = av + ((iy0 + 0.5f) - a.y) * dv - 0.5f;
            if (std::fabs(fu - std::round(fu)) < 0.01f && std::fabs(fv - std::round(fv)) < 0.01f) e.flags &= ~EF_LINEAR;
        }
        if (g_hd_scale > 1) {
            // at internal resolution a sample can be covered in a pixel whose centre is not:
            // widen the box to every pixel the sprite touches (the shader tests each sample)
            ix0 = std::max((int)std::floor(x0), scx0); ix1 = std::min((int)std::ceil(x1) - 1, scx1);
            iy0 = std::max((int)std::floor(y0), scy0); iy1 = std::min((int)std::ceil(y1) - 1, scy1);
            if (ix0 > ix1 || iy0 > iy1) return;
        }
        GpuPrim p = blank_prim(env_index(e));
        p.type = PT_SPRITE; p.x0 = ix0; p.x1 = ix1; p.y0 = iy0; p.y1 = iy1;
        p.f0[0] = x0; p.f0[1] = y0; p.f0[2] = x1; p.f0[3] = y1;
        p.flatcol = (u32)b.r | ((u32)b.g << 8) | ((u32)b.b << 16) | ((u32)b.a << 24);
        p.ax = a.x; p.ay = a.y;
        p.f0[4] = au; p.f0[5] = av; p.fdx[4] = du; p.fdy[5] = dv;
        p.f0[7] = (float)b.f; p.z0 = b.z;
        batch_hazards(e, ix0, iy0, ix1, iy1);
        add_prim(p);
        return; }
    default: break;       // triangles
    }
    // PC setting "Texture Filtering": smooth (bilinear) texturing for 3D geometry. Sprites
    // (HUD, menus, fonts, full-screen effects) keep the game's own filtering.
    if (g_force_bilinear && (e.flags & EF_TEX)) e.flags |= EF_LINEAR;
    const GsVertex& v2 = v[2];
    double area = (double)(v[1].x - v[0].x) * (v[2].y - v[0].y) - (double)(v[2].x - v[0].x) * (v[1].y - v[0].y);
    if (area == 0 || !std::isfinite(area)) return;
    const GsVertex* pv[3] = {&v[0], &v[1], &v[2]};
    if (area < 0) { std::swap(pv[1], pv[2]); area = -area; }
    const GsVertex &A = *pv[0], &B = *pv[1], &C = *pv[2];
    float mnx = std::min({A.x, B.x, C.x}), mxx = std::max({A.x, B.x, C.x});
    float mny = std::min({A.y, B.y, C.y}), mxy = std::max({A.y, B.y, C.y});
    int bx0 = std::max((int)std::floor(mnx), scx0), bx1 = std::min((int)std::ceil(mxx), scx1);
    int by0 = std::max((int)std::floor(mny), scy0), by1 = std::min((int)std::ceil(mxy), scy1);
    if (bx0 > bx1 || by0 > by1) return;
    GpuPrim p = blank_prim(env_index(e));
    p.type = PT_TRIANGLE; p.x0 = bx0; p.y0 = by0; p.x1 = bx1; p.y1 = by1;
    p.ox = (int)std::floor(mnx); p.oy = (int)std::floor(mny);
    auto sub = [](float c, int o) { return (int)std::lround((double)c * 16.0) - o * 16; };
    p.vx0 = sub(A.x, p.ox); p.vy0 = sub(A.y, p.oy); p.vx1 = sub(B.x, p.ox); p.vy1 = sub(B.y, p.oy);
    p.vx2 = sub(C.x, p.ox); p.vy2 = sub(C.y, p.oy);
    int ext = std::max(std::max({p.vx0, p.vx1, p.vx2}), std::max({p.vy0, p.vy1, p.vy2}));
    // edges are evaluated in 1/(16 * scale) pixel units: keep the products inside 32 bits
    int lim = 22000 / g_hd_scale;
    if (ext > lim || (bx1 - p.ox) * 16 > lim || (by1 - p.oy) * 16 > lim) p.flags |= PF_BIG;
    auto tl = [](int ax, int ay, int bx_, int by_) { int dx = bx_ - ax, dy = by_ - ay; return dy < 0 || (dy == 0 && dx > 0); };
    if (tl(p.vx1, p.vy1, p.vx2, p.vy2)) p.flags |= PF_TL0;   // B->C
    if (tl(p.vx2, p.vy2, p.vx0, p.vy0)) p.flags |= PF_TL1;   // C->A
    if (tl(p.vx0, p.vy0, p.vx1, p.vy1)) p.flags |= PF_TL2;   // A->B
    p.flatcol = (u32)v2.r | ((u32)v2.g << 8) | ((u32)v2.b << 16) | ((u32)v2.a << 24);
    // attribute planes at A, as the software renderer computes them
    double bxd = B.x - A.x, byd = B.y - A.y, cxd = C.x - A.x, cyd = C.y - A.y, inv = 1.0 / area;
    auto plane = [&](double fa, double fb, double fc, float& f0, float& fdx, float& fdy) {
        f0 = (float)fa;
        fdx = (float)(((fb - fa) * cyd - (fc - fa) * byd) * inv);
        fdy = (float)(((fc - fa) * bxd - (fb - fa) * cxd) * inv);
    };
    plane(A.r, B.r, C.r, p.f0[0], p.fdx[0], p.fdy[0]);
    plane(A.g, B.g, C.g, p.f0[1], p.fdx[1], p.fdy[1]);
    plane(A.b, B.b, C.b, p.f0[2], p.fdx[2], p.fdy[2]);
    plane(A.a, B.a, C.a, p.f0[3], p.fdx[3], p.fdy[3]);
    if (e.flags & EF_TEX) {
        if (e.flags & EF_FST) {
            plane(A.u, B.u, C.u, p.f0[4], p.fdx[4], p.fdy[4]);
            plane(A.v, B.v, C.v, p.f0[5], p.fdx[5], p.fdy[5]);
        } else {
            plane(A.s, B.s, C.s, p.f0[4], p.fdx[4], p.fdy[4]);
            plane(A.t, B.t, C.t, p.f0[5], p.fdx[5], p.fdy[5]);
            plane(A.q, B.q, C.q, p.f0[6], p.fdx[6], p.fdy[6]);
        }
    }
    plane(A.f, B.f, C.f, p.f0[7], p.fdx[7], p.fdy[7]);
    float zf0; plane((double)A.z, (double)B.z, (double)C.z, zf0, p.zdx, p.zdy);
    p.z0 = A.z;
    p.ax = A.x; p.ay = A.y;
    batch_hazards(e, bx0, by0, bx1, by1);
    add_prim(p);
}

void gsgpu_xfer(u32 dpsm, u32 dbp, u32 dbw, u32 sx, u32 sy, u32 w, u32 count, const u32* pixels) {
    if (!w || !count) return;
    close_batch();
    for_pages(dpsm, dbp, dbw, (int)sx, (int)sy, (int)(sx + w - 1), (int)(sy + (count + w - 1) / w - 1), [](u16 p) { g_page_hd[p] = 0; });
    hdtex_upload(dpsm, dbp, dbw, sx, sy, w, count, pixels);
    GpuOp op = {}; op.kind = OP_XFER;
    op.p[0] = dpsm; op.p[1] = dbp; op.p[2] = dbw; op.p[3] = sx; op.p[4] = sy; op.p[5] = w; op.p[6] = count;
    op.p[7] = (u32)g_fd.xdata.size();
    g_fd.xdata.insert(g_fd.xdata.end(), pixels, pixels + count);
    g_fd.ops.push_back(op);
}

void gsgpu_copy(u32 spsm, u32 sbp, u32 sbw, u32 ssx, u32 ssy, u32 dpsm, u32 dbp, u32 dbw, u32 dsx, u32 dsy, u32 w, u32 h) {
    if (!w || !h) return;
    close_batch();
    {   // the copy carries the source's resolution along
        bool hd = false;
        for_pages(spsm, sbp, sbw, (int)ssx, (int)ssy, (int)(ssx + w - 1), (int)(ssy + h - 1), [&](u16 p) { if (g_page_hd[p]) hd = true; });
        for_pages(dpsm, dbp, dbw, (int)dsx, (int)dsy, (int)(dsx + w - 1), (int)(dsy + h - 1), [&](u16 p) { g_page_hd[p] = hd ? 1 : 0; hdtex_page_written(p); });
    }
    GpuOp op = {}; op.kind = OP_COPY;
    op.p[0] = spsm; op.p[1] = sbp; op.p[2] = sbw; op.p[3] = ssx; op.p[4] = ssy;
    op.p[5] = dpsm; op.p[6] = dbp; op.p[7] = dbw; op.p[8] = dsx; op.p[9] = dsy; op.p[10] = w; op.p[11] = h;
    g_fd.ops.push_back(op);
}

void gsgpu_frame(const GpuDisplay& d, std::vector<u32>* readback) {
    close_batch();
    if (g_backend) {
        g_backend->run(g_fd);
        g_backend->display(d, readback);
    }
    g_fd.clear();
    g_env_index.clear();
    g_pal_index.clear();
    g_rep_frame.clear();
    if ((++g_stat_frames % 600) == 0)
        LOG("gpu renderer (%s): %.1f batches, %.0f primitives per frame", g_backend ? g_backend->name() : "-",
            g_stat_batches / 600.0, g_stat_prims / 600.0);
    if ((g_stat_frames % 600) == 0) { g_stat_batches = 0; g_stat_prims = 0; }
}

bool gsgpu_enabled() { return g_gpu_mode != GPU_OFF && g_backend; }
bool gsgpu_presents() { return g_gpu_mode == GPU_D3D11 && g_backend; }
GpuBackend* gsgpu_backend() { return g_backend; }

void gsgpu_init() {
    const char* r = getenv("CT3_RENDERER");
    std::string m = r ? r : "";
    if (m.empty()) {
#ifdef _WIN32
        m = "d3d11";
#else
        m = "software";
#endif
    }
    LOG("renderer requested: %s%s", m.c_str(), r ? " (set by --renderer / CT3_RENDERER)" : " (default)");
    if (const char* hs = getenv("CT3_HD_SCALE")) gsgpu_set_hd_scale(atoi(hs));
    if (const char* tf = getenv("CT3_TEXFILTER")) gsgpu_set_texture_filter(atoi(tf));
    if (g_hd_scale > 1) LOG("renderer: internal resolution %dx", g_hd_scale);
    if (m == "gpu-emu") { g_gpu_mode = GPU_EMU; g_backend = gsgpu_make_emu(); }
    else if (m == "null") { g_gpu_mode = GPU_EMU; g_backend = gsgpu_make_null(); }
    else if (m == "compare") { g_gpu_mode = GPU_COMPARE; g_backend = gsgpu_make_emu(); }
    else if (m == "d3d11") {
        int want = g_hd_scale;
        g_backend = gsgpu_make_d3d11();          // starts at the chosen scale, can change to 1..4 later
        if (g_backend) gsgpu_set_hd_scale(4);    // primitives are prepared for any scale up to 4x
        (void)want;
        if (!g_backend && g_hd_scale > 1) {        // e.g. not enough video memory: retry at 1x
            LOG("renderer: Direct3D 11 at %dx internal resolution failed, retrying at 1x", g_hd_scale);
            gsgpu_set_hd_scale(1);
            g_backend = gsgpu_make_d3d11();
        }
        if (g_backend) g_gpu_mode = GPU_D3D11;
        else LOG("renderer: Direct3D 11 is not available, using the software renderer");
    }
    if (g_backend) LOG("renderer: %s", g_backend->name());
    else LOG("renderer: software (CPU)");
}

// ------------------------------------------------------------------ reference executor
namespace emu {
static u32* g_vram = nullptr;
static u32 g_s = 1, g_ss = 1;   // internal resolution and sub-samples per word
static u32 g_sub = 0;
static std::vector<u32> g_offtab;
static const GpuFrameData* g_cur = nullptr;
#define FN static inline
#define INOUT(T) T&
#define FLOORF std::floor
#define LOOP
#define CEILF std::ceil
#define HD_S g_s
#define G_SUB g_sub
#define VRAM_LD(i) g_vram[(size_t)(i) * g_ss + g_sub]
#define VRAM_ST(i, v) (g_vram[(size_t)(i) * g_ss + g_sub] = (v))
#define VRAM_AND(i, m) (g_vram[(size_t)(i) * g_ss + g_sub] &= (m))
#define VRAM_OR(i, m) (g_vram[(size_t)(i) * g_ss + g_sub] |= (m))
#define OFFTAB(i) g_offtab[(i)]
#define PAL(i) g_cur->pal[(i)]
#define PRIM(i) g_cur->prims[(i)]
#define ENV(i) g_cur->envs[(i)]
#define REP(i) g_cur->reps[(i)]
#define REPTEX(i) hdtex_texels()[(i)]
#include "gsgpu_shared.hlsli"
#undef FN
#undef INOUT
}

class EmuBackend : public GpuBackend {
public:
    EmuBackend() {
        emu::g_s = (u32)gsgpu_hd_scale(); emu::g_ss = emu::g_s * emu::g_s;
        emu::g_vram = new u32[(size_t)1024 * 1024 * emu::g_ss]();
        gsgpu_offtab_build(emu::g_offtab);
    }
    const char* name() const override { return "GPU reference executor (C++)"; }
    // GS memory as the PS2 sees it: the first sub-sample of every word
    bool read_vram(std::vector<u8>& out) override {
        out.resize(4 << 20);
        u32* o = (u32*)out.data();
        for (size_t i = 0; i < 1024 * 1024; i++) o[i] = emu::g_vram[i * emu::g_ss];
        return true;
    }
    void write_vram(const u8* data) override {
        const u32* d = (const u32*)data;
        for (size_t i = 0; i < 1024 * 1024; i++) for (u32 k = 0; k < emu::g_ss; k++) emu::g_vram[i * emu::g_ss + k] = d[i];
    }
    void run(const GpuFrameData& f) override {
        emu::g_cur = &f;
        std::vector<u32> tmp;
        for (const GpuOp& op : f.ops) {
            switch (op.kind) {
            case OP_RASTER:
                for (u32 t = op.p[0]; t < op.p[0] + op.p[1]; t++) {
                    const GpuTile& gt = f.tiles[t];
                    for (u32 i = 0; i < gt.count; i++) {
                        u32 pi = f.bins[gt.first + i];
                        const GpuPrim& p = f.prims[pi];
                        int x0 = std::max((int)gt.x * 16, p.x0), x1 = std::min((int)gt.x * 16 + 15, p.x1);
                        int y0 = std::max((int)gt.y * 16, p.y0), y1 = std::min((int)gt.y * 16 + 15, p.y1);
                        int S = (int)emu::g_s;
                        for (int y = y0 * S; y < (y1 + 1) * S; y++)
                            for (int x = x0 * S; x < (x1 + 1) * S; x++) emu::g_raster_pixel(pi, x, y);
                    }
                }
                break;
            case OP_XFER:
                for (u32 i = 0; i < op.p[6]; i++)
                    emu::g_xfer_pixel(op.p[0], op.p[1], op.p[2], op.p[3], op.p[4], op.p[5], i, f.xdata[op.p[7] + i]);
                break;
            case OP_COPY: {
                u32 w = op.p[10], h = op.p[11];
                tmp.resize((size_t)w * h);
                for (emu::g_sub = 0; emu::g_sub < emu::g_ss; emu::g_sub++) {     // each sub-sample plane
                    for (u32 i = 0; i < w * h; i++)
                        tmp[i] = emu::g_px_read(op.p[0], op.p[1], op.p[2], (op.p[3] + i % w) & 2047, (op.p[4] + i / w) & 2047);
                    for (u32 i = 0; i < w * h; i++)
                        emu::g_px_write(op.p[5], op.p[6], op.p[7], (op.p[8] + i % w) & 2047, (op.p[9] + i / w) & 2047, tmp[i]);
                }
                emu::g_sub = 0;
                break; }
            }
        }
        emu::g_cur = nullptr;
    }
    void display(const GpuDisplay& d, std::vector<u32>* readback) override {
        if (!readback) return;
        // the picture at internal resolution: (w * S) x (h * S)
        u32 S = emu::g_s, W = d.w * S, H = d.h * S;
        readback->resize((size_t)W * H);
        for (u32 Y = 0; Y < H; Y++) {
            u32 y = Y / S, ky = Y % S, sy = y;
            if (d.field) { if ((y & 1) != d.field - 1) continue; sy = y >> 1; }
            for (u32 X = 0; X < W; X++) {
                emu::g_sub = ky * S + X % S;
                (*readback)[(size_t)Y * W + X] = d.off ? 0xFF000000u : emu::g_display_pixel(d.fbp, d.fbw, d.psm, d.dbx, d.dby, X / S, sy);
            }
        }
        emu::g_sub = 0;
    }
};

GpuBackend* gsgpu_make_emu() { return new EmuBackend(); }

// Does no drawing at all: measures the CPU-side cost of the GPU path (CT3_RENDERER=null).
class NullBackend : public GpuBackend {
public:
    const char* name() const override { return "null (no drawing)"; }
    void run(const GpuFrameData&) override {}
    void display(const GpuDisplay& d, std::vector<u32>* rb) override { if (rb) rb->assign((size_t)d.w * d.h, 0xFF000000u); }
};
GpuBackend* gsgpu_make_null() { return new NullBackend(); }
#ifndef _WIN32
GpuBackend* gsgpu_make_d3d11() { return nullptr; }
#endif
