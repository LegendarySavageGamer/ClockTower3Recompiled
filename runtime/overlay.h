// PC overlay: text and panels drawn at the window's own resolution on top of the game picture
// (version/credit line, PC SETTINGS menu, performance readout, notices).
//
// Each presented frame the overlay content is described as a list of drawing commands; the
// RGBA canvas (premultiplied alpha, R in the low byte) is only re-rendered when that list
// changes, so a static overlay costs nothing per frame.
#pragma once
#include "runtime.h"
#include <string>

enum { OV_LEFT = 0, OV_CENTER = 1, OV_RIGHT = 2 };
enum { OV_SERIF = 0, OV_SERIF_BOLD = 1, OV_SANS = 2 };

// drawing commands (valid while building, i.e. inside overlay_render's callbacks)
void ov_fill(int x, int y, int w, int h, u32 rgba);                    // rgba: straight alpha, R low
void ov_frame(int x, int y, int w, int h, int t, u32 rgba);            // outline of thickness t
void ov_text(int x, int y, int w, int h, const std::string& s, int px, int font, u32 rgba, int align, bool shadow = true);
int  ov_text_width(const std::string& s, int px, int font);

// Builds the overlay for a window of cw x ch pixels. Returns the canvas (cw*ch RGBA) and sets
// *changed when it differs from the previous call. Returns nullptr when nothing is drawn.
const u32* overlay_render(int cw, int ch, bool* changed);

// Short message shown for a few seconds at the top of the screen.
void overlay_notice(const std::string& s, int seconds = 4);

// Frame timing (diagnostics): called once per presented frame; gpu_ms < 0 when unknown.
void diag_frame(double gpu_ms);
std::string diag_text();       // one-line summary for the performance overlay
