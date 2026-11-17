// HD texture packs for the GPU renderer: dumping (developers) and replacement (players).
//
// A texture is identified by what the game uploaded: the pixels of the host->local transfer
// that filled the texture's base pointer, plus (for 4/8-bit textures) the palette colours in
// use. Names are <data hash>.png, or <data hash>_<palette hash>.png when the colours matter.
//
//   dump:     CT3_TEXDUMP=1 (or --dump-textures). Every texture is written once, the first
//             time it is drawn, to textures/dump/ (PS2 alpha 0..128 is stored as 0..255).
//   replace:  textures/replace/<name>.png, an exact 1x, 2x, 3x ... multiple of the original
//             size. <data hash>_<palette hash>.png wins over <data hash>.png (the latter is
//             used with every palette). The GPU renderer samples it at its own resolution.
//
// Only uploads at the texture's base pointer are recognised (Clock Tower 3 uploads its
// texture sheets as one rectangle). A texture the game draws into, or that another upload
// overwrites, is no longer matched and is drawn from GS memory as usual.
#include "gsgpu.h"
#include <unordered_map>
#include <unordered_set>
#include <string>
#include <vector>
#include <cstring>
#include <cstdlib>
#include <cstdio>
#include <algorithm>
#include <filesystem>

bool png_read(const std::string& path, std::vector<uint32_t>& rgba, int& w, int& h);   // png_read.cpp
void png_write(const char* path, const u32* rgba, int w, int h);                        // platform.cpp

namespace {
struct Upload {
    u32 psm, bp, bw, sx, sy, w, h;
    u64 hash, sig;
    std::vector<u16> pages;
    std::vector<u32> px;               // kept only while dumping
};
std::unordered_map<u32, Upload> g_up;  // by base pointer
u32 g_page_gen[512];
bool g_dump = false, g_replace = true, g_inited = false;
std::string g_dump_dir = "textures/dump", g_rep_dir = "textures/replace";
std::unordered_set<std::string> g_dumped;
std::unordered_map<std::string, int> g_rep_index;   // file name -> replacement index (-1: none)
std::vector<GpuRep> g_reps;
std::vector<u32> g_texels;
u64 g_stat_loaded = 0, g_stat_dumps = 0;

u64 fnv(const void* d, size_t n, u64 h = 1469598103934665603ull) {
    const u8* p = (const u8*)d; for (size_t i = 0; i < n; i++) { h ^= p[i]; h *= 1099511628211ull; } return h;
}
bool indexed(u32 psm) { return psm == G_PSMT8 || psm == G_PSMT8H || psm == G_PSMT4 || psm == G_PSMT4HL || psm == G_PSMT4HH; }
bool is4(u32 psm) { return psm == G_PSMT4 || psm == G_PSMT4HL || psm == G_PSMT4HH; }

void page_span(u32 psm, u32 bp, u32 bw, u32 x0, u32 y0, u32 x1, u32 y1, std::vector<u16>& out) {
    u32 pw = 64, ph = 32, st = std::max(1u, bw);
    if (psm == G_PSMCT16 || psm == G_PSMCT16S || psm == G_PSMZ16 || psm == G_PSMZ16S) ph = 64;
    else if (psm == G_PSMT8) { pw = 128; ph = 64; st = std::max(1u, bw >> 1); }
    else if (psm == G_PSMT4) { pw = 128; ph = 128; st = std::max(1u, bw >> 1); }
    x1 = std::min(2047u, x1); y1 = std::min(2047u, y1);
    for (u32 py = y0 / ph; py <= y1 / ph; py++)
        for (u32 px = x0 / pw; px <= x1 / pw; px++) out.push_back((u16)(((bp >> 5) + px + py * st) & 511));
}
u64 signature(const std::vector<u16>& pages) { u64 s = 0; for (u16 p : pages) s = s * 31 + g_page_gen[p]; return s; }

void init() {
    if (g_inited) return;
    g_inited = true;
    const char* d = getenv("CT3_TEXDUMP");
    g_dump = d && *d && strcmp(d, "0") != 0;
    if (const char* r = getenv("CT3_TEXREPLACE")) g_replace = strcmp(r, "0") != 0;
    if (const char* p = getenv("CT3_TEXDIR")) { g_dump_dir = std::string(p) + "/dump"; g_rep_dir = std::string(p) + "/replace"; }
    std::error_code ec;
    if (g_replace && !std::filesystem::is_directory(g_rep_dir, ec)) g_replace = false;   // no pack installed
    if (g_dump) { std::filesystem::create_directories(g_dump_dir, ec); LOG("textures: dumping to %s", g_dump_dir.c_str()); }
    if (g_replace) LOG("textures: HD replacements from %s", g_rep_dir.c_str());
}

u32 c16to32(u32 c, bool aem, u32 ta0, u32 ta1) {
    u32 r = (c & 0x1F) << 3, g = ((c >> 5) & 0x1F) << 3, b = ((c >> 10) & 0x1F) << 3;
    u32 a = (c & 0x8000) ? ta1 : ((aem && (c & 0x7FFF) == 0) ? 0 : ta0);
    return r | (g << 8) | (b << 16) | (a << 24);
}
// PS2 colour (alpha 0..128) <-> PNG colour (alpha 0..255)
u32 to_png(u32 c) { u32 a = c >> 24; a = a >= 128 ? 255 : a * 2; return (c & 0xFFFFFFu) | (a << 24); }
u32 from_png(u32 c) { u32 a = c >> 24; a = (a + 1) / 2; return (c & 0xFFFFFFu) | (a << 24); }

// The texture's colours (what a dump shows), as PS2 colours.
void decode(const Upload& u, const GpuEnv& e, const u32* clut, std::vector<u32>& out) {
    out.resize((size_t)u.w * u.h);
    bool aem = (e.flags & EF_AEM) != 0;
    for (size_t i = 0; i < out.size(); i++) {
        u32 v = u.px[i];
        switch (u.psm) {
        case G_PSMCT32: out[i] = v; break;
        case G_PSMCT24: out[i] = (v & 0xFFFFFF) | ((aem && (v & 0xFFFFFF) == 0) ? 0 : (e.ta0 << 24)); break;
        case G_PSMCT16: case G_PSMCT16S: out[i] = c16to32(v & 0xFFFF, aem, e.ta0, e.ta1); break;
        case G_PSMT8: case G_PSMT8H: out[i] = clut ? clut[v & 255] : 0; break;
        default: out[i] = clut ? clut[((e.csa & 15) * 16 + (v & 15)) & 255] : 0; break;
        }
    }
}

int load(const std::string& name, const Upload& u) {
    auto it = g_rep_index.find(name);
    if (it != g_rep_index.end()) return it->second;
    int idx = -1;
    std::string path = g_rep_dir + "/" + name + ".png";
    std::error_code ec;
    if (std::filesystem::exists(path, ec)) {
        std::vector<u32> px; int w = 0, h = 0;
        if (!png_read(path, px, w, h)) LOG("textures: cannot read %s", path.c_str());
        else if (w % (int)u.w || h % (int)u.h || w / (int)u.w != h / (int)u.h || w / (int)u.w < 1 || w / (int)u.w > 16)
            LOG("textures: %s is %dx%d, not a whole multiple of the original %ux%u - ignored", path.c_str(), w, h, u.w, u.h);
        else {
            GpuRep r = {};
            r.off = (u32)g_texels.size(); r.w = (u32)w; r.h = (u32)h; r.k = (u32)(w / (int)u.w);
            r.sx = u.sx; r.sy = u.sy; r.uw = u.w; r.uh = u.h;
            for (u32 c : px) g_texels.push_back(from_png(c));
            idx = (int)g_reps.size(); g_reps.push_back(r);
            g_stat_loaded++;
            LOG("textures: loaded %s (%dx%d, %ux)", name.c_str(), w, h, r.k);
        }
    }
    g_rep_index[name] = idx;
    return idx;
}
} // namespace

