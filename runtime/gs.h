// Graphics Synthesizer interface: the GIF hands register writes and image data to the GS.
#pragma once
#include "ee.h"

void gs_write_reg(u32 reg, u64 value);      // GS general register write (PRIM, RGBAQ, XYZ2, ...)
void gs_image_qword(const u8* qw);           // IMAGE-mode transfer data (texture / framebuffer upload)
void gs_frame_end();                         // called once per vblank: builds and presents the frame
struct GsStats { u64 packets, regs, prims, prims_drawn, verts, image_qw; };
GsStats gs_stats();
void gs_count_packet();
