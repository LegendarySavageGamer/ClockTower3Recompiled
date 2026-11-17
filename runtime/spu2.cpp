// SPU2 sound chip: 2 cores x 24 voices playing 4-bit ADPCM from 2 MB of sound RAM, with
// ADSR envelopes, per-voice volume and mixing routes, sound data input (AutoDMA PCM), the
// SPU2 interrupt (IRQA), DMA transfers from IOP memory, and the reverb unit.
//
// Register map (offsets from 0x1F900000, core 1 at +0x400 unless noted):
//   0x000 + v*0x10  VOLL VOLR PITCH ADSR1 ADSR2 ENVX VOLXL VOLXR
//   0x180 PMON 0x184 NON 0x188 VMIXL 0x18C VMIXEL 0x190 VMIXR 0x194 VMIXER (32-bit pairs)
//   0x198 MMIX 0x19A ATTR 0x19C IRQA 0x1A0 KON 0x1A4 KOFF 0x1A8 TSA 0x1AC data port 0x1B0 ADMAS
//   0x1C0 + v*0xC   SSA LSAX NAX (32-bit pairs)
//   0x2E0 ESA, 0x2E4..0x33A reverb addresses, 0x33C EEA, 0x340 ENDX, 0x344 STATX
//   0x760 (core 0) / 0x788 (core 1): MVOL EVOL AVOL BVOL MVOLX + reverb volumes/coefficients
//   0x7C2 SPDIF_IRQINFO (bit 2 << core = IRQ flag)
#include "iop.h"
#include <cstring>
#include <cmath>
#include <algorithm>
#include <vector>
#include <cstdlib>
#include <string>

void iop_dma_finished(int core);   // iop.cpp: clears the channel's busy bit
void iop_dma_progress(int core, u32 madr, u32 left);   // iop.cpp: AutoDMA position

