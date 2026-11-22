#pragma once

#include <cairo.h>
#include <string>

struct Box;

namespace nordwind {

// Fetches an asset (http(s), file path or data: URL) into `out`.
bool load_asset_bytes(const std::string& url, std::string& out);

// Rasterises an SVG document into `box`'s rectangle and paints it. Returns false
// when the bytes are not an SVG the rasteriser understands, so callers can fall
// back to the bitmap path.
bool paint_svg_image(cairo_t* cr, const Box* box, const std::string& svg);

}  // namespace nordwind
