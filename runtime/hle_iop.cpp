// High-level replacements for the IOP-facing SDK libraries (SIF, CD, pad, memory card,
// file I/O, sound). The recompiler swaps the original function bodies for these
// (see overrides.txt). Arguments: a0-a3 = r4-r7, a4-a7 = r8-r11 (EABI). Result in v0.
#include "runtime.h"
#include "iop.h"
#include "recomp_funcs.h"
#include <map>

u32 iop_heap_alloc(u32 size);
void iop_heap_free(u32 addr);

long host_read(int fd, void* dst, u32 n);
long host_seek(int fd, s32 off, int whence);
void host_close(int fd);

#define ARG(n) ((u32)c->r[4 + (n)].ud[0])
#define RET(v) (c->r[2].ud[0] = S32((u32)(v)))
#define HLE(name) void hle_##name(Ctx* c)
#define TRACE(...) do { if (g_cfg.trace_hle) LOG(__VA_ARGS__); } while (0)

static std::string guest_str(u32 a) {
    std::string s;
    for (int i = 0; i < 1024; i++) { char ch = (char)rd8(a + i); if (!ch) break; s += ch; }
    return s;
}
static void guest_write(u32 dst, const void* src, u32 n) { for (u32 i = 0; i < n; i++) wr8(dst + i, ((const u8*)src)[i]); }

// ------------------------------------------------------------------ SIF / IOP
static u32 g_iop_heap = 0x00100000;
static int g_next_module = 1;

HLE(sceSifInitRpc)        { RET(0); }
HLE(sceSifExitRpc)        { RET(0); }
HLE(sceSifInitCmd)        { RET(0); }
HLE(sceSifResetIop)       { RET(1); }
HLE(sceSifRebootIop)      { TRACE("sceSifRebootIop(%s)", guest_str(ARG(0)).c_str()); RET(1); }
HLE(sceSifSyncIop)        { RET(1); }
HLE(sceSifIsAliveIop)     { RET(1); }
HLE(sceSifLoadFileReset)  { RET(0); }
HLE(sceSifInitIopHeap)    { RET(0); }
HLE(sceSifAllocIopHeap)   { if (iop_enabled()) { RET(iop_heap_alloc(ARG(0))); return; } u32 a = g_iop_heap; g_iop_heap += (ARG(0) + 63) & ~63u; RET(a); }
HLE(sceSifFreeIopHeap)    { if (iop_enabled()) iop_heap_free(ARG(0)); RET(0); }
HLE(sceSifLoadIopHeap)    { RET(0); }
// sceSifLoadModule(path, arg_len, args): args are NUL-separated strings
static std::string module_args(u32 len, u32 p) { std::string a; for (u32 i = 0; i < len && i < 256; i++) a += (char)rd8(p + i); return a; }
HLE(sceSifLoadModule)     {
    std::string p = guest_str(ARG(0)), a = module_args(ARG(1), ARG(2));
    std::string shown = a; for (auto& ch : shown) if (!ch) ch = ' ';
    if (iop_load_module(p, a)) LOG("IOP module: %s [%s] (emulated)", p.c_str(), shown.c_str()); else LOG("IOP module: %s (HLE, not loaded)", p.c_str());
    RET(g_next_module++);
}
HLE(sceSifLoadStartModule){ std::string p = guest_str(ARG(0)); if (iop_load_module(p, "")) LOG("IOP module: %s (emulated)", p.c_str()); else LOG("IOP module: %s (HLE, not loaded)", p.c_str()); RET(g_next_module++); }
// sceSifDmaData: src (EE) +0, dest (IOP) +4, size +8, attr +12
HLE(sceSifSetDma)         {
    if (iop_enabled()) for (u32 i = 0; i < ARG(1); i++) { u32 t = ARG(0) + i * 16; iop_dma_from_ee(rd32(t), rd32(t + 4), rd32(t + 8)); }
    static u32 id = 1; RET(id++);
}
HLE(sceSifDmaStat)        { RET(-1); }
HLE(sceSifCheckStatRpc)   { RET(0); }
HLE(sceSifWriteBackDCache){ RET(0); }

// sceSifClientData: rpcd(16) | command +16 | buff +20 | cbuff +24 | end_function +28 | end_param +32 | serve +36
HLE(sceSifBindRpc) {
    u32 cd = ARG(0), sid = ARG(1);
    TRACE("sceSifBindRpc(sid=%08X)", sid);
    wr32(cd + 16, sid);           // remember the server id for CallRpc
    if (iop_enabled() && (sid & 0xFFFFFFF0u) != 0x53554E40u) iop_wait_server(sid);   // FSYS stays high-level
    wr32(cd + 36, 0x00001000);    // non-zero "serve" pointer == bound
    RET(0);
}

