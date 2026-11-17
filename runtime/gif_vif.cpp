// GIF (3 paths into the GS) and VIF0/VIF1 (DMA front-ends of the vector units).
// Both are streaming state machines, so packets may be split across DMA tags.
#include "runtime.h"
#include "gs.h"
#include "vu.h"
#include <vector>
#include <cstdlib>
#include <algorithm>
#include <string>

extern u8 g_vu0_mem[0x1000], g_vu0_micro[0x1000], g_vu1_mem[0x4000], g_vu1_micro[0x4000];

// ================================================================== GIF
struct GifPath {
    u32 nloop = 0, nreg = 0, flg = 0, reg_idx = 0;
    u64 regs = 0;
    bool eop = false, active = false;

    // Feeds one qword. Returns true when a packet with EOP has been completed.
    bool feed(const u8* q) {
        if (!active) {
            u64 t0, t1; memcpy(&t0, q, 8); memcpy(&t1, q + 8, 8);
            nloop = t0 & 0x7FFF; eop = (t0 >> 15) & 1;
            bool pre = (t0 >> 46) & 1; u32 prim = (t0 >> 47) & 0x7FF;
            flg = (t0 >> 58) & 3; nreg = (t0 >> 60) & 15; if (nreg == 0) nreg = 16;
            regs = t1; reg_idx = 0;
            gs_count_packet();
            if (pre && flg == 0) gs_write_reg(0x00, prim);
            active = nloop != 0;
            return !active && eop;
        }
        if (flg == 0) {           // PACKED
            u64 lo, hi; memcpy(&lo, q, 8); memcpy(&hi, q + 8, 8);
            u32 r = (regs >> (reg_idx * 4)) & 15;
            packed(r, lo, hi);
            if (++reg_idx == nreg) { reg_idx = 0; nloop--; }
        } else if (flg == 1) {    // REGLIST: two 64-bit register values per qword
            for (int h = 0; h < 2 && nloop; h++) {
                u64 v; memcpy(&v, q + h * 8, 8);
                u32 r = (regs >> (reg_idx * 4)) & 15;
                if (r != 0xE) gs_write_reg(r, v);
                if (++reg_idx == nreg) { reg_idx = 0; nloop--; }
            }
        } else {                  // IMAGE
            gs_image_qword(q);
            nloop--;
        }
        if (nloop == 0) { active = false; return eop; }
        return false;
    }

    // PACKED-mode register formats (see GS manual "PACKED mode")
    void packed(u32 r, u64 lo, u64 hi) {
        switch (r) {
        case 0x0: gs_write_reg(0x00, lo); break;                                        // PRIM
        case 0x1: {                                                                     // RGBAQ
            u64 rr = lo & 0xFF, g = (lo >> 32) & 0xFF, b = hi & 0xFF, a = (hi >> 32) & 0xFF;
            gs_write_reg(0x01, rr | (g << 8) | (b << 16) | (a << 24) | ((u64)stq_q << 32));
            break; }
        case 0x2: {                                                                     // ST (+Q saved for RGBAQ)
            stq_q = (u32)hi;
            gs_write_reg(0x02, lo);
            break; }
        case 0x3: gs_write_reg(0x03, (lo & 0x3FFF) | (((lo >> 32) & 0x3FFF) << 16)); break;  // UV
        case 0x4: {                                                                     // XYZF2/3
            u64 x = lo & 0xFFFF, y = (lo >> 32) & 0xFFFF, z = (hi >> 4) & 0xFFFFFF, f = (hi >> 36) & 0xFF;
            bool adc = (hi >> 47) & 1;
            gs_write_reg(adc ? 0x0C : 0x04, x | (y << 16) | (z << 32) | (f << 56));
            break; }
        case 0x5: {                                                                     // XYZ2/3
            u64 x = lo & 0xFFFF, y = (lo >> 32) & 0xFFFF, z = hi & 0xFFFFFFFF;
            bool adc = (hi >> 47) & 1;
            gs_write_reg(adc ? 0x0D : 0x05, x | (y << 16) | (z << 32));
            break; }
        case 0xA: gs_write_reg(0x0A, (hi >> 36) & 0xFF); break;                         // FOG
        case 0xE: gs_write_reg((u32)hi & 0x7F, lo); break;                              // A+D
        case 0xF: break;                                                                // NOP
        default: gs_write_reg(r, lo); break;                                            // TEX0_1/2, CLAMP, XYZF3...
        }
    }
    u32 stq_q = 0x3F800000;
};

