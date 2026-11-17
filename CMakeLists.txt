cmake_minimum_required(VERSION 3.16)
# The release version: the only place it is written (see runtime/ct3_version.h.in).
project(ct3_recomp VERSION 1.0.5 LANGUAGES CXX)
set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE RelWithDebInfo)
endif()

# Generated code lives in gen/ (run tools/recomp.py first, see README).
file(GLOB GEN_SRC ${CMAKE_SOURCE_DIR}/gen/recomp_*.cpp)
option(CT3_PROFILE "count calls per guest function (debugging)" OFF)
if(CT3_PROFILE)
  add_compile_definitions(CT3_PROFILE)
endif()
if(NOT GEN_SRC)
  message(FATAL_ERROR "gen/ is empty: run  python3 tools/recomp.py <SLUS_206.33> gen --overrides overrides.txt")
endif()

add_library(ct3_gen STATIC ${GEN_SRC})
target_include_directories(ct3_gen PUBLIC runtime gen)
if(MSVC AND CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  # clang-cl (Visual Studio's "C++ Clang Compiler for Windows"): same optimisation as the
  # Linux/MinGW builds, several times faster than MSVC's code for these huge functions.
  target_compile_definitions(ct3_gen PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ct3_gen PRIVATE /clang:-O1 -fno-strict-aliasing /bigobj -w -gline-tables-only)
elseif(MSVC)
  message(WARNING "Building with the Microsoft compiler: the game will run slowly. "
                  "Install \"C++ Clang Compiler for Windows\" in the Visual Studio Installer for full speed.")
  target_compile_definitions(ct3_gen PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ct3_gen PRIVATE /O1 /bigobj /w)
else()
  # The generated functions are huge goto-based bodies; -O1 keeps compile time sane.
  target_compile_options(ct3_gen PRIVATE -O1 -fno-strict-aliasing -Wno-unused-label -Wno-unused-variable)
endif()

add_executable(ct3 runtime/main.cpp runtime/kernel.cpp runtime/hw.cpp runtime/fiber.cpp
                   runtime/disc.cpp runtime/hle_iop.cpp
                   runtime/vu.cpp runtime/gif_vif.cpp runtime/gs.cpp runtime/platform.cpp runtime/probes.cpp runtime/memcard.cpp runtime/sampler.cpp runtime/vu_bench.cpp
                   runtime/gsgpu.cpp runtime/gsgpu_d3d11.cpp runtime/iop.cpp runtime/spu2.cpp
                   runtime/mpeg2.cpp runtime/hle_mpeg.cpp runtime/settings.cpp runtime/overlay.cpp runtime/mod_api.cpp
                   runtime/hdtex.cpp runtime/png_read.cpp runtime/loading_screen.cpp)
target_include_directories(ct3 PRIVATE runtime gen ${CMAKE_BINARY_DIR})
configure_file(${CMAKE_SOURCE_DIR}/runtime/ct3_version.h.in ${CMAKE_BINARY_DIR}/ct3_version.h @ONLY)
# Mods: every .cpp in mods/ is compiled into the game (see docs/modding/MODDING.md).
file(GLOB MOD_SRC ${CMAKE_SOURCE_DIR}/mods/*.cpp)
target_sources(ct3 PRIVATE ${MOD_SRC})
# Game symbol table for the mod API (generated into gen/ by tools/recomp.py).
if(EXISTS ${CMAKE_SOURCE_DIR}/gen/ct3_symbols.cpp)
  target_sources(ct3 PRIVATE ${CMAKE_SOURCE_DIR}/gen/ct3_symbols.cpp)
else()
  target_compile_definitions(ct3 PRIVATE CT3_NO_SYMBOLS)
endif()
if(WIN32)
  enable_language(RC)
  configure_file(${CMAKE_SOURCE_DIR}/runtime/ct3.rc.in ${CMAKE_BINARY_DIR}/ct3.rc @ONLY)
  target_sources(ct3 PRIVATE ${CMAKE_BINARY_DIR}/ct3.rc)
  set_target_properties(ct3 PROPERTIES OUTPUT_NAME ClockTower3)
endif()

# Embed the GPU renderer's shader source into the executable (compiled at run time).
add_custom_command(OUTPUT ${CMAKE_BINARY_DIR}/gsgpu_shaders.h
  COMMAND ${CMAKE_COMMAND} -DOUT=${CMAKE_BINARY_DIR}/gsgpu_shaders.h
          -DIN1=${CMAKE_SOURCE_DIR}/runtime/gsgpu.hlsl -DIN2=${CMAKE_SOURCE_DIR}/runtime/gsgpu_shared.hlsli
          -P ${CMAKE_SOURCE_DIR}/tools/embed_shaders.cmake
  DEPENDS ${CMAKE_SOURCE_DIR}/runtime/gsgpu.hlsl ${CMAKE_SOURCE_DIR}/runtime/gsgpu_shared.hlsli ${CMAKE_SOURCE_DIR}/tools/embed_shaders.cmake)
add_custom_target(ct3_shaders DEPENDS ${CMAKE_BINARY_DIR}/gsgpu_shaders.h)
add_dependencies(ct3 ct3_shaders)
target_link_libraries(ct3 PRIVATE ct3_gen)

# Game controller support on Windows through SDL2 (downloaded and built automatically).
# Turn off with -DCT3_SDL=OFF to use the keyboard only.
if(WIN32)
  option(CT3_SDL "game controller support via SDL2" ON)
else()
  option(CT3_SDL "game controller support via SDL2" OFF)
endif()
if(CT3_SDL)
  include(FetchContent)
  set(CMAKE_POLICY_VERSION_MINIMUM 3.5)   # lets CMake 4.x configure SDL2's older CMake files
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST OFF CACHE BOOL "" FORCE)
  set(SDL2_DISABLE_SDL2MAIN ON CACHE BOOL "" FORCE)
  FetchContent_Declare(SDL2
    URL https://github.com/libsdl-org/SDL/releases/download/release-2.30.9/SDL2-2.30.9.tar.gz
    DOWNLOAD_EXTRACT_TIMESTAMP TRUE)
  FetchContent_MakeAvailable(SDL2)
  target_link_libraries(ct3 PRIVATE SDL2-static)
  target_compile_definitions(ct3 PRIVATE CT3_HAVE_SDL)
endif()
if(WIN32)
  target_link_libraries(ct3 PRIVATE winmm d3d11 dxgi dbghelp)
endif()
if(MSVC)
  target_compile_definitions(ct3 PRIVATE NOMINMAX _CRT_SECURE_NO_WARNINGS)
  target_compile_options(ct3 PRIVATE /O2 /EHsc)
  if(CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
    target_compile_options(ct3 PRIVATE -fno-strict-aliasing -Wno-everything -gline-tables-only)
  else()
    target_compile_options(ct3 PRIVATE /Zi)
  endif()
  # ct3.pdb: function names for the built-in profiler (written to ct3_log.txt)
  target_link_options(ct3 PRIVATE /DEBUG /OPT:REF /OPT:ICF)
  # the game's call chains run on the main thread's native stack
  target_link_options(ct3 PRIVATE /STACK:33554432)
else()
  target_compile_options(ct3 PRIVATE -fno-strict-aliasing)
  if(WIN32)
    target_link_options(ct3 PRIVATE -Wl,--stack,33554432 -static)
  endif()
endif()
