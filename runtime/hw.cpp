// EE hardware registers: DMAC, INTC, timers, GIF/VIF stubs, GS privileged registers, VU memory.
#include "runtime.h"
#include "gs.h"
#include "vu.h"
#include <vector>
#include <cstdlib>

u8* g_ram = nullptr;
u8  g_spr[0x4000];
u8  g_vu0_mem[0x1000];
u8  g_vu0_micro[0x1000];
u8  g_vu1_mem[0x4000];
u8  g_vu1_micro[0x4000];
u32 g_frame_count = 0;

static u32 g_ee_regs[0x10000 / 4];   // 0x10000000 - 0x1000FFFF
static u64 g_gs_priv[0x2000 / 8];    // 0x12000000 - 0x12001FFF
static u32 g_misc[0x400];            // anything else we just latch

void hw_init() {
    g_ram = (u8*)calloc(1, 0x02000000);
    memset(g_ee_regs, 0, sizeof(g_ee_regs));
    g_gs_priv[0x1000 / 8] = 0x551B0000 | 0x8;  // CSR: revision/id, vsync flag
    vu_init();
}

// ------------------------------------------------------------------ GIF / VIF (gif_vif.cpp)
void gif_path_write(int path, const u8* data, u32 qwc);
void vif_write(int unit, const u8* data, u32 qwc);
void vif_write_words(int unit, const u8* data, u32 words);
u32  vif_read_reg(int unit, u32 off);

u64 gs_priv_reg(u32 off) { return g_gs_priv[(off & 0x1FFF) / 8]; }
void hw_set_gs_priv(u32 off, u64 v) { g_gs_priv[(off & 0x1FFF) / 8] = v; }

// SIGNAL (bit 0) / FINISH (bit 1) events: set CSR and raise the GS interrupt unless masked by IMR.
void gs_signal_event(int bit) {
    g_gs_priv[0x1000 / 8] |= 1ull << bit;
    u64 imr = g_gs_priv[0x1010 / 8];
    if (!((imr >> (8 + bit)) & 1)) kernel_raise_intc(0);
}

void gs_present_frame() {
    g_gs_priv[0x1000 / 8] ^= 0x2000;  // toggle FIELD
    g_gs_priv[0x1000 / 8] |= 0x8;     // VSINT pending
    gs_frame_end();
}

// ------------------------------------------------------------------ DMAC
static const u32 DMA_BASE[10] = {0x8000, 0x9000, 0xA000, 0xB000, 0xB400, 0xC000, 0xC400, 0xC800, 0xD000, 0xD400};
static int dma_channel(u32 off) { for (int i = 0; i < 10; i++) if (off == DMA_BASE[i]) return i; return -1; }
#define REG(off) g_ee_regs[(off) / 4]

static u8* dma_ptr(u32 addr, bool spr) {
    if (spr || (addr & 0x80000000u)) return g_spr + (addr & 0x3FF0);
    return g_ram + (addr & 0x01FFFFF0);
}

static void dma_dispatch(int ch, const u8* p, u32 qwc) {
    switch (ch) {
    case 0: vif_write(0, p, qwc); break;
    case 1: vif_write(1, p, qwc); break;
    case 2: gif_path_write(3, p, qwc); break;
    case 4: { void ipu_input(const u8*, u32); ipu_input(p, qwc); break; }   // to IPU: movie bitstream
    default: break;
    }
}

// The movie player locates a picture's timestamp from how far the IPU has read its input
// (D4_MADR minus the IPU FIFO contents). Our DMA finishes instantly, so while a picture's
// timestamp is looked up, D4_MADR temporarily points at that picture's start code.
u32 hw_ipu_read_position(u32 addr) { u32 old = REG(0xB410); REG(0xB410) = addr; return old; }

// DMAC global registers
#define D_CTRL  REG(0xE000)
#define D_RBSR  REG(0xE040)
#define D_RBOR  REG(0xE050)
#define D_STADR REG(0xE060)
static u32 mfd() { return (D_CTRL >> 2) & 3; }            // MFIFO drain channel: 2 = VIF1, 3 = GIF
static u32 ring_wrap(u32 a) { return D_RBOR | (a & D_RBSR); }

static void dma_finish(int ch) {
    u32 base = DMA_BASE[ch];
    REG(base + 0x20) = 0;
    REG(base) &= ~0x100u;             // clear STR
    REG(0xE010) |= 1u << ch;          // D_STAT channel interrupt
    kernel_raise_dmac(ch);
}

