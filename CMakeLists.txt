cmake_minimum_required(VERSION 3.20)
project(nordwind CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Graphics/text/network dependencies come from a single prefix: the local
# micromamba env on the build host, or `$(brew --prefix)` on macOS. cairo's .pc
# drags in the whole X11 stack, so the libraries are located individually and
# linked by their real paths instead of through pkg-config.
#
#   Linux (this host):  cmake -S . -B build
#   macOS (Homebrew):   cmake -S . -B build -DNW_ENV=$(brew --prefix)
if(NOT DEFINED NW_ENV OR NW_ENV STREQUAL "")
  set(NW_ENV "/home/hermes/browser_engine/env")
endif()
set(NW_ENV "${NW_ENV}" CACHE PATH "prefix with cairo/freetype/harfbuzz/curl")

if(APPLE)
  set(NW_WAMR_PLATFORM darwin)
  # The native window host is Objective-C++ and needs AppKit/CoreGraphics. The
  # HTTP live view and the PNG path stay C++ and stay identical across platforms.
  enable_language(OBJCXX)
  set(CMAKE_OBJCXX_STANDARD 20)
else()
  set(NW_WAMR_PLATFORM linux)
endif()

file(GLOB NW_SOURCES CONFIGURE_DEPENDS src/*.cpp)
list(REMOVE_ITEM NW_SOURCES ${CMAKE_SOURCE_DIR}/src/main.cpp)

# No native JS engine is linked any more: QuickJS is compiled with wasi-sdk into
# quickjs-wasm/nw_js.wasm and executed by WAMR, so page scripts only ever run as
# wasm bytecode. The .wasm is portable; rebuild it with quickjs-wasm/build.sh.

# WAMR (wasm-micro-runtime) is the wasm interpreter for the sandboxed QuickJS
# engine. It ships its own WASI implementation and is built once per platform
# (product-mini/platforms/<platform>/build-wasi). Set NW_WAMR to the checkout
# root to build against a different copy.
set(NW_WAMR "${CMAKE_SOURCE_DIR}/../wamr" CACHE PATH "wasm-micro-runtime checkout")
set(NW_WAMR_LIB "${NW_WAMR}/product-mini/platforms/${NW_WAMR_PLATFORM}/build-wasi/libiwasm.a")

# Rasteriser backend. `skity` compiles the painter against a cairo-shaped shim
# over Skity's software canvas (src/raster/skity); `cairo` keeps the old
# cairo + pixman path. `auto` (default) picks Skity when a built tree exists and
# falls back to cairo — so a checkout without Skity (the macOS package) still
# builds. Same geometry either way, which is what makes an A/B pixel diff
# meaningful instead of a rewrite.
set(NW_RASTER "auto" CACHE STRING "rasteriser backend: auto, cairo or skity")
set(NW_SKITY_DIR "/home/hermes/browser_engine/skity/out/sw" CACHE PATH
    "Skity build tree (must contain libskity.so)")
if(NW_RASTER STREQUAL "auto")
  if(EXISTS "${NW_SKITY_DIR}/libskity.so")
    set(NW_RASTER "skity")
  else()
    set(NW_RASTER "cairo")
  endif()
endif()
if(NW_RASTER STREQUAL "skity")
  file(GLOB NW_RASTER_SOURCES CONFIGURE_DEPENDS src/raster/skity/*.cpp)
  list(APPEND NW_SOURCES ${NW_RASTER_SOURCES})
  if(NOT EXISTS "${NW_SKITY_DIR}/libskity.so")
    message(FATAL_ERROR "nordwind: -DNW_RASTER=skity needs a built Skity at ${NW_SKITY_DIR}")
  endif()
endif()

set(NW_INCLUDES ${NW_ENV}/include ${NW_ENV}/include/freetype2
                ${NW_ENV}/include/harfbuzz ${NW_ENV}/include/libpng16)
if(NOT NW_RASTER STREQUAL "skity")
  list(APPEND NW_INCLUDES ${NW_ENV}/include/cairo ${NW_ENV}/include/pixman-1)
  file(GLOB NW_CAIRO_SOURCES CONFIGURE_DEPENDS src/raster/cairo/*.cpp)
  list(APPEND NW_SOURCES ${NW_CAIRO_SOURCES})
endif()

# Prefer the prefix we were given; fall back to the platform search path (so a
# plain `brew install cairo freetype harfbuzz libpng libcurl` on a Mac works even
# without -DNW_ENV). dl/m are part of libSystem on macOS and are only linked on
# Linux, where they are separate libraries.
set(NW_LIBS "")
foreach(lib cairo freetype harfbuzz png16 fontconfig pixman-1 z curl)
  find_library(NW_LIB_${lib} NAMES ${lib} HINTS ${NW_ENV}/lib NO_DEFAULT_PATH)
  if(NOT NW_LIB_${lib})
    find_library(NW_LIB_${lib} NAMES ${lib})
  endif()
  if(NOT NW_LIB_${lib})
    message(FATAL_ERROR "nordwind: ${lib} not found under ${NW_ENV} (install it, or pass -DNW_ENV=<prefix>)")
  endif()
  list(APPEND NW_LIBS "${NW_LIB_${lib}}")
endforeach()

find_package(Threads REQUIRED)

add_library(nw_core STATIC ${NW_SOURCES})
target_include_directories(nw_core PUBLIC include third_party ${NW_INCLUDES}
                          ${NW_WAMR}/core/iwasm/include)
target_link_libraries(nw_core PUBLIC ${NW_LIBS} Threads::Threads)

if(NW_RASTER STREQUAL "skity")
  # The shim's headers must win over the real cairo ones, so they go in BEFORE
  # every other include path (NW_ENV/include no longer exposes cairo/).
  target_include_directories(nw_core BEFORE PUBLIC ${CMAKE_SOURCE_DIR}/src/raster/skity)
  target_include_directories(nw_core PUBLIC ${NW_SKITY_DIR}/include
                             ${CMAKE_SOURCE_DIR}/../skity/include)
  target_link_directories(nw_core PUBLIC ${NW_SKITY_DIR})
  target_link_libraries(nw_core PUBLIC skity)
  target_compile_definitions(nw_core PUBLIC NW_RASTER_SKITY=1)
  message(STATUS "rasteriser: skity (${NW_SKITY_DIR})")
else()
  message(STATUS "rasteriser: cairo")
endif()

if(EXISTS "${NW_WAMR_LIB}")
  target_link_libraries(nw_core PUBLIC "${NW_WAMR_LIB}")
  if(NOT APPLE)
    target_link_libraries(nw_core PUBLIC dl m)
  endif()
  target_compile_definitions(nw_core PUBLIC NW_HAVE_WAMR=1)
  message(STATUS "wamr: ${NW_WAMR_LIB}")
else()
  message(WARNING "libiwasm.a not found at ${NW_WAMR_LIB}; wasm/JS support will be compiled out")
endif()

add_executable(nordwind src/main.cpp)
target_link_libraries(nordwind PRIVATE nw_core)

if(APPLE)
  # The native window (--window): AppKit + CoreGraphics, Objective-C++.
  target_sources(nordwind PRIVATE src/macos_window.mm)
  target_compile_definitions(nordwind PRIVATE NW_HAVE_COCOA=1)
  target_link_libraries(nordwind PRIVATE "-framework Cocoa" "-framework QuartzCore"
                                       "-framework CoreGraphics")
endif()

enable_testing()

foreach(t html css layout shaping paint js host)
  add_executable(test_${t} tests/test_${t}.cpp)
  target_link_libraries(test_${t} PRIVATE nw_core)
  target_compile_definitions(test_${t} PRIVATE SAMPLE_DIR="${CMAKE_SOURCE_DIR}/samples")
  add_test(NAME ${t} COMMAND test_${t})
endforeach()
