// VU0 / VU1 micro-mode interpreter.
#pragma once
#include "ee.h"

struct VU {
    int unit = 0;
    // Register file. VU0 points these at the calling thread's Ctx (macro mode shares regs).
    R128* vf = nullptr;
    u32*  vi = nullptr;          // 0..15 integer, 16..31 control (18 = clip)
    float* acc = nullptr;
    float* Q = nullptr; float* I = nullptr; float* P = nullptr; float* R = nullptr;
    u8* mem = nullptr;  u32 mem_mask = 0;     // data memory (bytes), mask for wrap
    u8* micro = nullptr; u32 micro_mask = 0;  // micro memory
    u32 mac = 0, status = 0;
    u32 pc = 0;                  // byte address in micro memory
    // VU1 only
    u32 top = 0, itop = 0;
    // timing model: one pair per cycle, stalls on register hazards (4-cycle FMAC latency),
    // MAC/status/clip flags become visible 4 cycles after the instruction that sets them,
    // Q/P results arrive after the DIV/EFU latency.
    u64 cycle = 0;
    u64 vf_ready[32][4] = {};
    u64 vf_ready_max[32] = {};   // latest vf_ready of any component (fast no-stall check)
    u32 clip_latest = 0;               // clip value including not-yet-visible CLIP results
    struct FlagEvt { u64 ready; u32 mac; u32 clip; u8 kind; };  // kind: 1 = MAC/status, 2 = clip
    FlagEvt fq[64]; int fq_head = 0, fq_n = 0;
    float q_pending = 0; u64 q_ready = 0; bool q_pend = false;
    float p_pending = 0; u64 p_ready = 0; bool p_pend = false;
    u64 steps = 0;
};

extern VU g_vu0, g_vu1;
void vu_init();
void vu_run(VU& vu, u32 start_pc);        // run until the E bit (plus its delay slot)
void vu0_bind_ctx(Ctx* c);                // point VU0's register file at a thread context
void gif_path1_kick(const u8* vu1mem, u32 addr);  // XGKICK (implemented in hw.cpp)
