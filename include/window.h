#pragma once
// The native window host. Only implemented on macOS (src/macos_window.mm, an
// Objective-C++ TU added by CMake when APPLE). On other hosts the symbol does
// not exist, so main.cpp only calls it under NW_HAVE_COCOA.
namespace nordwind {

struct ViewConfig;   // server.h

// Opens an AppKit window, loads cfg.url, and runs the event loop until the
// window is closed. Returns a process exit code.
int run_native_window(const ViewConfig& cfg);

}  // namespace nordwind
