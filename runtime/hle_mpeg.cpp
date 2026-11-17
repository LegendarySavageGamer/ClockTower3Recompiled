// Movie playback: replacement for the picture-decoding half of Sony's libmpeg.
//
// The game's movie player is left untouched: it reads the movie from disc, demuxes it with
// libmpeg's own sceMpegDemuxPssRing (video into a ring buffer, audio to the sound driver) and
// feeds the ring to the IPU through DMA channel 4. Here the IPU's input is collected and
// decoded by our MPEG-2 decoder (mpeg2.cpp); sceMpegGetPicture returns pictures in the IPU's
// RGB32 macroblock layout, calling the game's no-data / timestamp callbacks just like libmpeg.
#include "runtime.h"
#include "recomp_funcs.h"
#include "mpeg2.h"
#include <map>
#include <deque>
#include <memory>
#include <cstring>
#include <thread>
#include <chrono>

#define ARG(n) ((u32)c->r[4 + (n)].ud[0])
#define RET(v) (c->r[2].ud[0] = S32((u32)(v)))
#define HLE(name) void hle_##name(Ctx* c)

namespace {
struct Chunk { u64 off; u32 addr, len; };   // where pushed bitstream bytes came from in EE memory
struct MpegCtx {
    Mpeg2Decoder dec;
    std::deque<Chunk> chunks;
    u32 cb[8] = {}, cbdata[8] = {};
    int ni = -1, np = -1, nb = -1;
    u32 frames = 0;
    bool ended = false;
};
std::map<u32, std::unique_ptr<MpegCtx>> g_ctx;
MpegCtx* g_ipu_target = nullptr;      // receives what DMA channel 4 sends to the IPU
std::vector<u32> g_rgb;
u64 g_stat_frames = 0;

MpegCtx* get(u32 mp) {
    auto& p = g_ctx[mp];
    if (!p) p.reset(new MpegCtx());
    return p.get();
}

// Calls a guest callback cb(mp, cbdata, anyData) with a scratch cbdata block on the stack.
u32 call_cb(Ctx* c, u32 fn, u32 mp, u32 any, int type, u64* pts_out = nullptr) {
    Ctx saved = *c;
    u32 sp = ((u32)c->r[29].ud[0] - 0x200) & ~15u;
    u32 cbd = sp + 0x100;
    for (int i = 0; i < 32; i++) wr32(cbd + i * 4, 0);
    wr32(cbd, (u32)type);
    wr64(cbd + 8, ~0ull); wr64(cbd + 16, ~0ull);
    c->r[4].ud[0] = S32(mp); c->r[5].ud[0] = S32(cbd); c->r[6].ud[0] = S32(any);
    c->r[29].ud[0] = S32(sp);
    rt_call(c, fn);
    u32 r = (u32)c->r[2].ud[0];
    if (pts_out) *pts_out = rd64(cbd + 8);
    *c = saved;
    return r;
}
} // namespace

// DMA channel 4 (to IPU): the movie bitstream.
void ipu_input(const u8* data, u32 qwc) {
    if (!g_ipu_target) return;
    MpegCtx* m = g_ipu_target;
    static const bool idbg = getenv("CT3_IPUDBG") != nullptr;
    if (idbg) LOG("ipu: %u bytes from %08X (total %llu)", qwc * 16, (u32)(data - g_ram), (unsigned long long)m->dec.total_pushed());
    if (data >= g_ram && data < g_ram + 0x02000000) {
        m->chunks.push_back({m->dec.total_pushed(), (u32)(data - g_ram), qwc * 16});
        while (m->chunks.size() > 4096) m->chunks.pop_front();
    }
    m->dec.push(data, (size_t)qwc * 16);
}
u32 hw_ipu_read_position(u32 addr);
// EE address the IPU would be reading when it reaches stream offset `off`.
static u32 stream_addr(MpegCtx* m, u64 off) {
    for (auto it = m->chunks.rbegin(); it != m->chunks.rend(); ++it)
        if (off >= it->off) return it->addr + (u32)std::min<u64>(off - it->off, it->len);
    return 0;
}

