// Shader-preparation loading screen (loading_screen.cpp).
#pragma once
#include <cstdint>
#include <cstddef>
struct LoadingAsset { const void* data; size_t size; };
// assets: loading_bg.png, loading_ui.png, loading_rows.png, loading_glyphs.png, loading_glyphs.txt, loading_fog.png
bool loading_screen_load(const LoadingAsset assets[6]);
bool loading_screen_ready();
// step: 0..4 (the active row; earlier rows show a tick); frac: bar 0..1; item/items: "(3 of 5)"
// (items 0 hides it); ms: a running clock (highlight, fog drift, lightning). effects: fog and
// lightning on. out: W x H, 0xAABBGGRR. Returns 1 or 2 when a thunder sound should start now.
int loading_screen_render(uint32_t* out, int W, int H, int step, float frac, int item, int items, uint32_t ms, bool effects = true);