// Read qwc qwords starting at addr, wrapping inside the MFIFO ring if requested.
static std::vector<u8> g_tmp;
static const u8* dma_data(u32 addr, u32 qwc, bool ring) {
    if (!ring) return dma_ptr(addr, false);
    g_tmp.resize((size_t)qwc * 16);
    for (u32 k = 0; k < qwc; k++) memcpy(&g_tmp[k * 16], dma_ptr(ring_wrap(addr + k * 16), false), 16);
    return g_tmp.data();
}

// Source-chain processing. For the MFIFO drain channel, tags live in the ring buffer and the
// channel stalls (keeps STR set) when it catches up with the fromSPR write pointer.
// Returns true when the transfer has ended.
static bool dma_chain(int ch, bool mfifo) {
    u32 base = DMA_BASE[ch];
    u32 chcr = REG(base);
    u32 tadr = REG(base + 0x30);
    bool tte = (chcr >> 6) & 1, tie = (chcr >> 7) & 1;
    u32 asp = (chcr >> 4) & 3;
    u32 ringsize = D_RBSR + 16;
    bool ended = false;
    for (int guard = 0; guard < 1000000; guard++) {
        u32 tq_tag_addr = mfifo ? ring_wrap(tadr) : tadr;
        if (mfifo) {
            u32 wp = REG(0xD010);                              // fromSPR MADR = write pointer
            u32 avail = (wp - tq_tag_addr) & (ringsize - 1);
            if (avail < 16) break;                             // stall: nothing new yet
            u64 tag; memcpy(&tag, dma_ptr(tq_tag_addr, false), 8);
            u32 tq = tag & 0xFFFF, id = (tag >> 28) & 7;
            if ((id == 1 || id == 7) && avail < 16 + tq * 16) break;  // data not written yet
        }
        bool spr = !mfifo && (tadr & 0x80000000u);
        u8* tp = dma_ptr(tq_tag_addr, spr);
        u64 tag; memcpy(&tag, tp, 8);
        u32 tq = tag & 0xFFFF, id = (tag >> 28) & 7, addr = (u32)(tag >> 32);
        bool irq = (tag >> 31) & 1;
        u32 next = tadr;
        const u8* data = nullptr;
        switch (id) {
        case 0: data = dma_ptr(addr, false); next = tadr + 16; break;                   // refe (TADR moves past the tag)
        case 1: data = dma_data(tadr + 16, tq, mfifo); next = tadr + 16 + tq * 16; break; // cnt
        case 2: data = dma_data(tadr + 16, tq, mfifo); next = addr; break;               // next
        case 3: case 4: data = dma_ptr(addr, false); next = tadr + 16; break;            // ref / refs
        case 5: data = dma_data(tadr + 16, tq, mfifo);                                   // call
                if (asp < 2) { REG(base + 0x40 + asp * 0x10) = tadr + 16 + tq * 16; asp++; }
                next = addr; break;
        case 6: data = dma_data(tadr + 16, tq, mfifo);                                   // ret
                if (asp > 0) { asp--; next = REG(base + 0x40 + asp * 0x10); } else { ended = true; }
                break;
        case 7: data = dma_data(tadr + 16, tq, mfifo); break;                            // end
        }
        if (tte && (ch == 1 || ch == 0)) vif_write_words(ch, tp + 8, 2);  // TTE: tag's upper half goes to the VIF
        if (tq && data) dma_dispatch(ch, data, tq);
        // MADR ends just past the data the tag transferred (the movie player reads it back)
        u32 daddr = (id == 0 || id == 3 || id == 4) ? addr : tadr + 16;
        REG(base + 0x10) = daddr + tq * 16;
        static const bool d4dbg = getenv("CT3_D4DBG") != nullptr;
        if (d4dbg && ch == 4) LOG("d4: tadr=%08X id=%u qwc=%u addr=%08X irq=%d -> madr=%08X", tadr, id, tq, addr, (int)irq, REG(base + 0x10));
        tadr = mfifo ? ring_wrap(next) : next;   // in MFIFO mode every tag address lives in the ring
        REG(base + 0x30) = tadr;
        if (id == 0 || id == 7) ended = true;
        if (irq && tie) ended = true;
        if (ended) break;
    }
    chcr = (chcr & ~0x30u) | (asp << 4);
    REG(base) = chcr;
    return ended;
}