// Hook point for emulating individual IOP RPC servers (CD, sound driver, ...).
static void iop_rpc(u32 sid, u32 fno, u32 send, u32 ssize, u32 recv, u32 rsize) {
    // Capcom's IOP file-system module (FSYS_IOP.IRX, servers 'SUNA' 0x53554E4x):
    // fno 'SUNA' on server 0x53554E41 = get file size; send = file name, recv[0] = size.
    if (sid == 0x53554E41 && fno == 0x53554E41 && recv && rsize >= 4) {
        std::string name = guest_str(send);
        u32 lsn = 0, size = 0;
        bool ok = disc_find(name, &lsn, &size);
        for (u32 i = 0; i < rsize; i++) wr8(recv + i, 0);
        wr32(recv + 0, ok ? size : 0xFFFFFFFFu);
        if (rsize >= 8) wr32(recv + 4, ok ? lsn : 0);
        TRACE("FSYS get size %s -> %s %u", name.c_str(), ok ? "ok" : "missing", size);
        return;
    }
    static std::map<u64, int> seen;
    if (seen[((u64)sid << 32) | fno]++ == 0)
        LOG("IOP RPC sid=%08X fno=%u send=%u bytes recv=%u bytes (unhandled, zero reply)", sid, fno, ssize, rsize);
    (void)send;
    if (recv && rsize) for (u32 i = 0; i < rsize; i++) wr8(recv + i, 0);
}

HLE(sceSifCallRpc) {
    u32 cd = ARG(0), fno = ARG(1), send = ARG(3), ssize = ARG(4), recv = ARG(5), rsize = ARG(6);
    u32 endfn = ARG(7);
    u32 sid = rd32(cd + 16);
    if (iop_enabled() && (sid & 0xFFFFFFF0u) != 0x53554E40u) iop_wait_server(sid);
    if (iop_has_server(sid)) {
        iop_call_rpc(sid, fno, send, ssize, recv, rsize);
    } else iop_rpc(sid, fno, send, ssize, recv, rsize);
    if ((sid & 0xFFFFFFF0u) == 0x77777770u && !iop_has_server(sid)) {
        // Capcom sound driver: when the IOP finishes a command it calls back into the EE,
        // which clears the "command busy" bits in the CPCMDCALLBACK word (gp+0x4410).
        u32 flag = (u32)c->r[28].ud[0] + 0x4410;
        wr32(flag, rd32(flag) & ~3u);
        // The driver reports its state in a status block at gp+0x4450 (CpGetEEIOPStatus).
        u32 status = (u32)c->r[28].ud[0] + 17488;
        if (sid == 0x77777777 && fno == 0x2B0000) {
            // ADS (streamed music/voice) start: report the stream as opened and read, which
            // lets the game release its CD lock and carry on loading the scene.
            wr32(status + 64, rd32(status + 64) | 2u);
            TRACE("sound driver: ADS stream start acknowledged");
        }
    }
    if (endfn) {  // completion callback(end_param); end_param is the 9th arg, passed on the stack
        Ctx saved = *c;
        c->r[4].ud[0] = S32(rd32((u32)c->r[29].ud[0]));  // TODO: verify MW EABI stack slot
        rt_call(c, endfn);
        *c = saved;
    }
    RET(0);
}

// ------------------------------------------------------------------ CD
HLE(sceCdInit)       { RET(1); }
HLE(sceCdMmode)      { RET(1); }
HLE(sceCdDiskReady)  { RET(2); }   // SCECdComplete
HLE(sceCdNcmdDiskReady) { RET(2); }
HLE(sceCdSync)       { RET(0); }   // finished
HLE(sceCdSyncS)      { RET(0); }
HLE(sceCdGetError)   { RET(0); }
HLE(sceCdBreak)      { RET(1); }
HLE(sceCdCallback)   { RET(0); }
HLE(sceCdInitEeCB)   { RET(0); }
HLE(sceCdPOffCallback) { RET(0); }
HLE(sceCdDelayThread) { RET(0); }

// sceCdlFILE: lsn +0, size +4, name[16] +8, date[8] +24
HLE(sceCdSearchFile) {
    u32 fp = ARG(0); std::string name = guest_str(ARG(1));
    u32 lsn, size;
    if (!disc_find(name, &lsn, &size)) { LOG("sceCdSearchFile: %s not found", name.c_str()); RET(0); return; }
    wr32(fp + 0, lsn); wr32(fp + 4, size);
    TRACE("sceCdSearchFile(%s) -> lsn %u size %u", name.c_str(), lsn, size);
    RET(1);
}
HLE(sceCdLayerSearchFile) { c->r[5].ud[0] = c->r[5].ud[0]; hle_sceCdSearchFile(c); }