HLE(sceMpegCreate) {
    u32 mp = ARG(0);
    sceMpegCreate_01818960_orig(c);
    g_ctx[mp].reset(new MpegCtx());
    g_ipu_target = g_ctx[mp].get();
    wr32(mp + 0, 0); wr32(mp + 4, 0); wr32(mp + 8, 0);
    LOG("movie: decoder created");
}
HLE(sceMpegDelete) {
    u32 mp = ARG(0);
    if (g_ctx.count(mp) && g_ipu_target == g_ctx[mp].get()) g_ipu_target = nullptr;
    g_ctx.erase(mp);
    sceMpegDelete_01818B68_orig(c);
}
HLE(sceMpegAddCallback) {
    u32 mp = ARG(0), type = ARG(1);
    if (type < 8) { MpegCtx* m = get(mp); m->cb[type] = ARG(2); m->cbdata[type] = ARG(3); }
    sceMpegAddCallback_01818D78_orig(c);
}
HLE(sceMpegReset) {
    u32 mp = ARG(0);
    MpegCtx* m = get(mp);
    m->dec.reset(); m->chunks.clear(); m->ended = false; m->frames = 0;
    wr32(mp + 8, 0);
    RET(0);
}
HLE(sceMpegClearRefBuff) { get(ARG(0))->dec.drop_pending(); RET(0); }
HLE(sceMpegIsRefBuffEmpty) { RET(get(ARG(0))->dec.has_pending() ? 0 : 1); }
// The stream has ended once the player's flush (sequence end code) is decoded and the last
// reference picture has been shown.
HLE(sceMpegIsEnd) { MpegCtx* m = get(ARG(0)); RET((m->ended || m->dec.finished()) && !m->dec.has_pending() ? 1 : 0); }
HLE(sceMpegSetDecodeMode) { MpegCtx* m = get(ARG(0)); m->ni = (int)ARG(1); m->np = (int)ARG(2); m->nb = (int)ARG(3); RET(0); }
HLE(sceMpegGetDecodeMode) {
    MpegCtx* m = get(ARG(0));
    if (ARG(1)) wr32(ARG(1), (u32)m->ni);
    if (ARG(2)) wr32(ARG(2), (u32)m->np);
    if (ARG(3)) wr32(ARG(3), (u32)m->nb);
    RET(0);
}

// sceMpegGetPicture(mp, rgb32, mbcount): decode the next picture in display order.
HLE(sceMpegGetPicture) {
    u32 mp = ARG(0), out = ARG(1), mbcount = ARG(2);
    MpegCtx* m = get(mp);
    g_ipu_target = m;
    m->dec.on_picture = [&]() -> int64_t {
        if (!m->cb[5]) return -1;
        u64 pts = ~0ull;
        // the IPU has read the picture start code (4 bytes) when libmpeg asks for the timestamp
        u32 addr = stream_addr(m, m->dec.picture_offset() + 4);
        u32 old = addr ? hw_ipu_read_position(addr) : 0;
        call_cb(c, m->cb[5], mp, m->cbdata[5], 5, &pts);
        if (addr) hw_ipu_read_position(old);
        return (s64)pts;
    };
    Mpeg2Frame f;
    int idle = 0; u64 idle_since = 0;
    for (;;) {
        if (m->dec.next_frame(f)) {
            if (f.type == 3 && m->nb == 0) continue;            // B pictures skipped while catching up
            if (f.type == 2 && m->np == 0) continue;
            break;
        }
        if (m->dec.finished()) { m->ended = true; m->dec.on_picture = nullptr; RET(-1); return; }
        // out of bitstream: the no-data callback queues more of the ring buffer to the IPU
        uint64_t before = m->dec.total_pushed();
        if (m->cb[1]) call_cb(c, m->cb[1], mp, m->cbdata[1], 1);
        if (m->dec.total_pushed() == before) {
            // Nothing new yet (the reader thread may be waiting for vblank): let time pass as
            // the real IPU wait would, so vblank interrupts and the other threads keep running.
            if (idle == 0) idle_since = rt_time_us();
            idle++;
            kernel_vblank_tick();
            { TScope ts_(T_SLEEP); std::this_thread::sleep_for(std::chrono::microseconds(300)); }
            if (rt_time_us() - idle_since > 8000000) {
                LOG("movie: no more data"); m->ended = true; m->dec.on_picture = nullptr; RET(-1); return;
            }
        } else idle = 0;
    }
    m->dec.on_picture = nullptr;
    // RGB32 in macroblock order (16x16 pixels per macroblock, 1024 bytes each). libmpeg emits
    // the macroblocks column by column (the player uploads them with x outer, y inner).
    int mbw = (f.width + 15) / 16, mbh = (f.height + 15) / 16;
    g_rgb.resize((size_t)f.width * f.height);
    mpeg2_to_rgba(f, g_rgb.data(), 0x80);
    u32 n = 0;
    for (int mx = 0; mx < mbw && n < mbcount; mx++)
        for (int my = 0; my < mbh && n < mbcount; my++, n++) {
            u32 base = out + n * 1024;
            for (int y = 0; y < 16; y++) {
                int sy = std::min(my * 16 + y, f.height - 1);
                for (int x = 0; x < 16; x++) {
                    int sx = std::min(mx * 16 + x, f.width - 1);
                    wr32(base + (u32)(y * 16 + x) * 4, g_rgb[(size_t)sy * f.width + sx]);
                }
            }
        }
    wr32(mp + 0, (u32)f.width); wr32(mp + 4, (u32)f.height);
    wr32(mp + 8, m->frames++);
    wr64(mp + 16, (u64)f.pts); wr64(mp + 24, (u64)f.pts);
    static const bool mdbg = getenv("CT3_MOVIEDBG") != nullptr;
    if (mdbg || (++g_stat_frames % 300) == 1) LOG("movie: frame %u (%dx%d) type %d pts %lld", m->frames, f.width, f.height, f.type, (long long)f.pts);
    RET(0);
}
