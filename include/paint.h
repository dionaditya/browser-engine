#pragma once
#include "layout.h"

#include <string>

namespace nordwind {

// Rasterises a laid-out page into a PNG file via cairo's image surface.
// `width`/`height` are the viewport size in CSS pixels (1 unit = 1 px).
bool paint_to_png(const Layout& layout, const std::string& out_path, int width, int height,
                  const std::string& background = "#ffffff", float scroll_y = 0);

}  // namespace nordwind