static void dma_run(int ch) {
    u32 base = DMA_BASE[ch];
    u32 chcr = REG(base), madr = REG(base + 0x10), qwc = REG(base + 0x20), tadr = REG(base + 0x30);
    u32 mode = (chcr >> 2) & 3;
    if (g_cfg.trace_dma) LOG("DMA ch%d chcr=%08X madr=%08X qwc=%X tadr=%08X", ch, chcr, madr, qwc, tadr);
    if (ch == 8 || ch == 9) {  // fromSPR / toSPR: real memory copies
        u32 sadr = REG(base + 0x80);
        if (mode == 0 || ch == 9) {
            bool ring = ch == 8 && mfd() != 0;     // MFIFO: fromSPR writes into the ring buffer
            for (u32 k = 0; k < qwc; k++) {
                u32 a = madr + k * 16;
                if (ring) a = ring_wrap(a);
                u8* ram = dma_ptr(a, false);
                u8* sp = g_spr + ((sadr + k * 16) & 0x3FF0);
                if (ch == 8) memcpy(ram, sp, 16); else memcpy(sp, ram, 16);
            }
            u32 end = madr + qwc * 16;
            if (ring) end = ring_wrap(end);
            REG(base + 0x10) = end;                    // MADR advances like on hardware
            REG(base + 0x80) = sadr + qwc * 16;
        }
        if (ch == 9 && mode == 1) {  // chain toSPR
            for (int guard = 0; guard < 100000; guard++) {
                u64 tag; memcpy(&tag, dma_ptr(tadr, false), 8);
                u32 tq = tag & 0xFFFF, id = (tag >> 28) & 7, addr = (u32)(tag >> 32);
                u8* src = dma_ptr(id == 1 || id == 2 || id == 7 ? tadr + 16 : addr, false);
                for (u32 k = 0; k < tq; k++) memcpy(g_spr + ((sadr + k * 16) & 0x3FF0), src + k * 16, 16);
                sadr += tq * 16;
                if (id == 1) tadr = tadr + 16 + tq * 16; else if (id == 3 || id == 4) tadr += 16; else if (id == 2) tadr = addr;
                if (id == 0 || id == 7 || ((tag >> 31) & 1)) break;
            }
        }
        dma_finish(ch);
        // new data in the MFIFO: let a stalled drain channel continue
        if (ch == 8 && mfd() != 0) {
            int drain = mfd() == 2 ? 1 : 2;
            u32 dchcr = REG(DMA_BASE[drain]);
            if ((dchcr & 0x100) && ((dchcr >> 2) & 3) == 1)
                if (dma_chain(drain, true)) dma_finish(drain);
        }
        return;
    }
    if (mode == 0) {           // normal
        dma_dispatch(ch, dma_ptr(madr, false), qwc);
        dma_finish(ch);
        return;
    }
    if (mode == 1) {           // source chain
        bool mfifo = (ch == 1 && mfd() == 2) || (ch == 2 && mfd() == 3);
        if (qwc) { dma_dispatch(ch, dma_ptr(madr, false), qwc); REG(base + 0x20) = 0; }
        if (dma_chain(ch, mfifo)) dma_finish(ch);
        // else: stalled on the MFIFO, STR stays set until fromSPR supplies more data
        return;
    }
    dma_finish(ch);
}

// ------------------------------------------------------------------ register access
static u32 ee_reg_read(u32 off) {
    switch (off) {
    case 0x0000: case 0x0800: case 0x1000: case 0x1800: {  // Tn_COUNT: derive from host time
        u32 t = (off >> 11) & 3;
        u64 us = rt_time_us();
        u32 mode = REG(off + 0x10) & 3;
        u64 rate = mode == 0 ? 147456 : mode == 1 ? 9216 : mode == 2 ? 576 : 15734; // ticks/ms approx (BUSCLK/1,16,256,HBLANK)
        (void)t; return (u32)((us * rate / 1000) & 0xFFFF);
    }
    case 0xF000: return g_intc_stat;
    case 0xF010: return g_intc_mask;
    case 0x3020: return 0;                         // GIF_STAT: idle
    case 0x3800: case 0x3C00: return 0;            // VIF0/1_STAT: idle
    case 0x2010: return 0;                         // IPU_CTRL: idle
    case 0x2020: return 0;                         // IPU_BP: input FIFO empty (see hw_ipu_read_position)
    case 0xF520: return 0;                         // D_ENABLER
    }
    if (off >= 0x3800 && off < 0x3C00) return vif_read_reg(0, off - 0x3800);
    if (off >= 0x3C00 && off < 0x4000) return vif_read_reg(1, off - 0x3C00);
    return REG(off);
}
static void ee_reg_write(u32 off, u32 v) {
    switch (off) {
    case 0xF000: g_intc_stat &= ~v; return;        // write 1 to clear
    case 0xF010: g_intc_mask ^= v; return;         // write 1 to toggle
    case 0xE010: {                                  // D_STAT: low half clears, high half toggles mask
        u32 s = REG(off); s &= ~(v & 0xFFFF); s ^= (v & 0xFFFF0000u); REG(off) = s; return; }
    case 0xF590: return;                           // D_ENABLEW
    }
    REG(off) = v;
    int ch = dma_channel(off);
    if (ch >= 0 && (v & 0x100)) {
        // keep the sound CPU running during long EE frames (it otherwise only catches up at vblank)
        extern int g_in_irq_count(); void iop_sync();
        if (!g_in_irq_count()) iop_sync();
        dma_run(ch);
    }
}