// host->local transfer (gsgpu_xfer)
void hdtex_upload(u32 psm, u32 bp, u32 bw, u32 sx, u32 sy, u32 w, u32 count, const u32* px) {
    init();
    if (!g_dump && !g_replace) return;
    u32 h = (count + w - 1) / w;
    std::vector<u16> pages; page_span(psm, bp, bw, sx, sy, sx + w - 1, sy + h - 1, pages);
    for (u16 p : pages) g_page_gen[p]++;
    if (count != w * h) { g_up.erase(bp); return; }
    Upload& u = g_up[bp];
    u.psm = psm; u.bp = bp; u.bw = bw; u.sx = sx; u.sy = sy; u.w = w; u.h = h;
    u.hash = fnv(px, (size_t)count * 4, fnv(&psm, 4, fnv(&w, 4)));
    u.pages = pages; u.sig = signature(pages);
    if (g_dump) u.px.assign(px, px + count); else u.px.clear();
}
// The GPU renderer draws into (or copies onto) this page: textures there are no longer the upload.
void hdtex_page_written(u16 page) { g_page_gen[page & 511]++; }

// Replacement for the texture of a primitive: index + 1 into the frame's GpuRep table, or 0.
// Also dumps the texture the first time it is used.
u32 hdtex_lookup(const GpuEnv& e, const u32* clut, std::vector<GpuRep>& frame_reps, std::unordered_map<int, u32>& frame_index) {
    if (!g_inited) init();
    if (!(g_dump || g_replace) || !(e.flags & EF_TEX)) return 0;
    auto it = g_up.find(e.tbp);
    if (it == g_up.end()) return 0;
    Upload& u = it->second;
    if (u.psm != e.tpsm || u.bw != e.tbw || signature(u.pages) != u.sig) return 0;
    char data[24], full[48];
    snprintf(data, sizeof data, "%016llx", (unsigned long long)u.hash);
    std::string name = data;
    if (indexed(u.psm) && clut) {
        u64 ph = is4(u.psm) ? fnv(clut + ((e.csa & 15) * 16), 64) : fnv(clut, 1024);
        snprintf(full, sizeof full, "%s_%016llx", data, (unsigned long long)ph);
        name = full;
    }
    if (g_dump && !u.px.empty() && g_dumped.insert(name).second) {
        std::string path = g_dump_dir + "/" + name + ".png";
        std::error_code ec;
        if (!std::filesystem::exists(path, ec)) {
            std::vector<u32> c; decode(u, e, clut, c);
            for (u32& v : c) v = to_png(v);
            png_write(path.c_str(), c.data(), (int)u.w, (int)u.h);
            g_stat_dumps++;
            if (g_stat_dumps <= 20 || g_stat_dumps % 100 == 0) LOG("textures: dumped %s (%ux%u, %u textures so far)", name.c_str(), u.w, u.h, (unsigned)g_stat_dumps);
        }
    }
    if (!g_replace) return 0;
    int idx = load(name, u);
    if (idx < 0 && name.size() > 16) idx = load(name.substr(0, 16), u);   // any palette
    if (idx < 0) return 0;
    auto f = frame_index.find(idx);
    if (f != frame_index.end()) return f->second;
    frame_reps.push_back(g_reps[idx]);
    u32 r = (u32)frame_reps.size();
    frame_index[idx] = r;
    return r;
}

const std::vector<u32>& hdtex_texels() { return g_texels; }