namespace {

u16 g_ram16[1 << 20];               // 2 MB sound RAM, halfword addressed
u16 g_reg[0x400];                   // raw register file (for read-back)
u16 g_irqinfo = 0;
bool g_dbg = false;

struct Voice {
    // registers
    u16 voll = 0, volr = 0, pitch = 0, adsr1 = 0, adsr2 = 0;
    u32 ssa = 0, lsa = 0, nax = 0;
    // state
    bool on = false, custom_loop = false;
    s32 hist1 = 0, hist2 = 0;
    s16 buf[28] = {};
    int pos = 0;                    // next sample in buf
    u32 counter = 0;                // pitch accumulator, 12-bit fraction
    s32 s[4] = {};                  // last samples, for interpolation
    int phase = 0;                  // 0 off, 1 attack, 2 decay, 3 sustain, 4 release
    s32 env = 0; u32 env_cnt = 0;
    s16 outl = 0, outr = 0;
    u16 blk_flags = 0;
};

struct Dma { bool active = false; u32 madr = 0, left = 0; };

struct Core {
    Voice v[24];
    u32 pmon = 0, non = 0, vmixl = 0, vmixel = 0, vmixr = 0, vmixer = 0;
    u16 mmix = 0, attr = 0, admas = 0;
    u32 irqa = 0, tsa = 0, endx = 0;
    u32 esa = 0, eea = 0;
    s16 mvoll = 0, mvolr = 0, evoll = 0, evolr = 0, avoll = 0, avolr = 0, bvoll = 0, bvolr = 0;
    // reverb
    u32 rv[22] = {};                // reverb address registers (FB_SRC_A .. ACC_SRC_D ...), halfword units
    s16 rvol[10] = {};              // IIR_VOL COMB1..4 WALL APF1 APF2 IN_COEF_L IN_COEF_R
    u32 rcur = 0;                   // reverb buffer position
    s32 rin_l = 0, rin_r = 0, rout_l = 0, rout_r = 0;
    bool rphase = false;
    // AutoDMA sound data input
    Dma adma; s16 sin_buf[2][256] = {}; int sin_pos = 256; bool sin_valid = false;
    s32 outl = 0, outr = 0;
};
Core g_core[2];

const s32 F0[5] = {0, 60, 115, 98, 122}, F1[5] = {0, 0, -52, -55, -60};
inline s32 clamp16(s32 v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }
inline u32 a20(u32 a) { return a & 0xFFFFF; }

void check_irq(int c, u32 from, u32 to) {   // addresses [from, to) were touched
    for (int k = 0; k < 2; k++) {
        Core& co = g_core[k];
        if (!(co.attr & 0x40)) continue;
        u32 ia = co.irqa & 0xFFFFF;
        if (ia >= from && ia < to) {
            if (g_dbg) LOG("SPU2: IRQ core%d at %05X", k, ia);
            g_irqinfo |= (u16)(4 << k);
            iop_raise_intr(9);
        }
    }
    (void)c;
}

void decode_block(int c, Voice& v) {
    u32 a = a20(v.nax);
    u16 hdr = g_ram16[a];
    int shift = hdr & 15, filter = (hdr >> 4) & 7;
    if (shift > 12) shift = 9;
    if (filter > 4) filter = 4;
    v.blk_flags = hdr >> 8;
    if ((v.blk_flags & 4) && !v.custom_loop) v.lsa = a;
    for (int i = 0; i < 28; i++) {
        u16 w = g_ram16[a20(a + 1 + i / 4)];
        s32 nib = (w >> ((i & 3) * 4)) & 15;
        s32 smp = (s32)(s16)(nib << 12) >> shift;
        smp += (v.hist1 * F0[filter] + v.hist2 * F1[filter] + 32) >> 6;
        smp = clamp16(smp);
        v.hist2 = v.hist1; v.hist1 = smp;
        v.buf[i] = (s16)smp;
    }
    check_irq(c, a, a + 8);
}

void key_on(int c, int n) {
    Voice& v = g_core[c].v[n];
    if (g_dbg) LOG("SPU2: key on c%d v%d ssa=%05X pitch=%04X adsr=%04X/%04X vol=%04X/%04X vmix L%d R%d EL%d ER%d mmix=%03X attr=%04X mvol=%d/%d",
                   c, n, v.ssa, v.pitch, v.adsr1, v.adsr2, v.voll, v.volr, (g_core[c].vmixl >> n) & 1, (g_core[c].vmixr >> n) & 1,
                   (g_core[c].vmixel >> n) & 1, (g_core[c].vmixer >> n) & 1, g_core[c].mmix, g_core[c].attr, g_core[c].mvoll, g_core[c].mvolr);
    v.on = true; v.custom_loop = false;
    v.nax = v.ssa; v.hist1 = v.hist2 = 0; v.counter = 0; v.pos = 0;
    v.s[0] = v.s[1] = v.s[2] = v.s[3] = 0;
    v.phase = 1; v.env = 0; v.env_cnt = 0;
    g_core[c].endx &= ~(1u << n);
    decode_block(c, v);
}
void key_off(int c, int n) { Voice& v = g_core[c].v[n]; if (v.phase && v.phase != 4) { v.phase = 4; v.env_cnt = 0; } }

// One envelope step at the given rate (0-127), as described for the PlayStation SPU.
void env_step(s32& level, u32& cnt, int rate, bool dec, bool expo) {
    int shift = rate >> 2;
    s32 step = dec ? (-8 + (rate & 3)) : (7 - (rate & 3));
    u32 wait = 1u << std::max(0, shift - 11);
    step <<= std::max(0, 11 - shift);
    if (expo && !dec && level > 0x6000) wait *= 4;
    if (expo && dec) step = (step * level) >> 15;
    if (++cnt < wait) return;
    cnt = 0;
    level += step;
    if (level < 0) level = 0;
    if (level > 0x7FFF) level = 0x7FFF;
}

void run_env(Voice& v) {
    switch (v.phase) {
    case 1: env_step(v.env, v.env_cnt, (v.adsr1 >> 8) & 0x7F, false, (v.adsr1 & 0x8000) != 0);
            if (v.env >= 0x7FFF) { v.phase = 2; v.env_cnt = 0; } break;
    case 2: env_step(v.env, v.env_cnt, ((v.adsr1 >> 4) & 15) * 4, true, true);
            if (v.env <= (s32)(((v.adsr1 & 15) + 1) * 0x800)) { v.phase = 3; v.env_cnt = 0; } break;
    case 3: env_step(v.env, v.env_cnt, (v.adsr2 >> 6) & 0x7F, (v.adsr2 & 0x4000) != 0, (v.adsr2 & 0x8000) != 0); break;
    case 4: env_step(v.env, v.env_cnt, (v.adsr2 & 0x1F) * 4, true, (v.adsr2 & 0x20) != 0);
            if (v.env <= 0) { v.env = 0; v.phase = 0; v.on = false; } break;
    }
}

inline s32 fixed_vol(u16 r) { return (r & 0x8000) ? 0x3FFF : (s32)(s16)(r << 1); }   // sweep mode: approximate

void next_sample(int c, int n, Voice& v) {
    v.s[3] = v.s[2]; v.s[2] = v.s[1]; v.s[1] = v.s[0];
    v.s[0] = v.buf[v.pos++];
    if (v.pos < 28) return;
    v.pos = 0;
    if (v.blk_flags & 1) {                 // loop end
        g_core[c].endx |= 1u << n;
        if (v.blk_flags & 2) v.nax = v.lsa;
        else { v.phase = 0; v.on = false; v.env = 0; v.nax = a20(v.nax + 8); return; }
    } else v.nax = a20(v.nax + 8);
    decode_block(c, v);
}

s32 voice_sample(int c, int n, Voice& v, s32 prev_out) {
    if (!v.on) return 0;
    u32 step = std::min<u32>(v.pitch, 0x3FFF);
    if (g_core[c].pmon & (1u << n) && n > 0) step = (u32)std::max<s32>(0, std::min<s32>(0x3FFF, (s32)step + ((prev_out * (s32)step) >> 15)));
    v.counter += step;
    while (v.counter >= 0x1000 && v.on) { v.counter -= 0x1000; next_sample(c, n, v); }
    // 4-point (Catmull-Rom) interpolation between s[1] and s[0]
    float t = (v.counter & 0xFFF) / 4096.0f;
    float p0 = (float)v.s[3], p1 = (float)v.s[2], p2 = (float)v.s[1], p3 = (float)v.s[0];
    float smp = p1 + 0.5f * t * (p2 - p0 + t * (2 * p0 - 5 * p1 + 4 * p2 - p3 + t * (3 * (p1 - p2) + p3 - p0)));
    s32 out = clamp16((s32)smp);
    run_env(v);
    return (out * v.env) >> 15;
}

// ---- reverb (PlayStation SPU algorithm, run at 24 kHz on every other sample)
enum { dAPF1, dAPF2, mLSAME, mRSAME, mLCOMB1, mRCOMB1, mLCOMB2, mRCOMB2, dLSAME, dRSAME, mLDIFF, mRDIFF,
       mLCOMB3, mRCOMB3, mLCOMB4, mRCOMB4, dLDIFF, dRDIFF, mLAPF1, mRAPF1, mLAPF2, mRAPF2 };
enum { vIIR, vCOMB1, vCOMB2, vCOMB3, vCOMB4, vWALL, vAPF1, vAPF2, vLIN, vRIN };
inline u32 rva(Core& co, u32 off) {
    u32 size = co.eea > co.esa ? co.eea - co.esa + 1 : 0x10000;
    return a20(co.esa + (co.rcur + off) % size);
}
inline s32 rrd(Core& co, u32 off) { return (s16)g_ram16[rva(co, off)]; }
inline void rwr(Core& co, u32 off, s32 v) { g_ram16[rva(co, off)] = (u16)clamp16(v); }
void reverb(Core& co, s32 inl, s32 inr, s32& outl, s32& outr) {
    co.rphase = !co.rphase;
    if (g_dbg && (co.attr & 0x80)) {
        static u32 last_sig[2] = {0, 0};
        u32 sig = co.esa ^ (co.eea << 3) ^ co.rv[0] ^ (co.rv[5] << 7) ^ (u32)co.rvol[0];
        int k = (&co == &g_core[0]) ? 0 : 1;
        if (sig != last_sig[k]) {
            last_sig[k] = sig;
            std::string r; for (int i = 0; i < 22; i++) { char b[16]; snprintf(b, sizeof b, " %X", co.rv[i]); r += b; }
            std::string v; for (int i = 0; i < 10; i++) { char b[16]; snprintf(b, sizeof b, " %d", co.rvol[i]); v += b; }
            LOG("SPU2: core%d reverb ESA=%05X EEA=%05X evol=%d/%d addr:%s vol:%s", k, co.esa, co.eea, co.evoll, co.evolr, r.c_str(), v.c_str());
        }
    }
    if (!co.rphase) { outl = co.rout_l; outr = co.rout_r; return; }
    if (!(co.attr & 0x80) || co.eea <= co.esa) { outl = outr = 0; co.rout_l = co.rout_r = 0; return; }
    auto& R = co.rv; auto& V = co.rvol;
    s32 lin = (inl * V[vLIN]) >> 15, rin = (inr * V[vRIN]) >> 15;
    s32 iir = V[vIIR], wall = V[vWALL];
    s32 lsame = (lin + ((rrd(co, R[dLSAME]) * wall) >> 15) - rrd(co, R[mLSAME] - 1)) * iir / 32768 + rrd(co, R[mLSAME] - 1);
    s32 rsame = (rin + ((rrd(co, R[dRSAME]) * wall) >> 15) - rrd(co, R[mRSAME] - 1)) * iir / 32768 + rrd(co, R[mRSAME] - 1);
    s32 ldiff = (lin + ((rrd(co, R[dRDIFF]) * wall) >> 15) - rrd(co, R[mLDIFF] - 1)) * iir / 32768 + rrd(co, R[mLDIFF] - 1);
    s32 rdiff = (rin + ((rrd(co, R[dLDIFF]) * wall) >> 15) - rrd(co, R[mRDIFF] - 1)) * iir / 32768 + rrd(co, R[mRDIFF] - 1);
    rwr(co, R[mLSAME], lsame); rwr(co, R[mRSAME], rsame); rwr(co, R[mLDIFF], ldiff); rwr(co, R[mRDIFF], rdiff);
    s32 lout = (V[vCOMB1] * rrd(co, R[mLCOMB1]) + V[vCOMB2] * rrd(co, R[mLCOMB2]) + V[vCOMB3] * rrd(co, R[mLCOMB3]) + V[vCOMB4] * rrd(co, R[mLCOMB4])) >> 15;
    s32 rout = (V[vCOMB1] * rrd(co, R[mRCOMB1]) + V[vCOMB2] * rrd(co, R[mRCOMB2]) + V[vCOMB3] * rrd(co, R[mRCOMB3]) + V[vCOMB4] * rrd(co, R[mRCOMB4])) >> 15;
    s32 a1 = V[vAPF1], a2 = V[vAPF2];
    lout -= (a1 * rrd(co, R[mLAPF1] - R[dAPF1])) >> 15; rwr(co, R[mLAPF1], lout); lout = ((lout * a1) >> 15) + rrd(co, R[mLAPF1] - R[dAPF1]);
    rout -= (a1 * rrd(co, R[mRAPF1] - R[dAPF1])) >> 15; rwr(co, R[mRAPF1], rout); rout = ((rout * a1) >> 15) + rrd(co, R[mRAPF1] - R[dAPF1]);
    lout -= (a2 * rrd(co, R[mLAPF2] - R[dAPF2])) >> 15; rwr(co, R[mLAPF2], lout); lout = ((lout * a2) >> 15) + rrd(co, R[mLAPF2] - R[dAPF2]);
    rout -= (a2 * rrd(co, R[mRAPF2] - R[dAPF2])) >> 15; rwr(co, R[mRAPF2], rout); rout = ((rout * a2) >> 15) + rrd(co, R[mRAPF2] - R[dAPF2]);
    co.rout_l = clamp16(lout); co.rout_r = clamp16(rout);
    outl = co.rout_l; outr = co.rout_r;
    u32 size = co.eea > co.esa ? co.eea - co.esa + 1 : 0x10000;
    co.rcur = (co.rcur + 1) % size;
}

// ---- AutoDMA (sound data input): 256 left samples then 256 right samples per block
void adma_fetch(int c) {
    Core& co = g_core[c];
    co.sin_pos = 0;
    if (!co.adma.active || co.adma.left < 1024) { co.sin_valid = false; return; }
    const u8* ram = iop_ram();
    memcpy(co.sin_buf[0], ram + (co.adma.madr & (IOP_RAM_SIZE - 1)), 512);
    memcpy(co.sin_buf[1], ram + ((co.adma.madr + 512) & (IOP_RAM_SIZE - 1)), 512);
    co.sin_valid = true;
    co.adma.madr += 1024; co.adma.left -= 1024;
    iop_dma_progress(c, co.adma.madr, co.adma.left);
    if (co.adma.left == 0) { co.adma.active = false; iop_dma_finished(c); iop_raise_intr(c == 0 ? 36 : 40); }
}

void mix_sample(s16* out) {
    s32 in_l = 0, in_r = 0;
    for (int c = 0; c < 2; c++) {
        Core& co = g_core[c];
        s32 dl = 0, dr = 0, wl = 0, wr = 0, prev = 0;
        for (int n = 0; n < 24; n++) {
            Voice& v = co.v[n];
            if (!v.on) { prev = 0; v.outl = v.outr = 0; continue; }
            s32 smp = voice_sample(c, n, v, prev);
            prev = smp;
            s32 l = (smp * fixed_vol(v.voll)) >> 15, r = (smp * fixed_vol(v.volr)) >> 15;
            v.outl = (s16)clamp16(l); v.outr = (s16)clamp16(r);
            u32 bit = 1u << n;
            if (co.vmixl & bit) dl += l;
            if (co.vmixr & bit) dr += r;
            if (co.vmixel & bit) wl += l;
            if (co.vmixer & bit) wr += r;
        }
        // sound data input (AutoDMA)
        s32 sl = 0, sr = 0;
        if (co.admas & (1 << c)) {
            if (co.sin_pos >= 256) adma_fetch(c);
            if (co.sin_valid) { sl = co.sin_buf[0][co.sin_pos]; sr = co.sin_buf[1][co.sin_pos]; }
            co.sin_pos++;
            sl = (sl * co.bvoll) >> 15; sr = (sr * co.bvolr) >> 15;
        }
        // external input (core 1 receives core 0's output)
        s32 xl = (in_l * co.avoll) >> 15, xr = (in_r * co.avolr) >> 15;
        u16 m = co.mmix;
        s32 L = 0, R = 0, EL = 0, ER = 0;
        if (m & 0x800) L += sl; if (m & 0x400) R += sr; if (m & 0x200) EL += sl; if (m & 0x100) ER += sr;
        if (m & 0x080) L += xl; if (m & 0x040) R += xr; if (m & 0x020) EL += xl; if (m & 0x010) ER += xr;
        if (m & 0x008) L += dl; if (m & 0x004) R += dr; if (m & 0x002) EL += wl; if (m & 0x001) ER += wr;
        s32 rl, rr;
        reverb(co, clamp16(EL), clamp16(ER), rl, rr);
        s32 ol = ((clamp16(L) * co.mvoll) >> 15) + ((rl * co.evoll) >> 15);
        s32 orr = ((clamp16(R) * co.mvolr) >> 15) + ((rr * co.evolr) >> 15);
        if (!(co.attr & 0x8000)) ol = orr = 0;   // core disabled
        co.outl = clamp16(ol); co.outr = clamp16(orr);
        in_l = co.outl; in_r = co.outr;
    }
    out[0] = (s16)g_core[1].outl; out[1] = (s16)g_core[1].outr;
}

// ---- register access
u32* addr_reg(Core& co, u32 r, bool& hi) {    // 32-bit address registers split in two halves
    hi = (r & 2) == 0;
    if (r >= 0x1C0 && r < 0x1C0 + 24 * 12) {
        u32 n = (r - 0x1C0) / 12, k = ((r - 0x1C0) % 12) / 4;
        hi = (((r - 0x1C0) % 4) == 0);
        Voice& v = co.v[n];
        return k == 0 ? &v.ssa : k == 1 ? &v.lsa : &v.nax;
    }
    switch (r & ~3u) {
    case 0x180: return &co.pmon; case 0x184: return &co.non; case 0x188: return &co.vmixl;
    case 0x18C: return &co.vmixel; case 0x190: return &co.vmixr; case 0x194: return &co.vmixer;
    case 0x19C: return &co.irqa; case 0x1A8: return &co.tsa; case 0x2E0: return &co.esa; case 0x340: return &co.endx;
    }
    if (r >= 0x2E4 && r < 0x33C) return &co.rv[(r - 0x2E4) / 4];
    return nullptr;
}
// For the voice-mask registers the first halfword holds voices 0-15, the second 16-23;
// for addresses the first halfword is the high part.
bool is_mask_reg(u32 r) { return r >= 0x180 && r < 0x198; }

} // namespace

