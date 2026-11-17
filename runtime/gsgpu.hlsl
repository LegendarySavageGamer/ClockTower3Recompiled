// Direct3D 11 compute shaders for the GS renderer (compiled at run time with D3DCompile,
// target cs_5_0). The rasteriser core is in gsgpu_shared.hlsli.

// Internal resolution: set per frame by the host (dynamic resolution), so one compiled shader
// serves every scale.
cbuffer HdCB : register(b1) { uint cb_hd_s, cb_hd_ss, cb_hd_old_s, cb_hd_old_ss; };
#define HD_S cb_hd_s
#define HD_SS cb_hd_ss
RWByteAddressBuffer g_vram : register(u0);       // GS local memory: 4 MB x HD_SS sub-samples
RWByteAddressBuffer g_tmp : register(u1);        // scratch for local->local copies
RWTexture2D<float4> g_out : register(u2);        // display picture
RWByteAddressBuffer g_vram_old : register(u3);   // cs_rescale: GS memory at the previous scale

#define FN
#define INOUT(T) inout T
#define FLOORF floor
#define LOOP [loop]
#define CEILF ceil
static uint g_sub = 0u;                          // this thread's current sub-sample
#define G_SUB g_sub
#define VRAM_LD(i) g_vram.Load(((i) * HD_SS + g_sub) << 2)
#define VRAM_ST(i, v) g_vram.Store(((i) * HD_SS + g_sub) << 2, (v))
#define VRAM_AND(i, m) g_vram.InterlockedAnd(((i) * HD_SS + g_sub) << 2, (m))
#define VRAM_OR(i, m) g_vram.InterlockedOr(((i) * HD_SS + g_sub) << 2, (m))

#define OFFTAB(i) g_offtab[i]
#define PAL(i) g_pal[i]
#define PRIM(i) g_prims[i]
#define ENV(i) g_envs[i]
#define REP(i) g_reps[i]
#define REPTEX(i) g_reptex[i]
#define GSGPU_TYPES_ONLY
#include "gsgpu_shared.hlsli"
#undef GSGPU_TYPES_ONLY
StructuredBuffer<uint> g_offtab : register(t0);
StructuredBuffer<uint> g_pal : register(t1);
StructuredBuffer<GpuPrim> g_prims : register(t2);
StructuredBuffer<GpuEnv> g_envs : register(t3);
StructuredBuffer<GpuTile> g_tiles : register(t4);
StructuredBuffer<uint> g_bins : register(t5);
StructuredBuffer<uint> g_xdata : register(t6);
StructuredBuffer<GpuRep> g_reps : register(t8);     // HD replacement textures (t7: presentation)
StructuredBuffer<uint> g_reptex : register(t9);
#include "gsgpu_shared.hlsli"


cbuffer OpCB : register(b0) {
    uint cb_a, cb_b, cb_c, cb_d;     // meaning depends on the shader, see below
    uint cb_e, cb_f, cb_g, cb_h;
    uint cb_i, cb_j, cb_k, cb_l;
};

// cs_raster: one 16x16 thread group per tile and sub-sample (HD_SS groups per tile at internal
// resolution: every sub-sample has its own memory, so they run in parallel; each keeps the
// primitive order). cb_a = first tile of this batch, cb_b = groups per dispatch row (the
// groups are spread over two dimensions: at most 65535 each), cb_c = number of groups.
[numthreads(16, 16, 1)]
void cs_raster(uint3 gid : SV_GroupID, uint3 lt : SV_GroupThreadID) {
    uint g = gid.x + gid.y * cb_b;
    if (g >= cb_c) return;
    GpuTile t = g_tiles[cb_a + g / HD_SS];
    uint k = g % HD_SS;
    int x = (int)(t.x * 16u + lt.x) * (int)HD_S + (int)(k % HD_S), y = (int)(t.y * 16u + lt.y) * (int)HD_S + (int)(k / HD_S);
    [loop] for (uint i = 0u; i < t.count; i++) g_raster_pixel(g_bins[t.first + i], x, y);
}