static u64 gs_priv_read(u32 a) {
    u32 off = a & 0x1FFF;
    if (off == 0x1000) { kernel_vblank_tick(); }
    return g_gs_priv[off / 8];
}
static void gs_priv_write(u32 a, u64 v) {
    u32 off = a & 0x1FFF;
    if (off == 0x1000) { u64 cur = g_gs_priv[off / 8]; cur &= ~(v & 0x1F); if (v & 0x200) cur = 0x551B0000; g_gs_priv[off / 8] = cur; return; }
    g_gs_priv[off / 8] = v;
}

static bool in_ee(u32 a)  { return (a & 0xFFFF0000u) == 0x10000000u; }
static bool in_gs(u32 a)  { return (a & 0xFFFFE000u) == 0x12000000u; }
static u8* vu_space(u32 a) {
    if (a >= 0x11000000 && a < 0x11001000) return g_vu0_micro + (a & 0xFFF);
    if (a >= 0x11004000 && a < 0x11005000) return g_vu0_mem + (a & 0xFFF);
    if (a >= 0x11008000 && a < 0x1100C000) return g_vu1_micro + (a & 0x3FFF);
    if (a >= 0x1100C000 && a < 0x11010000) return g_vu1_mem + (a & 0x3FFF);
    return nullptr;
}
static void unmapped(const char* what, u32 a) {
    static int n = 0;
    if (n++ < 50) LOG("unmapped %s at %08X", what, a);
}

static u32 phys(u32 a) { return (a >= 0xA0000000u && a < 0xC0000000u) ? a & 0x1FFFFFFF : a; }

u32 hw_read32(u32 a) {
    a = phys(a);
    if (in_ee(a)) return ee_reg_read(a & 0xFFFF);
    if (in_gs(a)) return (u32)(gs_priv_read(a & ~7u) >> ((a & 4) * 8));
    if (u8* p = vu_space(a)) { u32 v; memcpy(&v, p, 4); return v; }
    if (a == 0x1000F130 || a == 0x1000F430 || a == 0x1000F440) return 0;  // SIO / MCH
    if ((a & 0xFFFF0000u) == 0x1F800000u) return 0;   // IOP space mirror
    unmapped("read32", a); return 0;
}
void hw_write32(u32 a, u32 v) {
    a = phys(a);
    if (in_ee(a)) { ee_reg_write(a & 0xFFFF, v); return; }
    if (in_gs(a)) { u64 cur = g_gs_priv[(a & 0x1FF8) / 8]; int sh = (a & 4) * 8; cur = (cur & ~(0xFFFFFFFFull << sh)) | ((u64)v << sh); gs_priv_write(a & ~7u, cur); return; }
    if (u8* p = vu_space(a)) { memcpy(p, &v, 4); return; }
    if (a == 0x1000F180) { putc((int)v, stdout); return; }  // KPUTCHAR
    unmapped("write32", a);
}
u64 hw_read64(u32 a) {
    a = phys(a);
    if (in_gs(a)) return gs_priv_read(a);
    if (u8* p = vu_space(a)) { u64 v; memcpy(&v, p, 8); return v; }
    return (u64)hw_read32(a) | ((u64)hw_read32(a + 4) << 32);
}
void hw_write64(u32 a, u64 v) {
    a = phys(a);
    if (in_gs(a)) { gs_priv_write(a, v); return; }
    if (u8* p = vu_space(a)) { memcpy(p, &v, 8); return; }
    hw_write32(a, (u32)v); hw_write32(a + 4, (u32)(v >> 32));
}
void hw_read128(u32 a, R128* v) {
    a = phys(a);
    if (u8* p = vu_space(a)) { memcpy(v, p, 16); return; }
    v->ud[0] = hw_read64(a); v->ud[1] = hw_read64(a + 8);
}
void hw_write128(u32 a, const R128* v) {
    a = phys(a);
    if (u8* p = vu_space(a)) { memcpy(p, v, 16); return; }
    if (a == 0x10006000) { gif_path_write(3, (const u8*)v, 1); return; }  // GIF FIFO
    if (a == 0x10005000) { vif_write(1, (const u8*)v, 1); return; }       // VIF1 FIFO
    if (a == 0x10004000) { vif_write(0, (const u8*)v, 1); return; }       // VIF0 FIFO
    if (a == 0x10007010) return;                                      // IPU in FIFO
    hw_write64(a, v->ud[0]); hw_write64(a + 8, v->ud[1]);
}
u16 hw_read16(u32 a) { return (u16)(hw_read32(a & ~3u) >> ((a & 2) * 8)); }
u8  hw_read8(u32 a)  { return (u8)(hw_read32(a & ~3u) >> ((a & 3) * 8)); }
void hw_write16(u32 a, u16 v) { u32 cur = hw_read32(a & ~3u); int sh = (a & 2) * 8; hw_write32(a & ~3u, (cur & ~(0xFFFFu << sh)) | ((u32)v << sh)); }
void hw_write8(u32 a, u8 v)   { u32 cur = hw_read32(a & ~3u); int sh = (a & 3) * 8; hw_write32(a & ~3u, (cur & ~(0xFFu << sh)) | ((u32)v << sh)); }