void spu2_init() {
    g_dbg = getenv("CT3_SPUDBG") != nullptr;
    memset(g_ram16, 0, sizeof g_ram16);
    for (auto& co : g_core) { co.attr = 0; co.mvoll = co.mvolr = 0; }
}

u16 spu2_read(u32 off) {
    off &= 0x7FE;
    if (off == 0x7C2) return g_irqinfo;
    if (off >= 0x760 && off < 0x7B0) return g_reg[off >> 1];
    int c = off >= 0x400 ? 1 : 0;
    u32 r = off & 0x3FF;
    Core& co = g_core[c];
    if (off >= 0x7B0) return g_reg[off >> 1];
    if (r < 0x180) {
        Voice& v = co.v[r >> 4];
        switch (r & 15) {
        case 0x0: return v.voll; case 0x2: return v.volr; case 0x4: return v.pitch; case 0x6: return v.adsr1;
        case 0x8: return v.adsr2; case 0xA: return (u16)v.env; case 0xC: return (u16)v.outl; case 0xE: return (u16)v.outr;
        }
    }
    switch (r) {
    case 0x198: return co.mmix;
    case 0x19A: return co.attr;
    case 0x1B0: return co.admas;
    case 0x344: return 0x80;           // STATX: bit 7 = DMA idle / ready
    case 0x340: return (u16)(co.endx & 0xFFFF);
    case 0x342: return (u16)(co.endx >> 16);
    case 0x1A0: case 0x1A2: case 0x1A4: case 0x1A6: return 0;
    }
    bool hi; u32* p = addr_reg(co, r, hi);
    if (p) {
        if (is_mask_reg(r)) return hi ? (u16)(*p & 0xFFFF) : (u16)(*p >> 16);
        return hi ? (u16)(*p >> 16) : (u16)(*p & 0xFFFF);
    }
    if (r == 0x33C) return (u16)(co.eea >> 16);
    return g_reg[off >> 1];
}

