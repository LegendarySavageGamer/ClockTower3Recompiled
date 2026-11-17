// VU1 test bench (development tool).
//
// Recording, during a normal run:
//   CT3_VUREC=vu1.rec [CT3_VUREC_SKIP=N] [CT3_VUREC_COUNT=M]
// stores the complete VU1 state before and after M program runs (after skipping N), plus a
// hash of every XGKICK packet. Replaying:
//   ct3 --vu-bench vu1.rec
// runs the recorded programs again with the current interpreter, checks that registers,
// memory, flags, timing and GIF output are identical, and prints the time taken. Used to
// make the interpreter faster without changing what it computes.
#include "vu.h"
#include "runtime.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>
#include <chrono>

extern u8 g_vu1_mem[0x4000], g_vu1_micro[0x4000];
void (*g_vu_kick_hook)(const u8* mem, u32 addr) = nullptr;

namespace {
struct Snap {
    R128 vf[32]; u32 vi[32]; float acc[4], Q, I, P, R;
    u32 mac, status, pc, top, itop, clip_latest;
    u64 cycle;
    u64 vf_ready[32][4];
    VU::FlagEvt fq[64]; int fq_n;
    float q_pending; u64 q_ready; u8 q_pend;
    float p_pending; u64 p_ready; u8 p_pend;
};

void take(const VU& v, Snap& s) {
    memset(&s, 0, sizeof s);
    memcpy(s.vf, v.vf, sizeof s.vf); memcpy(s.vi, v.vi, sizeof s.vi); memcpy(s.acc, v.acc, 16);
    s.Q = *v.Q; s.I = *v.I; s.P = *v.P; s.R = *v.R;
    s.mac = v.mac; s.status = v.status; s.pc = v.pc; s.top = v.top; s.itop = v.itop;
    s.clip_latest = v.clip_latest; s.cycle = v.cycle;
    memcpy(s.vf_ready, v.vf_ready, sizeof s.vf_ready);
    s.fq_n = v.fq_n;
    for (int i = 0; i < v.fq_n; i++) s.fq[i] = v.fq[(v.fq_head + i) & 63];
    s.q_pending = v.q_pending; s.q_ready = v.q_ready; s.q_pend = v.q_pend;
    s.p_pending = v.p_pending; s.p_ready = v.p_ready; s.p_pend = v.p_pend;
}

void put(VU& v, const Snap& s) {
    memcpy(v.vf, s.vf, sizeof s.vf); memcpy(v.vi, s.vi, sizeof s.vi); memcpy(v.acc, s.acc, 16);
    *v.Q = s.Q; *v.I = s.I; *v.P = s.P; *v.R = s.R;
    v.mac = s.mac; v.status = s.status; v.pc = s.pc; v.top = s.top; v.itop = s.itop;
    v.clip_latest = s.clip_latest; v.cycle = s.cycle;
    memcpy(v.vf_ready, s.vf_ready, sizeof s.vf_ready);
    for (int r = 0; r < 32; r++) { u64 m = 0; for (int k = 0; k < 4; k++) m = std::max(m, s.vf_ready[r][k]); v.vf_ready_max[r] = m; }
    v.fq_head = 0; v.fq_n = s.fq_n;
    for (int i = 0; i < s.fq_n; i++) v.fq[i] = s.fq[i];
    v.q_pending = s.q_pending; v.q_ready = s.q_ready; v.q_pend = s.q_pend;
    v.p_pending = s.p_pending; v.p_ready = s.p_ready; v.p_pend = s.p_pend;
}

// Length in bytes of the GIF packet at addr (tags until EOP), for hashing XGKICK output.
u64 g_kick_hash = 0;
void hash_bytes(const u8* p, size_t n) { for (size_t i = 0; i < n; i++) { g_kick_hash ^= p[i]; g_kick_hash *= 1099511628211ull; } }
void kick_hash(const u8* mem, u32 addr) {
    u32 a = addr & 0x3FF0;
    for (int guard = 0; guard < 1024; guard++) {
        u64 tag; memcpy(&tag, mem + a, 8);
        u32 nloop = tag & 0x7FFF, eop = (tag >> 15) & 1, flg = (tag >> 58) & 3, nreg = (tag >> 60) & 15;
        if (!nreg) nreg = 16;
        u32 qw = flg == 0 ? nloop * nreg : flg == 1 ? (nloop * nreg + 1) / 2 : nloop;
        for (u32 q = 0; q <= qw; q++) hash_bytes(mem + ((a + q * 16) & 0x3FF0), 16);
        a = (a + (qw + 1) * 16) & 0x3FF0;
        if (eop) break;
    }
}

FILE* g_rec = nullptr;
long g_skip = 0, g_left = 0;
} // namespace