static GifPath g_gif[4];
u64 g_vif_cmd_hist[2][128];
u64 g_xgkicks = 0;  // index 1..3 = PATH1..3

void gif_path_write(int path, const u8* data, u32 qwc) {
    TScope ts_(T_GS);
    GifPath& p = g_gif[path];
    for (u32 i = 0; i < qwc; i++) p.feed(data + i * 16);
}

// XGKICK: VU1 sends the GIF packet at addr (bytes) in its data memory.
void gif_path1_kick(const u8* vu1mem, u32 addr) {
    TScope ts_(T_GS);
    g_xgkicks++;
    static const char* kl = getenv("CT3_KICKLOG");
    if (kl && g_frame_count == (u32)atoi(kl)) {
        u64 t0; memcpy(&t0, vu1mem + (addr & 0x3FF0), 8);
        float f[4]; memcpy(f, vu1mem + ((addr + 32) & 0x3FF0), 16);
        u32 w[4]; memcpy(w, vu1mem + ((addr + 32) & 0x3FF0), 16);
        LOG("XGKICK @%04X tag nloop=%u eop=%u pre=%u prim=%03X flg=%u nreg=%u regs=%08X%08X  qw2=%08X %08X %08X %08X",
            addr, (u32)(t0 & 0x7FFF), (u32)((t0 >> 15) & 1), (u32)((t0 >> 46) & 1), (u32)((t0 >> 47) & 0x7FF),
            (u32)((t0 >> 58) & 3), (u32)((t0 >> 60) & 15), *(u32*)(vu1mem + ((addr + 12) & 0x3FF0) + 0), *(u32*)(vu1mem + (addr & 0x3FF0) + 8),
            w[0], w[1], w[2], w[3]);
        (void)f;
    }
    GifPath& p = g_gif[1];
    p.active = false;
    for (int guard = 0; guard < 2048; guard++) {
        if (p.feed(vu1mem + (addr & 0x3FF0))) break;
        addr += 16;
    }
}

// ================================================================== VIF
struct Vif {
    int unit;
    u32 cl = 1, wl = 1, mode = 0, mask = 0, row[4] = {0}, col[4] = {0};
    u32 offset = 0, base = 0, tops = 0, top = 0, itop = 0, itops = 0, mark = 0;
    bool dbf = false;
    std::vector<u32> buf; size_t rd = 0;   // pending input words

    u8* mem()   { return unit ? g_vu1_mem : g_vu0_mem; }
    u32 memq()  { return unit ? 0x400 : 0x100; }          // memory size in qwords
    u8* micro() { return unit ? g_vu1_micro : g_vu0_micro; }
    u32 micro_size() { return unit ? 0x4000 : 0x1000; }
    VU& vu()    { return unit ? g_vu1 : g_vu0; }

    void start_vu(u32 addr_bytes, bool cont) {
        if (unit == 1) {
            top = tops; itop = itops;
            g_vu1.top = top; g_vu1.itop = itop;
            dbf = !dbf;
            tops = base + (dbf ? offset : 0);
        } else {
            vu0_bind_ctx(kernel_current_ctx());
        }
        vu_run(vu(), cont ? vu().pc : addr_bytes);
    }

    // Number of input words an UNPACK consumes.
    u32 unpack_words(u32 cmd, u32 num) {
        u32 vn = (cmd >> 2) & 3, vl = cmd & 3;
        u32 n = num ? num : 256;
        u32 vecs = n;
        if (wl > cl && cl > 0) vecs = (n / wl) * cl + std::min(n % wl, cl);   // filling write
        u32 bits = (vn == 3 && vl == 3) ? 16 : (32 >> vl) * (vn + 1);
        return (vecs * bits + 31) / 32;
    }

