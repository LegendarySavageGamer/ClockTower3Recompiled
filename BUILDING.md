# Building the native runtime (ClockTower3.exe)

The recompiled game code is **not** in this source package: it is generated from your own copy of
the game program, so no Capcom code is distributed here.

1. Copy `SLUS_206.33` from your Clock Tower 3 (USA) disc into `ct3_recomp/ct3/`.
2. Generate the C++ code:  `python tools/recomp.py SLUS_206.33 gen --overrides overrides.txt`
3. Build (Windows, Visual Studio with the "C++ Clang Compiler for Windows" component, CMake, Ninja):
   `cmake -S . -B build-clang -G Ninja -DCMAKE_C_COMPILER=clang-cl -DCMAKE_CXX_COMPILER=clang-cl -DCMAKE_BUILD_TYPE=Release`
   `cmake --build build-clang`
   Or run `BUILD_EVERYTHING.bat` from the project root (builds runtime, launcher and the player package).
4. Linux (developer test bench, no window): `cmake -S . -B bl -G Ninja && ninja -C bl`, then
   `CT3_RENDERER=gpu-emu ./bl/ct3 --gs-replay <capture.gsrec> sums.txt`.

`runtime/res/` holds the loading-screen artwork and app icon embedded into the exe
(`tools/make_loading_assets.py` rebuilds them).
