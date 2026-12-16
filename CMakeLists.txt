cmake_minimum_required(VERSION 3.20)
project(Galaxy2Recomp CXX)

set(CMAKE_CXX_STANDARD 17)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
if(NOT CMAKE_BUILD_TYPE)
  set(CMAKE_BUILD_TYPE Release)
endif()

# Folder that tools/recomp.py wrote the translated code into.
set(GENERATED_DIR "${CMAKE_SOURCE_DIR}/generated/SB4E01" CACHE PATH "Translated game code")
if(NOT EXISTS "${GENERATED_DIR}/sources.txt")
  message(FATAL_ERROR "No translated code in ${GENERATED_DIR}. Run tools/recomp.py first (see GUIDE.md, step 4).")
endif()

file(STRINGS "${GENERATED_DIR}/sources.txt" GEN_FILES)
list(TRANSFORM GEN_FILES PREPEND "${GENERATED_DIR}/")

# ---- window: SDL3 (downloaded automatically the first time you build)
option(G2_WINDOW "Show the game in a window (needs SDL3)" ON)
if(G2_WINDOW)
  include(FetchContent)
  set(SDL_SHARED OFF CACHE BOOL "" FORCE)
  set(SDL_STATIC ON CACHE BOOL "" FORCE)
  set(SDL_TEST_LIBRARY OFF CACHE BOOL "" FORCE)
  FetchContent_Declare(SDL3
    GIT_REPOSITORY https://github.com/libsdl-org/SDL.git
    GIT_TAG release-3.4.22
    GIT_SHALLOW TRUE)
  FetchContent_MakeAvailable(SDL3)
endif()

add_executable(galaxy2
  runtime/main.cpp
  runtime/runtime.cpp
  runtime/interp.cpp
  runtime/interp_selftest.cpp
  runtime/input.cpp
  runtime/wpad.cpp
  runtime/mmio.cpp
  runtime/boot.cpp
  runtime/hle.cpp
  runtime/ios.cpp
  runtime/fiber.cpp
  runtime/threads.cpp
  runtime/disc.cpp
  runtime/nand.cpp
  runtime/events.cpp
  runtime/timers.cpp
  runtime/gx_fifo.cpp
  runtime/gx_render.cpp
  runtime/raster_pool.cpp
  runtime/gx_texture.cpp
  runtime/selftest.cpp
  runtime/audio.cpp
  ${GEN_FILES})
target_include_directories(galaxy2 PRIVATE runtime "${GENERATED_DIR}")
if(G2_WINDOW)
  target_sources(galaxy2 PRIVATE runtime/window.cpp runtime/gx_gpu.cpp runtime/audio_out.cpp)
  if(WIN32)
    target_link_libraries(galaxy2 PRIVATE winmm)
  endif()
  target_link_libraries(galaxy2 PRIVATE SDL3::SDL3-static)
else()
  target_sources(galaxy2 PRIVATE runtime/window_none.cpp runtime/audio_out_none.cpp)
endif()

if(MSVC AND NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  message(WARNING "Microsoft's own compiler struggles with the huge generated functions. Use clang (see GUIDE.md).")
  target_compile_options(galaxy2 PRIVATE /bigobj /O1)
else()
  # The generated code is big but simple; -O1 keeps compile times sane.
  set_source_files_properties(${GEN_FILES} PROPERTIES COMPILE_OPTIONS "-O1;-w")
  if(WIN32)
    target_link_options(galaxy2 PRIVATE -static)
  endif()
endif()