    void unpack(u32 cmd, u32 imm, u32 num, const u32* data) {
        u32 vn = (cmd >> 2) & 3, vl = cmd & 3;
        bool masked = (cmd >> 4) & 1, usn = (imm >> 14) & 1, flg = (imm >> 15) & 1;
        u32 addr = imm & (unit ? 0x3FF : 0xFF);
        if (flg && unit == 1) addr += tops;
        u32 n = num ? num : 256;
        bool v45 = (vn == 3 && vl == 3);
        u32 esize = 32 >> vl;                 // element size in bits
        u32 elems = v45 ? 1 : vn + 1;
        const u8* bytes = (const u8*)data;
        u32 bitpos = 0;
        u32 cyc = 0;                          // position within the write cycle
        u32 qw = addr;
        u32 CL = cl ? cl : 1, WL = wl ? wl : 1;
        for (u32 i = 0; i < n; i++) {
            bool fill = (WL > CL) && (cyc >= CL);
            u32 v[4] = {0, 0, 0, 0};
            if (!fill) {
                u32 e[4] = {0, 0, 0, 0};
                if (v45) {
                    u16 x; memcpy(&x, bytes + bitpos / 8, 2); bitpos += 16;
                    e[0] = (x & 0x1F) << 3; e[1] = ((x >> 5) & 0x1F) << 3; e[2] = ((x >> 10) & 0x1F) << 3; e[3] = ((x >> 15) & 1) << 7;
                    elems = 4;
                } else {
                    for (u32 k = 0; k < elems; k++) {
                        u32 raw;
                        if (esize == 32) memcpy(&raw, bytes + bitpos / 8, 4);
                        else if (esize == 16) { u16 h; memcpy(&h, bytes + bitpos / 8, 2); raw = usn ? h : (u32)(s32)(s16)h; }
                        else { u8 b = bytes[bitpos / 8]; raw = usn ? b : (u32)(s32)(s8)b; }
                        e[k] = raw; bitpos += esize;
                    }
                }
                if (vn == 0 && !v45) { v[0] = v[1] = v[2] = v[3] = e[0]; }           // S: broadcast
                else if (vn == 1) { v[0] = e[0]; v[1] = e[1]; v[2] = e[0]; v[3] = e[1]; } // V2
                else if (vn == 2) { v[0] = e[0]; v[1] = e[1]; v[2] = e[2]; v[3] = 0; }    // V3
                else { v[0] = e[0]; v[1] = e[1]; v[2] = e[2]; v[3] = e[3]; }               // V4 / V4-5
            }
            R128* dst = (R128*)(mem() + ((qw % memq()) * 16));
            u32 mrow = std::min(cyc, 3u);
            for (int k = 0; k < 4; k++) {
                u32 m = masked ? (mask >> ((mrow * 4 + k) * 2)) & 3 : 0;
                if (fill && m == 0) m = 1;          // filling writes take the row register
                switch (m) {
                case 0:
                    if (mode == 1) dst->uw[k] = v[k] + row[k];
                    else if (mode == 2) { row[k] += v[k]; dst->uw[k] = row[k]; }
                    else dst->uw[k] = v[k];
                    break;
                case 1: dst->uw[k] = row[k]; break;
                case 2: dst->uw[k] = col[mrow]; break;
                case 3: break;                      // write protect
                }
            }
            // advance destination following the CYCLE register
            qw++; cyc++;
            if (CL >= WL) { if (cyc == WL) { qw += CL - WL; cyc = 0; } }
            else          { if (cyc == WL) cyc = 0; }
        }
    }