// cs_xfer: host->local transfer. cb_a = dpsm, cb_b = dbp, cb_c = dbw, cb_d = sx, cb_e = sy,
// cb_f = w, cb_g = pixel count, cb_h = offset of the pixel data in g_xdata.
[numthreads(64, 1, 1)]
void cs_xfer(uint3 id : SV_DispatchThreadID) {
    uint i = id.x + id.y * 64u * 1024u;
    if (i >= cb_g) return;
    g_xfer_pixel(cb_a, cb_b, cb_c, cb_d, cb_e, cb_f, i, g_xdata[cb_h + i]);
}

// cs_copy_read / cs_copy_write: local->local transfer through g_tmp, one sub-sample plane per
// dispatch. cb_a = psm, cb_b = bp, cb_c = bw, cb_d = x, cb_e = y, cb_f = w, cb_g = pixel count,
// cb_h = sub-sample.
[numthreads(64, 1, 1)]
void cs_copy_read(uint3 id : SV_DispatchThreadID) {
    uint i = id.x + id.y * 64u * 1024u;
    if (i >= cb_g) return;
    g_sub = cb_h;
    uint x = (cb_d + i % cb_f) & 2047u, y = (cb_e + i / cb_f) & 2047u;
    g_tmp.Store(i << 2, g_px_read(cb_a, cb_b, cb_c, x, y));
}
[numthreads(64, 1, 1)]
void cs_copy_write(uint3 id : SV_DispatchThreadID) {
    uint i = id.x + id.y * 64u * 1024u;
    if (i >= cb_g) return;
    g_sub = cb_h;
    uint x = (cb_d + i % cb_f) & 2047u, y = (cb_e + i / cb_f) & 2047u;
    g_px_write(cb_a, cb_b, cb_c, x, y, g_tmp.Load(i << 2));
}

// cs_rescale: GS memory from cb_hd_old_s to cb_hd_s sub-samples per side (dynamic resolution);
// each new sub-sample takes the old one covering the same spot. One thread per new word.
[numthreads(64, 1, 1)]
void cs_rescale(uint3 id : SV_DispatchThreadID) {
    uint i = id.x + id.y * 64u * 1024u;
    if (i >= (1u << 20) * HD_SS) return;
    uint w = i / HD_SS, k = i % HD_SS;
    uint sx = (k % HD_S) * cb_hd_old_s / HD_S, sy = (k / HD_S) * cb_hd_old_s / HD_S;
    g_vram.Store(i << 2, g_vram_old.Load((w * cb_hd_old_ss + sy * cb_hd_old_s + sx) << 2));
}

// cs_display: cb_a = fbp, cb_b = fbw, cb_c = psm, cb_d = dbx, cb_e = dby, cb_f = w, cb_g = h
// (of the picture at internal resolution), cb_h = 1 if the display is off (black),
// cb_i = field (0 frame mode, 1 even lines, 2 odd lines).
[numthreads(8, 8, 1)]
void cs_display(uint3 id : SV_DispatchThreadID) {
    if (id.x >= cb_f || id.y >= cb_g) return;
    uint y = id.y / HD_S, sy = y;
    if (cb_i != 0u) { if ((y & 1u) != cb_i - 1u) return; sy = y >> 1; }   // field mode: weave
    g_sub = (id.y % HD_S) * HD_S + id.x % HD_S;
    uint c = cb_h != 0u ? 0xFF000000u : g_display_pixel(cb_a, cb_b, cb_c, cb_d, cb_e, id.x / HD_S, sy);
    g_out[id.xy] = float4((float)(c & 255u), (float)((c >> 8) & 255u), (float)((c >> 16) & 255u), 255.0f) / 255.0f;
}

// Presentation: a full-screen triangle that samples the display picture (letterboxed by the
// viewport set on the CPU side).
Texture2D<float4> g_pic : register(t7);
SamplerState g_smp : register(s0);
struct VsOut { float4 pos : SV_Position; float2 uv : TEXCOORD0; };
VsOut vs_present(uint vid : SV_VertexID) {
    VsOut o;
    float2 uv = float2((vid << 1) & 2, vid & 2);
    o.uv = uv;
    o.pos = float4(uv * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f), 0.0f, 1.0f);
    return o;
}
float4 ps_present(VsOut i) : SV_Target { return g_pic.Sample(g_smp, i.uv); }
