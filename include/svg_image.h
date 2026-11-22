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

// Rasterises an SVG URL into a rectangle. A non-empty `tint` ("#rrggbb") recolours
// every opaque pixel, which is what `mask-image` icons need.
bool paint_svg_url(cairo_t* cr, const std::string& url, double x, double y, double w, double h,
                   const std::string& tint);

}  // namespace nordwind
