#pragma once
#include "layout.h"

#include <string>

namespace nordwind {

// Rasterises a laid-out page into a PNG file via cairo's image surface.
// `width`/`height` are the viewport size in CSS pixels (1 unit = 1 px).
bool paint_to_png(const Layout& layout, const std::string& out_path, int width, int height,
                  const std::string& background = "#ffffff", float scroll_y = 0, float scale = 1.0f);

// Same render, encoded into memory. The live view server needs a frame without
// touching the filesystem on every repaint.
bool paint_to_png_buffer(const Layout& layout, std::string& out, int width, int height,
                         const std::string& background = "#ffffff", float scroll_y = 0,
                         float scale = 1.0f);

}  // namespace nordwind
