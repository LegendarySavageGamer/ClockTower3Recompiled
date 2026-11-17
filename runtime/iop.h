// IOP (I/O processor) emulation for sound: an R3000A interpreter that runs the game's own
// sound modules (SNDDRV/LIBSD/MODHSYN/MODMIDI/MODMSIN/SDRDRV IRX) on top of a replacement
// IOP kernel written in C++, plus the SPU2 sound chip (spu2.cpp).
#pragma once
#include "runtime.h"
#include <string>

bool iop_enabled();                       // low-level IOP emulation is running
void iop_init();
// Load an IRX module (path as the EE passes it, e.g. "cdrom0:\\IOP\\LIBSD.IRX;1").
// Returns true if the module is one we run for real (false: keep the EE-side HLE).
bool iop_load_module(const std::string& path, const std::string& args);
// Advance the IOP and the SPU2 to the current wall-clock time.
void iop_sync();
// EE -> IOP RPC (sceSifCallRpc). Returns false if no IOP server has this id.
bool iop_call_rpc(u32 sid, u32 fno, u32 ee_send, u32 ssize, u32 ee_recv, u32 rsize);
bool iop_has_server(u32 sid);
bool iop_wait_server(u32 sid);          // runs the IOP until the server exists
// EE -> IOP DMA (sceSifSetDma with an IOP destination).
void iop_dma_from_ee(u32 ee_src, u32 iop_dst, u32 size);
// EE-side RPC servers that the IOP calls (registered by the game's EE code).
void ee_register_rpc_server(u32 sid, u32 func, u32 buf, u32 gp);

// IOP memory (for spu2.cpp)
u8* iop_ram();
const u32 IOP_RAM_SIZE = 2u << 20;
// Interrupt lines (intrman numbering): 9 = SPU2, 36 = DMA ch4 (SPU2 core0), 40 = DMA ch7 (core1)
void iop_raise_intr(int line);
u64 iop_cycles();
void iop_schedule(u64 at_cycle, int what);   // what: event id handled by iop_event()

// SPU2 (spu2.cpp)
void spu2_init();
u16 spu2_read(u32 off);
void spu2_write(u32 off, u16 v);
void spu2_dma_start(int core, u32 madr, u32 bytes, bool to_spu);   // IOP DMA ch4/ch7 kick
void spu2_run(u32 samples);              // generate this many 48 kHz stereo samples
void spu2_event(int what);
// audio output (platform.cpp)
void audio_push(const s16* stereo, u32 frames);
