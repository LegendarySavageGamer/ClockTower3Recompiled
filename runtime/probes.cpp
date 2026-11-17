// Debug probes: thin wrappers around recompiled guest functions (see overrides.txt).
// They call the original code and record what it returned, to help track down bugs.
#include "runtime.h"
#include "recomp_funcs.h"
#include <map>
#include <cstring>
#include <string>
#include <cmath>

// sign flags (MAC bits 7..4 = x..w) of a - b, as the VU computes them
static u32 sign_bits(const R128& a, const R128& b) {
    u32 m = 0;
    for (int k = 0; k < 4; k++) { float r = a.f[k] - b.f[k]; if (std::signbit(r) && r != 0.0f) m |= 0x80u >> k; }
    return m;
}
void hle_probe_clipcheck(Ctx* c) {
    gaObjectClippingCheck_018A3078_orig(c);
    static const bool verify = getenv("CT3_CLIPVERIFY") != nullptr;
    if (verify) {   // the VU0 test (micro address 0x340) reads the MAC sign flags of vf11-vf13 / vf11-vf12
        static u64 n = 0, bad = 0;
        u32 e2 = sign_bits(c->vf[11], c->vf[13]), e3 = sign_bits(c->vf[11], c->vf[12]);
        n++;
        if ((c->vi[2] & 0xF0) != e2 || (c->vi[3] & 0xF0) != e3) {
            if (++bad <= 20) LOG("clipcheck mismatch: vi2=%02X expected %02X, vi3=%02X expected %02X", c->vi[2] & 0xFF, e2, c->vi[3] & 0xFF, e3);
        }
        if ((n % 20000) == 0) LOG("clipcheck verify: %llu calls, %llu mismatches", (unsigned long long)n, (unsigned long long)bad);
    }
    static std::map<s32, u64> hist;
    static u64 n = 0;
    hist[(s32)c->r[2].ud[0]]++;
    static const bool probe = getenv("CT3_PROBE") != nullptr;
    if (probe && (++n % 200) == 0) {
        std::string s;
        for (auto& kv : hist) { char b[48]; snprintf(b, sizeof b, " %d:%llu", kv.first, (unsigned long long)kv.second); s += b; }
        LOG("gaObjectClippingCheck results:%s  (vi2=%u vi3=%u)", s.c_str(), c->vi[2], c->vi[3]);
    }
}

// Counts how often the game's main loop waits for vsync = the game's real frame rate.
u64 g_game_frames = 0;
void hle_probe_waitvsync(Ctx* c) {
    g_game_frames++;
    {   // stutter diagnosis: a game frame that took over 50 ms is logged with where the time went
        static u64 last = 0, prev[T_COUNT];
        u64 now = rt_time_us();
        if (last && now - last > 50000) {   // over 50 ms (the game targets 33 ms)
            static u64 last_log = 0;
            if (now - last_log > 2000000) {
                last_log = now;
                static const char* names[T_COUNT] = {"present", "render", "sound CPU", "sound RPC wait", "sleep", "disc", "audio out", "VU", "GS commands"};
                std::string s; u64 acc = 0;
                for (int k = 0; k < T_COUNT; k++) {
                    u64 d = g_tacc[k] - prev[k];
                    if (k != T_PRESENT) acc += d;          // present is counted inside render
                    if (d >= 2000) { char b[48]; snprintf(b, sizeof b, " %s %.0f", names[k], d / 1000.0); s += b; }
                }
                u64 total = now - last;
                LOG("slow game frame %llu: %.0f ms =%s, other (game code) %.0f ms", (unsigned long long)g_game_frames, total / 1000.0,
                    s.c_str(), total > acc ? (total - acc) / 1000.0 : 0.0);
            }
        }
        last = now;
        memcpy(prev, g_tacc, sizeof prev);
    }
    void mods_frame(); mods_frame();       // mod API: once per game frame
    gaWaitVSync_018A8740_orig(c);
}

// Logs the file loader's state machine (index / state) whenever it changes.
void hle_probe_flproc(Ctx* c) {
    FlProc_0189E190_orig(c);
    static u32 last = 0xFFFFFFFF; static u32 repeats = 0;
    u32 idx = rd32((u32)c->r[28].ud[0] - 4828);
    u32 base = 0x01950000u - 7128 + idx * 112;
    u32 st = (u32)(s32)(s16)rd16(base);
    u32 key = (idx << 16) | (st & 0xFFFF);
    if (key != last) {
        u32 gp = (u32)c->r[28].ud[0];
        static const bool probe = getenv("CT3_PROBE") != nullptr;
        if (probe) LOG("FlProc: slot %u state %d (was repeated %u times)  size=%08X  cdlock(gp+17048)=%08X iopstat+80=%08X",
                                     idx, (s32)(s16)st, repeats, rd32(base + 8), rd32(gp + 17048), rd32(gp + 17488 + 80));
        last = key; repeats = 0;
    } else repeats++;
}

// FSMltLoadEndWaitAll: waits until every queued file load has finished. If the streamed
// sound (ADS) state machine grabbed the CD lock in the same frame (it releases it a few
// main-loop iterations later), the wait could never end, because the main loop that runs
// SdPlayADSProc is the one waiting. Keep that state machine moving until the lock is free.
void hle_fsmlt_wait(Ctx* c) {
    const u32 gp = (u32)c->r[28].ud[0];
    u64 ra = c->r[31].ud[0];
    for (int i = 0; i < 600 && rd32(gp + 17048) != 0; i++) {
        u32 st = rd32(gp + 17044);
        if (st < 2 || st > 4) break;             // lock is held in states 2..4 (start, wait, release)
        SdPlayADSProc_018D10E0(c);
        c->r[4].ud[0] = 0;
        sceGsSyncV_018110D8(c);
    }
    c->r[31].ud[0] = ra;
    FSMltLoadEndWaitAll_018C60A0_orig(c);
}

// The game polls the sound driver's status block (updated by the IOP) in loops such as
// "while (SdIsPlayingStream()) {}". Each poll is a sync point: the IOP catches up to real
// time, and a tight loop of identical polls is treated like any polling loop (ee_spin).
void hle_eeiop_status(Ctx* c) {
    void iop_sync(); iop_sync();
    void ee_spin(Ctx*, u32); ee_spin(c, 0x018D1E70u);
    CpGetEEIOPStatus_018D1E70_orig(c);
}