// ------------------------------------------------------------------ COP0 / COP2 control
u32 ee_mfc0(Ctx* c, int reg) {
    if (reg == 9) return (u32)(rt_time_us() * 294);   // Count @ 294.912 MHz
    if (reg == 15) return 0x2E20;                      // PRId
    return c->cop0[reg];
}
void ee_mtc0(Ctx* c, int reg, u32 v) { c->cop0[reg] = v; }

u32 vu0_cfc2(Ctx* c, int reg) {
    switch (reg) {
    case 20: { u32 v; memcpy(&v, &c->R, 4); return v; }
    case 21: { u32 v; memcpy(&v, &c->I, 4); return v; }
    case 22: { u32 v; memcpy(&v, &c->Q, 4); return v; }
    case 29: return 0;  // VPU-STAT: VU0/VU1 idle
    }
    return reg < 16 ? (c->vi[reg] & 0xFFFF) : c->vi[reg];
}
void vu0_ctc2(Ctx* c, int reg, u32 v) {
    switch (reg) {
    case 0: return;
    case 20: memcpy(&c->R, &v, 4); return;
    case 21: memcpy(&c->I, &v, 4); return;
    case 22: memcpy(&c->Q, &v, 4); return;
    case 31: vu_run(g_vu1, (v & 0xFFFF) * 8); return;   // CMSAR1: start VU1
    }
    c->vi[reg] = reg < 16 ? (v & 0xFFFF) : v;
}
void vu0_callms(Ctx* c, u32 addr) {
    static bool dumped = false;
    static const bool dumpvu = getenv("CT3_DUMPVU") != nullptr;
    if (!dumped && dumpvu) {
        dumped = true;
        FILE* f = fopen("vu0_micro.bin", "wb"); if (f) { fwrite(g_vu0_micro, 1, sizeof g_vu0_micro, f); fclose(f); }
        f = fopen("vu1_micro.bin", "wb"); if (f) { fwrite(g_vu1_micro, 1, sizeof g_vu1_micro, f); fclose(f); }
    }
    vu0_bind_ctx(c);
    vu_run(g_vu0, addr);
}

// Debug: describe the MFIFO ring state (called when a polling loop keeps spinning).
void mfifo_debug(const char* why) {
    u32 tadr = REG(0x9030), wp = REG(0xD010);
    u64 tag = 0; memcpy(&tag, dma_ptr(ring_wrap(tadr), false), 8);
    LOG("MFIFO [%s]: D_CTRL=%08X ch1 CHCR=%08X TADR=%08X  fromSPR MADR=%08X  RBOR=%08X RBSR=%08X  tag@TADR=%016llX (qwc=%u id=%u)",
        why, REG(0xE000), REG(0x9000), tadr, wp, REG(0xE050), REG(0xE040), (unsigned long long)tag,
        (u32)(tag & 0xFFFF), (u32)((tag >> 28) & 7));
}
