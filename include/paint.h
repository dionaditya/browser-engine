#pragma once
#include "layout.h"

#include <string>
#include <vector>

// Matches cairo.h's own typedef, so this header works with either backend.
struct _cairo;
typedef struct _cairo cairo_t;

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

// Encode an already-painted BGRA/ARGB32 frame buffer (premultiplied, little-endian)
// as PNG. The live view keeps the RGBA fast path for scrolling and only encodes
// on the way out, so this is the bridge between them.
bool png_encode_bgra(const unsigned char* data, int stride, int w, int h, std::string& out,
                     int level);

// Shift the pixels already in a device-scale buffer by `dy_rows` (positive =
// content moves up, i.e. scrolling down), leaving the exposed rows undefined.
// Done through cairo so its notion of the surface cannot overwrite the move.
void scroll_buffer(std::vector<unsigned char>& out, int stride, int width, int height,
                   int device, int dy_rows);

// Paint only the document rows [y0, y1) (CSS px, *page* coordinates) into an
// existing device-scale buffer, leaving every other pixel untouched. This is the
// scroll fast path: shift the previous frame, repaint the band that came into
// view (plus the bands a sticky/fixed box can occupy), and nothing else.
bool paint_rows_into(std::vector<unsigned char>& out, int stride, int width, int height,
                     const Layout& layout, const std::string& background, float scroll_y,
                     float scale, int device, float y0, float y1);

// The viewport scrollbar, redrawn over an existing buffer (surface space, no page
// translate) — it is viewport-anchored, so a scrolled frame cannot blit it.
void paint_chrome_into(std::vector<unsigned char>& out, int stride, int width, int height,
                       const Layout& layout, float scroll_y, int device);

// Start an opacity group. Both backends implement this: Skity's software canvas
// has no cheap full-frame layer, so it bounds the group to the element's box;
// cairo ignores the hint and uses its clip extents.
void nw_push_group_rect(cairo_t* cr, double x, double y, double w, double h);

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
