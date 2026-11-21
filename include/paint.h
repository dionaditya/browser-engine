#pragma once
#include "layout.h"

#include <string>
#include <vector>

namespace nordwind {

// Rasterises a laid-out page into a PNG file via cairo's image surface.
// `width`/`height` are the viewport size in CSS pixels (1 unit = 1 px).
// `device` is the backing scale (2 on Retina): the PNG is width*device pixels
// wide and the whole tree is painted through one CTM, exactly like the native
// window, so a Retina-only defect can be reproduced headlessly.
bool paint_to_png(const Layout& layout, const std::string& out_path, int width, int height,
                  const std::string& background = "#ffffff", float scroll_y = 0,
                  float scale = 1.0f, int device = 1);

// Same render, encoded into memory. The live view server needs a frame without
// touching the filesystem on every repaint.
bool paint_to_png_buffer(const Layout& layout, std::string& out, int width, int height,
                         const std::string& background = "#ffffff", float scroll_y = 0,
                         float scale = 1.0f);

// Same render as a raw buffer for a native window: premultiplied ARGB32, which
// is BGRA byte order on little-endian (cairo's own layout, so a CGImage can
// wrap it directly with kCGImageAlphaPremultipliedFirst|kCGBitmapByteOrder32Little).
// `width`/`height` are CSS px and `device` is the backing scale (2 on Retina), so
// the buffer is `width*device` x `height*device` and `stride` comes back as bytes
// per row. `out` is tightly packed (stride == width*device*4) — no padding.
bool paint_to_rgba_buffer(const Layout& layout, std::vector<unsigned char>& out, int& stride,
                          int width, int height, const std::string& background = "#ffffff",
                          float scroll_y = 0, float scale = 1.0f, int device = 1);

}  // namespace nordwind
