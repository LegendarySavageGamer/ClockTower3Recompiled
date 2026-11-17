// GPU GS renderer: CPU-side batch builder and backends (see gsgpu.cpp).
#pragma once
#include "runtime.h"
#include <vector>

// Shared record layouts (also used by the HLSL code).
typedef u32 uint;
#define GSGPU_TYPES_ONLY
#include "gsgpu_shared.hlsli"
#undef GSGPU_TYPES_ONLY

struct GsVertex { float x, y; u32 z; int r, g, b, a; float s, t, q; float u, v; int f; };

enum GpuOpKind : u32 { OP_RASTER = 1, OP_XFER = 2, OP_COPY = 3 };
struct GpuOp { u32 kind; u32 p[12]; };

struct GpuFrameData {
    std::vector<GpuEnv> envs;
    std::vector<GpuPrim> prims;
    std::vector<u32> pal;
    std::vector<GpuTile> tiles;
    std::vector<u32> bins;
    std::vector<u32> xdata;
    std::vector<GpuOp> ops;
    std::vector<GpuRep> reps;          // HD replacement textures used this frame (texels: hdtex_texels)
    void clear() { envs.clear(); prims.clear(); pal.clear(); tiles.clear(); bins.clear(); xdata.clear(); ops.clear(); reps.clear(); }
};

// field: 0 = frame mode; 1/2 = interlaced field mode (SMODE2.FFMD): only the even/odd output
// lines are refreshed, from frame buffer line y/2 (the other field's lines are kept: weave).
struct GpuDisplay { u32 fbp, fbw, psm, dbx, dby, w, h; bool off; u32 field = 0; };

class GpuBackend {
public:
    virtual ~GpuBackend() {}
    virtual const char* name() const = 0;
    virtual void run(const GpuFrameData& f) = 0;
    // Show the display picture; if readback is given, also copy it there (w*h RGBA).
    virtual void display(const GpuDisplay& d, std::vector<u32>* readback) = 0;
    virtual void set_vsync(bool) {}
    // Presentation options (PC settings): image filter 0 sharp / 1 smooth, scaling 0 fit 4:3 /
    // 1 integer multiples.
    virtual void set_present(bool vsync, int filter, int scaling) { set_vsync(vsync); (void)filter; (void)scaling; }
    // Sharpening of the presented picture: 0 off .. 3 high (contrast-adaptive, after scaling).
    virtual void set_sharpen(int level) { (void)level; }
    // Render resolution chosen in PC SETTINGS (1..4), applied at once.
    virtual void set_render_scale(int s) { (void)s; }
    // Exclusive fullscreen at w x h @ num/den Hz (0 = desktop mode); false when it failed.
    virtual bool set_fullscreen(bool exclusive, int w, int h, int num, int den) { (void)w; (void)h; (void)num; (void)den; return !exclusive; }
    virtual void focus_changed(bool active) { (void)active; }
    // Draws the last picture again (with the current overlay); used while the game is paused.
    virtual void represent() {}
    // GPU time of the most recent measured frame in ms, < 0 if unknown.
    virtual double last_gpu_ms() const { return -1; }
    // Whole GS memory (4 MB) for frame captures / replays.
    virtual bool read_vram(std::vector<u8>& out) { (void)out; return false; }
    virtual void write_vram(const u8* data) { (void)data; }
};

// Renderer selection: CT3_RENDERER = software | gpu-emu | compare | d3d11 (Windows default).
enum GsGpuMode { GPU_OFF = 0, GPU_EMU = 1, GPU_COMPARE = 2, GPU_D3D11 = 3 };
extern int g_gpu_mode;
void gsgpu_init();                       // picks the mode and creates the backend
// HD texture packs (hdtex.cpp)
#include <unordered_map>
void hdtex_upload(u32 psm, u32 bp, u32 bw, u32 sx, u32 sy, u32 w, u32 count, const u32* px);
void hdtex_page_written(u16 page);
u32 hdtex_lookup(const GpuEnv& e, const u32* clut, std::vector<GpuRep>& frame_reps, std::unordered_map<int, u32>& frame_index);
const std::vector<u32>& hdtex_texels();     // all loaded replacement texels (grows, never shrinks)
int gsgpu_hd_scale();                     // internal resolution multiplier (1 = PS2 resolution)
void gsgpu_set_hd_scale(int s);          // before gsgpu_init creates the backend
void gsgpu_set_texture_filter(int mode); // 0 as the game asks, 1 bilinear for 3D geometry (any time)
bool gsgpu_enabled();                    // primitives go to the GPU renderer
bool gsgpu_presents();                   // the backend shows frames itself (no GDI present)
GpuBackend* gsgpu_backend();             // nullptr when the software renderer is used

// Called by gs.cpp
void gsgpu_prim(const GpuEnv& env, const u32* clut, u64 clut_hash, int type, const GsVertex* v,
                int scx0, int scy0, int scx1, int scy1);
void gsgpu_xfer(u32 dpsm, u32 dbp, u32 dbw, u32 sx, u32 sy, u32 w, u32 count, const u32* pixels);
void gsgpu_copy(u32 spsm, u32 sbp, u32 sbw, u32 ssx, u32 ssy, u32 dpsm, u32 dbp, u32 dbw, u32 dsx, u32 dsy, u32 w, u32 h);
// End of frame: executes everything queued and shows the picture. With readback, the
// picture is also returned (gpu-emu / compare / replay checksums).
void gsgpu_frame(const GpuDisplay& d, std::vector<u32>* readback);

GpuBackend* gsgpu_make_emu();
GpuBackend* gsgpu_make_d3d11();          // nullptr if unavailable
void gsgpu_offtab_build(std::vector<u32>& out);