HLE(sceCdRead) {
    u32 lsn = ARG(0), n = ARG(1), buf = ARG(2);
    TRACE("sceCdRead(lsn=%u, sectors=%u, buf=%08X)", lsn, n, buf);
    std::string tmp((size_t)n * 2048, '\0');
    bool ok = disc_read_sectors(lsn, n, &tmp[0]);
    guest_write(buf, tmp.data(), n * 2048);
    RET(ok ? 1 : 0);
}

// Streaming (movies / audio): not implemented yet, report "no data".
// CD streaming (movies): reads are served straight from the disc image.
static u32 g_st_lsn = 0, g_st_bufmax = 64;
HLE(sceCdStInit)   { g_st_bufmax = ARG(0) ? ARG(0) : 64; RET(1); }
HLE(sceCdStStart)  { g_st_lsn = ARG(0); TRACE("sceCdStStart(%u)", ARG(0)); RET(1); }
HLE(sceCdStSeek)   { g_st_lsn = ARG(0); RET(1); }
HLE(sceCdStSeekF)  { g_st_lsn = ARG(0); RET(1); }
HLE(sceCdStStop)   { RET(1); }
HLE(sceCdStPause)  { RET(1); }
HLE(sceCdStResume) { RET(1); }
HLE(sceCdStStat)   { RET(g_st_bufmax); }
// sceCdStRead(sectors, buf, mode, err*)
HLE(sceCdStRead)   {
    u32 n = ARG(0), buf = ARG(1);
    std::string tmp((size_t)n * 2048, '\0');
    bool ok = disc_read_sectors(g_st_lsn, n, &tmp[0]);
    guest_write(buf, tmp.data(), n * 2048);
    g_st_lsn += n;
    if (ARG(3)) wr32(ARG(3), 0);
    RET(ok ? n : 0);
}
HLE(sceCdStream)   { RET(0); }

// ------------------------------------------------------------------ File I/O (fileio RPC)
HLE(sceOpen) {
    std::string p = guest_str(ARG(0));
    long fd = host_open(p, (int)ARG(1));
    if (fd < 0) LOG("sceOpen(%s) failed", p.c_str()); else TRACE("sceOpen(%s) = %ld", p.c_str(), fd);
    RET(fd);
}
HLE(sceClose) { host_close((int)ARG(0)); RET(0); }
HLE(sceLseek) { RET(host_seek((int)ARG(0), (s32)ARG(1), (int)ARG(2))); }
HLE(sceRead) {
    int fd = (int)ARG(0); u32 dst = ARG(1), n = ARG(2);
    std::string tmp(n, '\0');
    long got = host_read(fd, &tmp[0], n);
    if (got > 0) guest_write(dst, tmp.data(), (u32)got);
    RET(got);
}
HLE(sceWrite) {
    int fd = (int)ARG(0); u32 src = ARG(1), n = ARG(2);
    if (fd == 1 || fd == 2) { for (u32 i = 0; i < n; i++) fputc(rd8(src + i), stdout); fflush(stdout); }
    RET(n);
}
HLE(sceIoctl) { RET(0); }
HLE(sceFsInit) { RET(0); }
HLE(sceFsReset) { RET(0); }
HLE(sceDevctl) { RET(0); }
HLE(sceGetstat) {
    u32 lsn, size;
    if (!disc_find(guest_str(ARG(0)), &lsn, &size)) { RET(-1); return; }
    for (int i = 0; i < 64; i++) wr8(ARG(1) + i, 0);
    wr32(ARG(1) + 4, size);  // sce_stat.st_size
    RET(0);
}

// ------------------------------------------------------------------ Pad (input)
// Button state comes from the platform layer (SDL) later; for now: no buttons pressed.
u16 g_pad_buttons = 0xFFFF;  // active-low, PS2 layout
u8  g_pad_axes[4] = {0x80, 0x80, 0x80, 0x80};