void spu2_write(u32 off, u16 val) {
    off &= 0x7FE;
    g_reg[off >> 1] = val;
    if (off == 0x7C2) { g_irqinfo = val; return; }
    if (off >= 0x760 && off < 0x7B0) {
        int c = off >= 0x788 ? 1 : 0;
        u32 r = off - (c ? 0x788 : 0x760);
        Core& co = g_core[c];
        s16 sv = (s16)val;
        switch (r) {
        case 0x00: co.mvoll = (val & 0x8000) ? 0x3FFF : (s16)(val << 1); break;
        case 0x02: co.mvolr = (val & 0x8000) ? 0x3FFF : (s16)(val << 1); break;
        case 0x04: co.evoll = sv; break; case 0x06: co.evolr = sv; break;
        case 0x08: co.avoll = sv; break; case 0x0A: co.avolr = sv; break;
        case 0x0C: co.bvoll = sv; break; case 0x0E: co.bvolr = sv; break;
        default: if (r >= 0x14 && r < 0x28) co.rvol[(r - 0x14) / 2] = sv; break;
        }
        return;
    }
    if (off >= 0x7B0) return;
    int c = off >= 0x400 ? 1 : 0;
    u32 r = off & 0x3FF;
    Core& co = g_core[c];
    if (r < 0x180) {
        Voice& v = co.v[r >> 4];
        switch (r & 15) {
        case 0x0: v.voll = val; break; case 0x2: v.volr = val; break; case 0x4: v.pitch = val; break;
        case 0x6: v.adsr1 = val; break; case 0x8: v.adsr2 = val; break; case 0xA: v.env = (s16)val; break;
        }
        return;
    }
    switch (r) {
    case 0x198: co.mmix = val; return;
    case 0x19A:
        if (g_dbg && ((co.attr ^ val) & 0x40)) LOG("SPU2: core%d IRQ %s (IRQA=%05X)", c, (val & 0x40) ? "enabled" : "disabled", co.irqa);
        co.attr = val;
        if (!(val & 0x40)) g_irqinfo &= (u16)~(4 << c);
        return;
    case 0x1A0: for (int n = 0; n < 16; n++) if (val & (1 << n)) key_on(c, n); return;
    case 0x1A2: for (int n = 0; n < 8; n++) if (val & (1 << n)) key_on(c, n + 16); return;
    case 0x1A4: for (int n = 0; n < 16; n++) if (val & (1 << n)) key_off(c, n); return;
    case 0x1A6: for (int n = 0; n < 8; n++) if (val & (1 << n)) key_off(c, n + 16); return;
    case 0x1AC: g_ram16[a20(co.tsa)] = val; check_irq(c, a20(co.tsa), a20(co.tsa) + 1); co.tsa = a20(co.tsa + 1); return;
    case 0x1B0: co.admas = val; if (!val) co.adma.active = false; return;
    case 0x33C: co.eea = ((u32)(val & 0xF) << 16) | 0xFFFF; return;
    case 0x340: co.endx &= ~(u32)val; return;
    case 0x342: co.endx &= ~((u32)val << 16); return;
    }
    bool hi; u32* p = addr_reg(co, r, hi);
    if (p) {
        if (is_mask_reg(r)) *p = hi ? ((*p & 0xFFFF0000u) | val) : ((*p & 0xFFFF) | ((u32)(val & 0xFF) << 16));
        else *p = hi ? ((*p & 0xFFFF) | ((u32)(val & 0xF) << 16)) : ((*p & 0xF0000u) | val);
        if (r >= 0x1C0 && r < 0x1C0 + 24 * 12 && ((r - 0x1C0) % 12) / 4 == 1) co.v[(r - 0x1C0) / 12].custom_loop = true;
        return;
    }
}

