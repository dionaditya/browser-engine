cmake_minimum_required(VERSION 3.20)
project(nordwind CXX)
set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# Graphics/text/network dependencies come from the local micromamba env (no
# system dev packages). cairo's .pc drags in the whole X11 stack, so libs are
# linked directly by absolute path.
set(NW_ENV "/home/hermes/browser_engine/env" CACHE PATH "prefix with cairo/freetype/harfbuzz/curl")
set(NW_INCLUDES ${NW_ENV}/include ${NW_ENV}/include/cairo ${NW_ENV}/include/freetype2
               ${NW_ENV}/include/harfbuzz)
set(NW_LIBS ${NW_ENV}/lib/libcairo.so ${NW_ENV}/lib/libfreetype.so
            ${NW_ENV}/lib/libharfbuzz.so ${NW_ENV}/lib/libpng16.so
            ${NW_ENV}/lib/libfontconfig.so ${NW_ENV}/lib/libpixman-1.so
            ${NW_ENV}/lib/libz.so ${NW_ENV}/lib/libcurl.so)

# No native JS engine is linked any more: QuickJS is compiled with wasi-sdk into
# quickjs-wasm/nw_js.wasm and executed by WAMR, so page scripts only ever run as
# wasm bytecode. Rebuild the module with quickjs-wasm/build.sh.

# WAMR (wasm-micro-runtime) is the wasm interpreter for the sandboxed QuickJS
# engine. It ships its own WASI implementation and is built once by
# tools/build_wamr.sh into a static archive (see third_party/wasm3, unused).
# Set NW_WAMR to the checkout root to build against a different copy.
# Declared before the include dirs below, which need NW_WAMR to be set.
set(NW_WAMR "${CMAKE_SOURCE_DIR}/../wamr" CACHE PATH "wasm-micro-runtime checkout")
set(NW_WAMR_LIB "${NW_WAMR}/product-mini/platforms/linux/build-wasi/libiwasm.a")

file(GLOB NW_SOURCES CONFIGURE_DEPENDS src/*.cpp)
list(REMOVE_ITEM NW_SOURCES ${CMAKE_SOURCE_DIR}/src/main.cpp)

add_library(nw_core STATIC ${NW_SOURCES})
target_include_directories(nw_core PUBLIC include third_party ${NW_ENV}/include ${NW_ENV}/include/cairo ${NW_ENV}/include/freetype2
               ${NW_ENV}/include/harfbuzz
               ${NW_WAMR}/core/iwasm/include)
target_link_libraries(nw_core PUBLIC ${NW_LIBS})

if(EXISTS "${NW_WAMR_LIB}")
  target_link_libraries(nw_core PUBLIC "${NW_WAMR_LIB}" pthread dl m)
  target_compile_definitions(nw_core PUBLIC NW_HAVE_WAMR=1)
  message(STATUS "wamr: ${NW_WAMR_LIB}")
else()
  message(WARNING "libiwasm.a not found - run tools/build_wamr.sh; wasm support will be compiled out")
endif()

add_executable(nordwind src/main.cpp)
target_link_libraries(nordwind PRIVATE nw_core)

enable_testing()

foreach(t html css layout shaping paint js)
  add_executable(test_${t} tests/test_${t}.cpp)
  target_link_libraries(test_${t} PRIVATE nw_core)
  target_compile_definitions(test_${t} PRIVATE SAMPLE_DIR="${CMAKE_SOURCE_DIR}/samples")
  add_test(NAME ${t} COMMAND test_${t})
endforeach()