// called by vu_run for VU1 (vu.cpp)
bool vu_rec_active() { return g_rec != nullptr || g_left > 0; }
void vu_rec_before(VU& v, u32 start_pc) {
    static bool init = false;
    if (!init) {
        init = true;
        if (const char* p = getenv("CT3_VUREC")) {
            g_rec = fopen(p, "wb");
            g_skip = getenv("CT3_VUREC_SKIP") ? atol(getenv("CT3_VUREC_SKIP")) : 0;
            g_left = getenv("CT3_VUREC_COUNT") ? atol(getenv("CT3_VUREC_COUNT")) : 3000;
            LOG("vu bench: recording %ld VU1 programs after %ld to %s", g_left, g_skip, p);
        }
    }
    if (!g_rec) return;
    extern u64 g_game_frames;
    static const u64 from = getenv("CT3_VUREC_FRAME") ? atol(getenv("CT3_VUREC_FRAME")) : 0;
    if (g_game_frames < from) return;
    if (g_skip > 0) { g_skip--; return; }
    Snap s; take(v, s);
    fwrite(&start_pc, 4, 1, g_rec); fwrite(&s, sizeof s, 1, g_rec);
    fwrite(g_vu1_mem, 1, 0x4000, g_rec); fwrite(g_vu1_micro, 1, 0x4000, g_rec);
    g_kick_hash = 1469598103934665603ull;
    g_vu_kick_hook = [](const u8* mem, u32 addr) { kick_hash(mem, addr); };
}
void vu_rec_after(VU& v) {
    if (!g_rec || !g_vu_kick_hook) return;
    g_vu_kick_hook = nullptr;
    Snap s; take(v, s);
    fwrite(&s, sizeof s, 1, g_rec); fwrite(g_vu1_mem, 1, 0x4000, g_rec); fwrite(&g_kick_hash, 8, 1, g_rec);
    if (--g_left <= 0) { fclose(g_rec); g_rec = nullptr; LOG("vu bench: recording finished"); }
}

int vu_bench(const char* path) {
    FILE* f = fopen(path, "rb");
    if (!f) { printf("cannot open %s\n", path); return 1; }
    struct Rec { u32 pc; Snap pre, post; std::vector<u8> mem, micro, mem_after; u64 kick; };
    std::vector<Rec> recs;
    for (;;) {
        Rec r; r.mem.resize(0x4000); r.micro.resize(0x4000); r.mem_after.resize(0x4000);
        if (fread(&r.pc, 4, 1, f) != 1) break;
        if (fread(&r.pre, sizeof r.pre, 1, f) != 1 || fread(r.mem.data(), 1, 0x4000, f) != 0x4000 ||
            fread(r.micro.data(), 1, 0x4000, f) != 0x4000 || fread(&r.post, sizeof r.post, 1, f) != 1 ||
            fread(r.mem_after.data(), 1, 0x4000, f) != 0x4000 || fread(&r.kick, 8, 1, f) != 1) break;
        recs.push_back(std::move(r));
    }
    fclose(f);
    printf("%zu recorded VU1 programs\n", recs.size());
    void sampler_init(); sampler_init();
    vu_init();
    extern bool g_vu_bench_only; g_vu_bench_only = true;
    g_vu_kick_hook = [](const u8* mem, u32 addr) { kick_hash(mem, addr); };
    int bad = 0;
    double best = 1e30;
    static const int passes = getenv("CT3_SAMPLE") ? 40 : 5;
    for (int pass = 0; pass < passes; pass++) {
        double t = 0;
        for (size_t i = 0; i < recs.size(); i++) {
            Rec& r = recs[i];
            memcpy(g_vu1_mem, r.mem.data(), 0x4000); memcpy(g_vu1_micro, r.micro.data(), 0x4000);
            put(g_vu1, r.pre);
            g_kick_hash = 1469598103934665603ull;
            auto t0 = std::chrono::steady_clock::now();
            vu_run(g_vu1, r.pc);
            t += std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
            if (pass) continue;
            Snap s; take(g_vu1, s);
            const char* what = nullptr;
            if (memcmp(s.vf, r.post.vf, sizeof s.vf)) what = "vf";
            else if (memcmp(s.vi, r.post.vi, sizeof s.vi)) what = "vi";
            else if (memcmp(s.acc, r.post.acc, 16) || s.Q != r.post.Q || s.P != r.post.P || s.I != r.post.I || s.R != r.post.R) what = "acc/Q/P/I/R";
            else if (s.mac != r.post.mac || s.status != r.post.status || s.clip_latest != r.post.clip_latest) what = "flags";
            else if (s.cycle != r.post.cycle || s.pc != r.post.pc) what = "cycle/pc";
            else if (memcmp(g_vu1_mem, r.mem_after.data(), 0x4000)) what = "data memory";
            else if (g_kick_hash != r.kick) what = "XGKICK output";
            if (what && bad++ < 20) printf("program %zu (start %04X): %s differs\n", i, r.pc, what);
        }
        if (t < best) best = t;
    }
    void sampler_dump(); sampler_dump();
    printf("%.0f instruction pairs per program on average\n", (double)g_vu1.steps / passes / std::max<size_t>(1, recs.size()));
    printf("%d of %zu programs differ; best time %.1f ms (%.1f us per program)\n", bad, recs.size(),
           best * 1000, best * 1e6 / std::max<size_t>(1, recs.size()));
    return bad ? 2 : 0;
}