void spu2_dma_start(int core, u32 madr, u32 bytes, bool to_spu) {
    Core& co = g_core[core];
    if (g_dbg) LOG("SPU2: DMA core%d %s %u bytes IOP %06X <-> SPU %05X%s", core, to_spu ? "write" : "read", bytes, madr, co.tsa,
                   (co.admas & (1 << core)) ? " (AutoDMA)" : "");
    if (to_spu && (co.admas & (1 << core))) {     // AutoDMA: consumed by the sound data input
        co.adma.active = true; co.adma.madr = madr; co.adma.left = bytes;
        return;
    }
    u8* ram = iop_ram();
    u32 n = bytes / 2, a = a20(co.tsa);
    if (to_spu) {
        for (u32 i = 0; i < n; i++) { u16 v; memcpy(&v, ram + ((madr + i * 2) & (IOP_RAM_SIZE - 1)), 2); g_ram16[a20(a + i)] = v; }
    } else {
        for (u32 i = 0; i < n; i++) { u16 v = g_ram16[a20(a + i)]; memcpy(ram + ((madr + i * 2) & (IOP_RAM_SIZE - 1)), &v, 2); }
    }
    check_irq(core, a, a + n);
    co.tsa = a20(a + n);
    // completion interrupt shortly afterwards (roughly the transfer time)
    iop_schedule(iop_cycles() + 2000 + bytes, core);
}

void spu2_event(int what) {
    if (what == 0 || what == 1) { iop_dma_finished(what); iop_raise_intr(what == 0 ? 36 : 40); }
}

void spu2_run(u32 samples) {
    static std::vector<s16> buf;
    buf.resize(samples * 2);
    for (u32 i = 0; i < samples; i++) mix_sample(&buf[i * 2]);
    { TScope ts_(T_AUDIO); audio_push(buf.data(), samples); }
}
