# Clock Tower 3 Recompiled — progress

Native PC port by ThyHeroOfTime. This file tracks what has been checked. **Done** means it was
built and tested. **Built, untested** means it compiles but nobody has run it yet.

Last updated: 7 November 2026, second session (HD internal resolution, HD texture packs, sharpening, SPU2 DMA fix; launcher v1.3.0).

## Where things are

| Path (in `G:\Clock-Tower-3`) | What it is |
|---|---|
| `ct3_recomp\ct3\` | The static recompiler (`tools\recomp.py`), the native runtime (`runtime\`), and the generated code (`gen\`, made from your own `SLUS_206.33`) |
| `ct3_recomp\ct3\ClockTower3.exe` | The native game (runtime v1.0.5, built 24 Oct 2026 with clang-cl) |
| `launcher\` | The launcher and game importer: source, assets, `CMakeLists.txt` and a ready-built `ClockTower3Launcher.exe` |
| `launcher\music\launcher_theme.mp3` | Your launcher music (personal copy, not part of the player package) |
| `BUILD_EVERYTHING.bat` | Developer build: recompiler, runtime, launcher, checks and the player package |
| `Play Clock Tower 3*.bat` | Your older direct-launch shortcuts (kept) |
| `Debug Clock Tower 3 (movie freeze).bat` | Extra-logging run for the door-movie freeze (made 1 Nov) |

## Milestones

| Milestone | Status | Evidence / what's missing |
|---|---|---|
| A — Inspect the existing project | **Done** | Recompiler, runtime and logs reviewed on 1 Nov. There was no launcher before this session; the old start method was the `.bat` files. |
| B — Final launcher interface | **Working on Windows (v1.1.0 screenshot from the user); v1.2.0 look built, untested** | Win32 + GDI+, laid out from reference image 2 (tabs, Load Game Files panel, bottom cards, purple gothic theme). It compiles and links for Windows x64 (cross-compiled). No one has looked at it on Windows yet. `BUILD_EVERYTHING.bat` step 5 renders all five tabs to `dist\screens\` so it can be checked. |
| C — ISO import | **Done (synthetic discs)** | Checks ISO 9660, `SYSTEM.CNF` → `SLUS_206.33`, ELF header, ELF size 1,697,604 bytes, the IOP sound modules and truncation. Copies with a CRC32 check, extracts the boot files, writes `ct3_install.ini`, and supports cancel. 14/14 tests pass on PS2-style test images. **Not yet run against your real 4.3 GB disc.** |
| D — Native recompilation | **Done earlier** (before this session) | `tools\recomp.py` translates all 2,634 functions (~240k R5900 instructions) to C++. Indirect jumps go through tables, and SDK functions are replaced by `overrides.txt`. |
| E — Native runtime | **Mostly done earlier** | HLE EE kernel (threads as fibers, semaphores, INTC/DMAC, alarms), the IOP interpreter running the game's own sound driver (SNDDRV/LIBSD), CD/file I/O and memory card. |
| F — Graphics, audio, input | **Partly done** | D3D11 GPU and software GS renderers, VU0/VU1, SPU2 mixer, MPEG-2 movies, SDL2 controllers (Switch Pro seen in the log). Known problems: audio buffer drops, and a 2-second sound-RPC stall (`RPC 77777778/0x120000 did not finish`). |
| G — Gameplay verified | **Partly done** | Boots, plays the opening movies, New Game reaches gameplay at 26–30 fps (captures from 24 Oct). **Blocker:** freezes when the first door movie starts (`movie: no more data` → watchdog). |
| H — Full compatibility | Not started | Needs G first. |
| I — Player release | **Blocked** | 1) The launcher cannot create `image.bin` yet (see below). 2) `ClockTower3.exe` contains code translated from Capcom's executable; check whether you may distribute it before publishing (your own README says not to distribute builds). |

## Launcher features and test results

| Feature | Status | How it was tested |
|---|---|---|
| Music decode (miniaudio / dr_mp3, your MP3, 48 kHz stereo) | **Done** | `tests/music_loop_test` decodes the real file |
| Encoder delay and padding | **Done** | Trims digital silence below -90 dBFS at each end: 0.585 s at the start and 4.34 s of trailing silence. Loop length is 122.112 s, so the fade lands on the music's real end. |
| 3 s fade-out → restart → 3 s fade-in | **Done** | Gain is computed per sample in the audio callback (raised-cosine curve). At every seam the signal is ~1e-8 (silent), with no click. |
| No drift / doubling over many loops | **Done** | 4 loops rendered with random callback sizes. The position matches to the sample. Loop 4 is bit-identical to the source, so pitch and speed are unchanged. |
| Volume slider applies immediately, no zipper noise | **Done** | Changes ramp over 30 ms; the largest per-sample gain change is 0.00069 |
| Fade transitions on/off | **Done** | Off leaves only a 10 ms declick at the seam |
| Short-track fade scaling | **Done** | An 8 s track gets 2 s fades |
| 1 s fade-out on Start Game, device released | **Done** (renderer) / **Built, untested** (device) | The fade reaches silence in 1.000 s, then the WASAPI device is closed |
| Music resumes after the game exits | **Built, untested** | Restarts from the beginning with the fade-in |
| Music keeps playing during ISO import | **Built, untested** | The track is fully decoded in memory and played on miniaudio's own thread, so disk work should not affect it |
| Settings: music on/off, volume, fades, animation, lightning & thunder, reduced flashing, auto-check, return-after-game, reset, exit | **Built, untested** | Saved in `%APPDATA%\ClockTower3Recompiled\launcher.ini`, so it survives updates. An old `launcher.ini` next to the exe is moved over once. The music-file picker was removed in v1.3.0. |
| Graphics: D3D11 / Software backend | **Built, untested** | Passes the `--renderer software` flag your `.bat` already used |
| Graphics: resolution, display mode, VSync, aspect, frame rate, filtering, AA | **Shown disabled** | The runtime does not expose these yet |
| Controls: live controller list (Xbox / PlayStation / Switch Pro), Xbox vibration test | **Built, untested** | Raw Input HID list plus XInput |
| Controls: mapping, dead zones | **Shown disabled** | Not exposed by the runtime |
| Start Game gating | **Done (logic)** | Enabled only when the manifest, file sizes, `ClockTower3.exe` and `image.bin` are all present. Unit tested. |
| Launch | **Built, untested** | `ClockTower3.exe --image <image.bin> --disc <installed iso> [--renderer software]`, with the install folder as the working directory, so `memcard\`, `ct3_log.txt` and the shader cache go there |

## v1.2.0 (launcher look)

- Layered scene: a cached background, then each frame live clock hands with a sweeping second hand, drifting fog (two layers), dust motes, candle flicker, occasional distant lightning, the character art, and a vignette. The UI layer is cached and redrawn only when something changes. Animation runs at 15 fps and can be turned off (Settings > Animated fog & clock).
- An icy tower clock with real time and black spade hands sits top right behind the title, as in reference image 2. An old cracked stone clock, stopped at 11:59, sits among the arches with gargoyle silhouettes.
- Fixes: body text was all italic (the italic font now loads separately); the title was cut off (it now shrinks to fit); the vignette blend was inverted, which made everything too dark.
- Runtime lookup now also searches up to four parent folders, and Settings has a Game runtime picker.
- Personal theme (`launcher\theme`, made from the user's images, never packaged): `logo.png`, `character.png` (right part of the key art, soft edges) and `fog.png` (from the clock photo's mist, made tileable).

## v1.3.0 (launcher)

| Feature | Status | Evidence |
|---|---|---|
| Music-file picker removed | **Done** | The launcher plays `music\launcher_theme.mp3` (next to the exe, or `%APPDATA%\ClockTower3Recompiled\music`). Loop, volume and on/off are unchanged. |
| Lightning | **Built, untested on Windows** | Random strikes every 14–45 s, 1–3 flicker pulses of random strength plus an afterglow. During a flash a pre-lit (cold, brighter) copy of the scene is blended in, so the architecture lights up instead of the whole screen just tinting. Reduced flashing gives one soft, slow pulse at most 30%. |
| Thunder | **Done (audio engine) / Built, untested (in the window)** | Synthesised at start-up (no sound files): 4 variants, close (with a crack) to far (a low rumble), each ending in silence. It is heard 0.5–4 s after its flash depending on distance, and mixed under the music with a peak limiter. Tests show it is audible with the music muted, and the music fades back in. `thunder_preview.wav` lets you listen. |
| Denser fog | **Built, untested** | 3 drifting layers instead of 2, higher opacity. All fog sits under the UI layer, so buttons are never covered. |
| Import PS2 Save | **Done (synthetic cards) / Built, untested (UI)** | Reads `.ps2` / raw cards (with or without ECC), PCSX2 folder cards and `.psu`. It lists only Clock Tower 3 saves, refuses other regions and games with a reason, and rejects save states and `.max`/`.cbs` with an explanation. Install writes to a temporary folder, checks CRC32, moves an existing save to `UserData\SaveBackups`, renames into place, and archives a copy in `UserData\ImportedSaves`. 30/30 tests pass, and the source cards were byte-identical afterwards (SHA-256). **Not yet tried with a real PCSX2 card, and not yet loaded in the game.** |
| Release package | **Built, untested** | `dist\ClockTower3Recompiled\` (ClockTower3Recompiled.exe, Runtime\, Licenses\, README.md), plus `dist\ClockTower3Recompiled-<ver>-win-x64.zip` and `dist\SHA256SUMS.txt`. |

### Quiver Launcher: what is known

- Quiver installs apps from **GitHub or GitLab releases**. A catalog entry names the repository and a `releaseAssetFilter` (a substring of the zip's file name). The site checks downloads against the SHA-256 it recorded when the release came out.
- How a project gets into the catalog is **not documented**. The contacts are the GitHub issues of `tgeorgiadis/quiver-launcher` and the Quiver Discord. Nothing has been submitted.
- So the plan is: a public GitHub repository for the launcher and runtime source, release assets named `ClockTower3Recompiled-<ver>-win-x64.zip`, then ask the Quiver maintainers.
- Before that: decide whether the runtime exe (which contains translated game code) may be shipped, and solve `image.bin` (it must be generated from the player's disc).

## HD rendering: internal resolution, sharpening, HD texture packs (7 Nov, second session)

**Correction:** the first comparison pictures sent this session were wrong. A 4-frame capture
ends before the game flips buffers, so those replays showed the frame that was already saved
in the capture. Replays now take `CT3_REPLAY_SHOWFB=<fbp>` (0 or E00 for these captures) to
show the buffer the replay actually draws. All pictures in `docs\` were redone this way.

**Internal resolution:** the game is drawn at 2x / 3x / 4x the PS2's 512x448, not stretched.
Every word of GS memory has N x N sub-samples, and the exact PS2 pixel pipeline runs once per
sub-pixel. Textures the game draws itself (pages written by the GPU renderer) are sampled at
full detail.

**HD texture packs (`runtime\hdtex.cpp`, `runtime\png_read.cpp`):**
- A texture is identified by its upload (a hash of the transferred pixels) plus, for 4/8-bit
  textures, a hash of the palette colours in use. The file name is `<data>_<palette>.png`, or
  `<data>.png` for any palette.
- **Dump (developers only):** `--dump-textures` / `CT3_TEXDUMP=1`, or `Dump textures (developer).bat`.
  Each texture is written once to `textures\dump\`, with PS2 alpha 0..128 stored as 0..255.
- **Replace:** put `textures\replace\<same name>.png` next to the game; it must be an exact
  whole multiple (2x/3x/4x...) of the original. It is sampled at its own resolution, with the
  PS2's wrap modes and bilinear filtering. It's off when the folder is missing.
  `CT3_TEXDIR=<folder>` moves both folders.
- **First-pass tool:** `tools\hdtex_upscale.py dump replace --scale 4` (Lanczos plus mild sharpening,
  never overwrites existing files). For the look in your mockups, run the dump folder through
  an AI texture upscaler (chaiNNer / Real-ESRGAN texture models) or paint over the results.
- Clock Tower 3 uses texture sheets (1024x256 room sheet, 512x256 character sheet) with
  **several palettes per sheet**, so one sheet dumps once per palette (28 files in one
  corridor frame). Each file is correct for the parts drawn with its palette. Next step: an
  "index map" mode, so one HD file can serve every palette.

| Item | Status | Evidence |
|---|---|---|
| Internal resolution 2x/3x/4x (C++ executor) | **Done** | Real drawn frames from capture 161105: 52% of pixels differ from upscaled 1x. `docs\hd_steps_real.png`, `hd_character_real.png`, `hd_door_compare.png` |
| 1x unchanged | **Done** | Checksums bit-identical to the old renderer for 4 buffers in each of 2 captures |
| Texture filtering (bilinear on 3D geometry) | **Done (C++ executor)** | In the comparison pictures |
| Texture dump | **Done (C++ executor)** | 28 correct PNGs from one replay (room sheet, character sheet with jacket, face, plaid, hair) |
| Texture replacement | **Done (C++ executor)** | 28 replacements loaded. A red test grid painted into the character sheet appears exactly on the clothes, at 4x texel detail (`docs\hd_texture_grid_test.png`). The Lanczos test pack: `docs\hd_texture_pipeline_test.png` |
| PNG reader | **Done** | RGBA / RGB / grey / 4-bit and 8-bit palette, plus a real capture PNG, all pixel-identical to Pillow |
| D3D11 path (shaders, GS memory x N², replacement buffers t8/t9, mip-chain downscale, CAS sharpening) | **Built, untested** | All shaders compile with DXC (cs/ps/vs 6.0). The game uses FXC 5.0. The C++ side was not compiled for Windows here |
| F1 rows: Render Resolution (Auto/1x-4x, restart), Texture Filtering, Sharpening | **Built, untested** | Saved in settings.ini. Auto = nearest multiple of 448 lines of the output: 960/1080 -> 2x, 1440 -> 3x, 2160 -> 4x |

**Test on Windows:** build, then F1 > Render Resolution 2x > Apply > restart. The log shows
`d3d11: internal resolution 2x (...)`. Note the GPU ms (Performance Overlay) at 1x/2x/3x.
Then run `Dump textures (developer).bat`, run the upscaler script, start the game normally,
and check the log for `textures: loaded ...`.

**Known limits:** game effects that blur with half-texel offsets come out N times weaker at HD.
Readbacks to the EE use sub-sample 0. Lines/points are 1 PS2 pixel wide. Textures uploaded in
several strips, or not at their base pointer, are not matched.


### Later on 7 Nov (after the first Windows tests)
- The loading screen works on Windows. The rasteriser shader never finished compiling with FXC, so the texture
  path was rewritten as one texel routine plus a tap loop (a third of the size) and the compiler set to O1. The log showed
  `cs_raster` 6.9 s.
- Menu music looping in-game: the CHCR-stop change dropped pending DMA completions, so it was **reverted**. Only the
  AutoDMA tail fix and stopping an active AutoDMA remain.
- **Dynamic resolution** (D3D11): Render Resolution is now a maximum. Over 85% of the frame time on the GPU -> one
  step down; well under budget for 3 s -> one step up. GS memory is converted in place by `cs_rescale`. The scale is
  a shader constant now (one shader for every scale). One thread group per tile and sub-sample (better use of the
  GPU), split over two dispatch dimensions above 65535. **Built, untested on Windows.**

## Session 7 Nov (2): movie / title-demo freeze investigation

The PC was reachable but its Linux shell would not start, so files were copied over and
examined in the cloud. The runtime could not be built or run here.

**Findings (from `ct3_log.txt` 24 Oct and `CT3-Recomp\ct3_log.txt` 6 Nov):**
- In both freezes the main thread sits in the game's own `sceMpegDemuxPssRing` on a **PCM audio
  packet** (`r5=FFA00000`). The video ring stops getting data, `sceMpegGetPicture` gives up after
  8 s (`movie: no more data`), and the game hangs. So the video stalls because the **movie audio
  buffer never drains**.
- Movie audio goes through `AA_audioDecSendToIOP` → `sceSdRemote` (SDRDRV, RPC 80000701) → libsd
  block transfer = SPU2 **AutoDMA** on core 0. The movie player's free-space check reads the DMA
  address as the SPU2 consumes data.
- The nodata callback `AA_mpegNodata` does `RotateThreadReadyQueue(3)` plus `AA_viBufAddDMA`, so
  the HLE GetPicture loop does let the reader thread run. That is not the bug.
- The recompiled demuxer and bit-reader code (`_sysbitFlush`, `_PES_packet`, the callback search)
  was checked against the disassembly and looks correct.
- 6 Nov log: the title-demo hang starts at game frame 1937 (0 primitives, no movie created). The
  log ends before the watchdog fired (15 s), so there is no dump of it yet.

**Fixed (built with g++ syntax check plus a unit test here; untested in the game):**
1. AutoDMA transfers that were not a whole number of 1 KB blocks never finished. The tail was
   never consumed, the channel stayed busy, and interrupt 36/40 never came. This hangs libsd's
   transfer-status wait, which matches the 2 s `RPC 77777778/0x12 did not finish`. The tail is now
   played as a zero-padded last block. Unit test: a 1536-byte AutoDMA now completes (before: never).
2. Writing an SPU2 DMA CHCR without the start bit now **stops** the channel: an active AutoDMA stops
   consuming, and any pending completion event for that core is dropped. A new start also drops a
   stale completion, which could otherwise finish the next transfer early.
3. "RPC did not finish" now logs the server thread's PC/RA, both DMA channels, pending interrupts
   and every IOP thread, so the next stall shows where the sound driver is stuck.
- Patch: `docs\spu2_dma_fix.diff` (iop.cpp, iop.h, spu2.cpp). New log lines with `CT3_SPUDBG=1`:
  `SPU2: AutoDMA core0 tail of N bytes`, `SPU2: AutoDMA core0 stopped with N bytes left`.

**Next step (needs you):** run `BUILD_EVERYTHING.bat`, then
`Debug Clock Tower 3 (title demo).bat` (leave the title screen idle about 3 minutes), then
`Debug Clock Tower 3 (movie freeze).bat` (play to the first door). Send both `ct3_log.txt` /
`ct3_debug_console.txt`.

**Resolution / HD finding (answers "resolution does nothing"):** the runtime already has an F1
PC SETTINGS menu (`settings.cpp` / `overlay.cpp`). Its Resolution row changes only the window or
fullscreen size. The D3D11 renderer emulates the GS exactly, in compute shaders over an emulated
4 MB GS VRAM (`gsgpu_shared.hlsli`), so the game is always drawn at 512x448 and then scaled.
Real HD needs a second, hardware-style rasteriser path: render targets keyed by
FBP/FBW/PSM at N× size, scaled vertex coordinates, a texture cache that recognises
render-target reuse, and readback/resolve for the game's framebuffer copies. That is a large
engine project, not a settings fix. Until that path exists, the extra GRAPHICS rows from the
screenshots (Shadow/Model/Lighting quality, MSAA, SSAO, DoF) have nothing real behind them and
stay off. Post effects after the 512x448 output (FXAA, bloom, film grain) can be added sooner.

## Runtime work (needs your computer connected)

None of this could be started this session: the link to your PC was down, and all of it lives in `ct3_recomp\ct3\runtime`. These are the tasks, in order, with the first step of each.

1. **Title-screen demo: black screen and broken music loop.** Run the game idle on the title screen with `CT3_MOVIEDBG=1 CT3_RPCLOG=1` and capture the log. The attract demo is very likely a movie or scripted scene. It probably breaks the same way as the door movie (the stream starves and `sceMpegGetPicture` times out after 8 s). The broken music would then come from the sound driver restarting the stream as the movie retries. Fix the root cause in `hle_mpeg.cpp` and `iop.cpp`/`spu2.cpp`, and check that the demo ends and returns to the title.
2. **Door-movie freeze:** same investigation (gap 1 below). The two are probably one bug.
3. **Why resolution does nothing.** The launcher has never had a resolution setting, and I have not seen the runtime's own settings yet (`settings.cpp` / `overlay.cpp`). Trace how its values reach `gsgpu_d3d11.cpp`. Judging by the shader names in the log (`cs_raster`, `cs_display`) and the 512x448 captures, the D3D11 renderer rasterises the PS2 GS image in compute shaders at the PS2's own size and scales it to the window. If so, a resolution value cannot add detail. Real HD needs an **internal resolution multiplier** in the GS rasteriser: scaled render targets, scaled coordinates, plus handling for the game's own framebuffer copies and post effects.
4. **F1 PC Settings menu** to match your two screenshots. Built in the runtime's overlay, with every row connected to something real: display mode / resolution / VSync / scaling / filter (swapchain plus the presentation pass), renderer and adapter (DXGI enumeration, needs a restart), master volume (SPU2 output gain), performance overlay (measured frame times), and Apply / Cancel / Restore defaults / Back / Exit. Rows with nothing behind them yet stay greyed out.
5. **Texture options:** anisotropic and trilinear filtering in the D3D11 sampler, mip generation for decoded textures, texture dumping plus a replacement folder (by texture hash) for HD packs.
6. **Post-processing chain** after GS output: FXAA or SMAA (MSAA does not apply to a compute rasteriser), bloom, film grain. SSAO and depth of field need the GS Z buffer, which the renderer has.
7. **Gameplay options:** find the player HP and panic variables in the recompiled code (Ghidra plus memory watching), then hook them through `mods/` (the mod API already exists). Default off.
8. **Frame rate:** check how the game ties logic to vblank (`gaWaitVSync`) before offering 60 fps. Interpolating frames for display is the safe route.

## Known gaps, in order

1. **Door-movie freeze (gameplay blocker).** Run `Debug Clock Tower 3 (movie freeze).bat`, reproduce the freeze, then hand over `ct3_log.txt` and `ct3_debug_console.txt`. Current theory: the Capcom sound driver's sample-upload RPC (fno 0x12 → `sceSdVoiceTrans` + `sceSdVoiceTransStatus(wait)`) stalls in the SPU2/IOP DMA emulation. The movie reader then waits on the audio side and starves the video decoder.
2. **`image.bin` from the player's disc.** The launcher needs to build `image.bin` itself during import, from the extracted `SLUS_206.33`, the way `tools\recomp.py` does. Next step: read the image writer in `recomp.py` and `gen\image_info.txt`, port that part to `install.cpp` (step "Preparing native resources"), and check that the result is byte-identical to the current `gen\image.bin`.
3. **Real-disc import test.** Unpack your actual `Clock Tower 3 (USA).iso` once and record the time. Then fill in a known CRC32 for `SLUS_206.33`, so validation can check the executable's contents and not just its size.
4. **Look at the launcher on Windows.** Check `dist\screens\launcher_*.png` after a build (fonts, spacing, theme), then fix the layout.
5. **Menu theme from game data.** The launcher has the code to play music; the CT3 menu theme still has to be found and decoded from `CT3PACK.DAT` / the sound banks. Until then the launcher uses your MP3.
6. Runtime options for the Graphics tab (fullscreen, resolution, VSync, widescreen) and controller mapping. These need settings in `runtime\settings.cpp`, then launcher controls.

## Picking up next time

- Launcher source: `launcher\src` (`main.cpp` UI and flow, `gfx.cpp` drawing, `music.cpp` loop engine, `install.cpp` import/verify/status, `iso9660.cpp`, `config.cpp`, `controllers.cpp`).
- Linux checks: `tests/run_tests.sh` (music loop, thunder, ISO import, PS2 save import), `launcher/build_cross.sh` (Windows cross-build).
- Launcher source also has `ps2save.cpp` (memory card / .psu / folder card reader and safe installer).
- Windows build: `BUILD_EVERYTHING.bat` (or `BUILD_EVERYTHING.bat nopause noruntime` to rebuild only the launcher).