    // Process as many complete VIF commands as the buffer holds.
    void run() {
        for (;;) {
            size_t avail = buf.size() - rd;
            if (avail == 0) break;
            u32 code = buf[rd];
            u32 cmd = (code >> 24) & 0x7F, num = (code >> 16) & 0xFF, imm = code & 0xFFFF;
            bool irq = code >> 31;
            u32 need = 0;
            if ((cmd & 0x60) == 0x60) need = unpack_words(cmd, num);
            else switch (cmd) {
                case 0x20: need = 1; break;
                case 0x30: case 0x31: need = 4; break;
                case 0x4A: need = (num ? num : 256) * 2; break;
                case 0x50: case 0x51: need = (imm ? imm : 65536) * 4; break;
            }
            if (avail < 1 + need) break;    // wait for more data
            const u32* d = &buf[rd + 1];
            g_vif_cmd_hist[unit][cmd]++;
            if ((cmd & 0x60) == 0x60) unpack(cmd, imm, num, d);
            else switch (cmd) {
                case 0x00: break;                                           // NOP
                case 0x01: cl = imm & 0xFF; wl = (imm >> 8) & 0xFF; break;  // STCYCL
                case 0x02: if (unit) { offset = imm & 0x3FF; dbf = false; tops = base; } break; // OFFSET
                case 0x03: if (unit) base = imm & 0x3FF; break;             // BASE
                case 0x04: itops = imm & 0x3FF; break;                      // ITOP
                case 0x05: mode = imm & 3; break;                           // STMOD
                case 0x06: break;                                           // MSKPATH3
                case 0x07: mark = imm; break;                               // MARK
                case 0x10: case 0x11: case 0x13: break;                     // FLUSHE / FLUSH / FLUSHA
                case 0x14: case 0x15: start_vu(imm * 8, false); break;      // MSCAL / MSCALF
                case 0x17: start_vu(0, true); break;                        // MSCNT
                case 0x20: mask = d[0]; break;                              // STMASK
                case 0x30: memcpy(row, d, 16); break;                       // STROW
                case 0x31: memcpy(col, d, 16); break;                       // STCOL
                case 0x4A: {                                                // MPG
                    u32 n = num ? num : 256;
                    for (u32 k = 0; k < n; k++)
                        memcpy(micro() + (((imm + k) * 8) % micro_size()), d + k * 2, 8);
                    break; }
                case 0x50: case 0x51:                                       // DIRECT / DIRECTHL -> PATH2
                    gif_path_write(2, (const u8*)d, imm ? imm : 65536);
                    break;
                default: {
                    static int warned = 0;
                    if (warned++ < 20) LOG("VIF%d: unknown command %02X (code %08X)", unit, cmd, code);
                    break; }
            }
            rd += 1 + need;
            if (irq) kernel_raise_intc(unit ? 5 : 4);   // VIF0 / VIF1 interrupt
        }
        if (rd == buf.size()) { buf.clear(); rd = 0; }
        else if (rd > 65536) { buf.erase(buf.begin(), buf.begin() + rd); rd = 0; }
    }

    void write(const u8* data, u32 words) {
        size_t old = buf.size();
        buf.resize(old + words);
        memcpy(&buf[old], data, (size_t)words * 4);
        run();
    }
};

static Vif g_vif[2] = {Vif{0}, Vif{1}};

void vif_write(int unit, const u8* data, u32 qwc) { g_vif[unit].write(data, qwc * 4); }
void vif_write_words(int unit, const u8* data, u32 words) { g_vif[unit].write(data, words); }
u32 vif_read_reg(int unit, u32 off) {
    Vif& v = g_vif[unit];
    switch (off) {
    case 0x00: return 0;                                     // STAT: idle, FIFO empty
    case 0x10: return v.mark;  // (FBRST reads as 0 on hardware; MARK is at 0x50)
    case 0x50: return v.mark;
    case 0x60: return v.cl | (v.wl << 8);                    // CYCLE
    case 0x70: return v.mode;
    case 0x80: return 0;                                     // NUM
    case 0x90: return v.mask;
    case 0xA0: return 0;                                     // CODE
    case 0xB0: return v.itops;
    case 0xC0: return v.base;
    case 0xD0: return v.offset;
    case 0xE0: return v.tops;
    case 0xF0: return v.itop;
    case 0x100: return v.top;
    }
    if (off >= 0x200 && off < 0x240) return v.row[(off - 0x200) / 16];
    if (off >= 0x300 && off < 0x340) return v.col[(off - 0x300) / 16];
    return 0;
}

void vif_debug_dump() {
    for (int u = 0; u < 2; u++) {
        std::string line;
        for (int k = 0; k < 128; k++) if (g_vif_cmd_hist[u][k]) { char b[32]; snprintf(b, sizeof b, " %02X:%llu", k, (unsigned long long)g_vif_cmd_hist[u][k]); line += b; }
        LOG("VIF%d commands:%s  (pending words %zu)", u, line.c_str(), g_vif[u].buf.size() - g_vif[u].rd);
    }
    LOG("XGKICKs: %llu  VU1 steps: %llu  VU0 steps: %llu", (unsigned long long)g_xgkicks,
        (unsigned long long)g_vu1.steps, (unsigned long long)g_vu0.steps);
}