HLE(scePadInit)      { RET(1); }
HLE(scePadInit2)     { RET(1); }
HLE(scePadEnd)       { RET(1); }
HLE(scePadPortOpen)  { RET(1); }
HLE(scePadPortClose) { RET(1); }
HLE(scePadGetState)  { RET(6); }   // scePadStateStable
HLE(scePadGetReqState) { RET(0); } // complete
HLE(scePadSetReqState) { RET(1); }
HLE(scePadInfoMode)  { u32 term = ARG(2); RET(term == 1 /*PAD_MODECURID*/ ? 7 : term == 2 ? 0 : 1); }
HLE(scePadSetMainMode) { RET(1); }
HLE(scePadInfoAct)   { RET(0); }
HLE(scePadInfoComb)  { RET(0); }
HLE(scePadSetActAlign) { RET(1); }
HLE(scePadSetActDirect) { RET(1); }
HLE(scePadInfoPressMode) { RET(1); }   // pressure-sensitive buttons supported
HLE(scePadEnterPressMode) { RET(1); }
HLE(scePadExitPressMode) { RET(1); }
HLE(scePadGetPortMax) { RET(2); }
HLE(scePadGetSlotMax) { RET(1); }
HLE(scePadGetFrameCount) { RET(g_frame_count); }
HLE(scePadRead) {
    u32 port = ARG(0), dst = ARG(2);
    static u32 calls = 0; if ((++calls % 600) == 1) TRACE("scePadRead #%u port=%u buttons=%04X", calls, port, g_pad_buttons);
    u8 d[32]; memset(d, 0, sizeof(d));
    u16 b = port == 0 ? g_pad_buttons : 0xFFFF;
    d[0] = 0;                // success
    d[1] = 0x79;             // DualShock 2, analog + pressure mode, 9 halfwords of data
    d[2] = (u8)b; d[3] = (u8)(b >> 8);   // byte 2: SELECT,L3,R3,START,UP,RIGHT,DOWN,LEFT; byte 3: L2,R2,L1,R1,TRI,CIR,CRS,SQR
    d[4] = g_pad_axes[0]; d[5] = g_pad_axes[1]; d[6] = g_pad_axes[2]; d[7] = g_pad_axes[3];
    // pressure bytes: right, left, up, down, triangle, circle, cross, square, L1, R1, L2, R2
    static const int bit[12] = {5, 7, 4, 6, 12, 13, 14, 15, 10, 11, 8, 9};
    for (int k = 0; k < 12; k++) d[8 + k] = (b & (1u << bit[k])) ? 0x00 : 0xFF;
    guest_write(dst, d, 32);
    RET(32);
}

// Memory card: see memcard.cpp

// ------------------------------------------------------------------ Sound (libsd remote)
// With the IOP emulated these run the game's own code (SIF DMA + RPC to SDRDRV).
HLE(sceSdRemoteInit) { if (iop_enabled()) { sceSdRemoteInit_018D2A68_orig(c); return; } RET(0); }
HLE(sceSdRemote)     { if (iop_enabled()) { sceSdRemote_018D2BD8_orig(c); return; } RET(0); }
HLE(sceSdTransToIOP) { if (iop_enabled()) { sceSdTransToIOP_018D2B18_orig(c); return; } RET(0); }
HLE(sceSdCallBack)   { RET(0); }

// EE-side RPC servers (the IOP sound driver calls back into the EE through one).
// sceSifRegisterRpc(sd, sid, func, buf, cfunc, cbuf, qd)
HLE(sceSifRegisterRpc) { ee_register_rpc_server(ARG(1), ARG(2), ARG(3), (u32)c->r[28].ud[0]); RET(0); }
HLE(sceSifSetRpcQueue) { RET(0); }
HLE(sceSifRpcLoop)     { void kernel_sleep_current(); for (;;) kernel_sleep_current(); }

// ------------------------------------------------------------------ misc
HLE(scePrintf) {
    // Only the format string is printed (no varargs expansion yet).
    fputs(guest_str(ARG(0)).c_str(), stdout); fflush(stdout); RET(0);
}
HLE(nop_ok) { RET(0); }

// ------------------------------------------------------------------ vsync
void kernel_wait_vblank();
HLE(VSync)  { kernel_wait_vblank(); RET(0); }

// ------------------------------------------------------------------ TTY / DECI2 (debug console)
HLE(sceTtyWrite) {
    u32 buf = ARG(0), len = ARG(1);
    if (len > 0x10000) len = 0x10000;
    for (u32 i = 0; i < len; i++) fputc(rd8(buf + i), stdout);
    fflush(stdout);
    RET(len);
}
HLE(sceTtyInit) { RET(1); }
HLE(sceTtyRead) { RET(0); }
HLE(sceSifAllocSysMemory) { u32 a = g_iop_heap; g_iop_heap += (ARG(1) + 255) & ~255u; RET(a); }  // (type, size, addr)
HLE(sceSifFreeSysMemory)  { RET(0); }
HLE(sceSifQueryMaxFreeMemSize)   { RET(0x00180000); }
HLE(sceSifQueryTotalFreeMemSize) { RET(0x00180000); }
HLE(sceSifQueryMemSize)          { RET(0x00200000); }
