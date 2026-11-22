#include "svg_image.h"

#include "layout.h"
#include "page.h"

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <sstream>
#include <vector>

#define NANOSVG_IMPLEMENTATION
#define NANOSVG_ALL_COLOR_KEYWORDS
#include "nanosvg/nanosvg.h"
#define NANOSVGRAST_IMPLEMENTATION
#include "nanosvg/nanosvgrast.h"

namespace nordwind {
namespace {

bool b64_decode(const std::string& in, std::string& out) {
    auto val = [](char c) -> int {
        if (c >= 'A' && c <= 'Z') return c - 'A';
        if (c >= 'a' && c <= 'z') return c - 'a' + 26;
        if (c >= '0' && c <= '9') return c - '0' + 52;
        if (c == '+') return 62;
        if (c == '/') return 63;
        return -1;
    };
    int acc = 0, bits = -8;
    for (unsigned char c : in) {
        const int d = val(static_cast<char>(c));
        if (d < 0) continue;
        acc = (acc << 6) + d;
        bits += 6;
        if (bits >= 0) {
            out.push_back(static_cast<char>((acc >> bits) & 0xFF));
            bits -= 8;
        }
    }
    return !out.empty();
}

}  // namespace

bool load_asset_bytes(const std::string& url, std::string& out) {
    if (url.rfind("data:", 0) == 0) {
        const size_t comma = url.find(',');
        if (comma == std::string::npos) return false;
        const std::string meta = url.substr(5, comma - 5);
        const std::string payload = url.substr(comma + 1);
        if (meta.find("base64") != std::string::npos) return b64_decode(payload, out);
        out = payload;   // percent-encoded SVG works for most icon data URLs
        return !out.empty();
    }
    if (url.rfind("http", 0) == 0) {
        std::string err;
        return fetch_url(url, out, err) && !out.empty();
    }
    std::ifstream in(url, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return !out.empty();
}

bool paint_svg_image(cairo_t* cr, const Box* box, const std::string& svg) {
    if (svg.find("<svg") == std::string::npos) return false;
    const int w = static_cast<int>(std::lround(box->width));
    const int h = static_cast<int>(std::lround(box->height));
    if (w < 1 || h < 1) return false;

    // nsvgParse mutates the buffer.
    std::vector<char> text(svg.begin(), svg.end());
    text.push_back('\0');
    NSVGimage* image = nsvgParse(text.data(), "px", 96.0f);
    if (!image) return false;
    if (image->width <= 0 || image->height <= 0) {
        nsvgDelete(image);
        return false;
    }
    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (!rast) {
        nsvgDelete(image);
        return false;
    }
    std::vector<unsigned char> rgba(static_cast<size_t>(w) * h * 4, 0);
    const float scale = std::min(static_cast<float>(w) / image->width,
                                 static_cast<float>(h) / image->height);
    nsvgRasterize(rast, image, 0, 0, scale, rgba.data(), w, h, w * 4);
    nsvgDeleteRasterizer(rast);
    nsvgDelete(image);

    // Cairo ARGB32 on little-endian is premultiplied BGRA; nanosvg emits straight
    // RGBA, so swap and premultiply.
    std::vector<unsigned char> bgra(rgba.size(), 0);
    bool any = false;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        const unsigned a = rgba[i + 3];
        if (a == 0) continue;
        any = true;
        const unsigned r = rgba[i + 0], g = rgba[i + 1], b = rgba[i + 2];
        bgra[i + 0] = static_cast<unsigned char>((b * a + 127) / 255);
        bgra[i + 1] = static_cast<unsigned char>((g * a + 127) / 255);
        bgra[i + 2] = static_cast<unsigned char>((r * a + 127) / 255);
        bgra[i + 3] = static_cast<unsigned char>(a);
    }
    if (!any) return false;

    cairo_surface_t* surface = cairo_image_surface_create_for_data(
        bgra.data(), CAIRO_FORMAT_ARGB32, w, h, w * 4);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return false;
    }
    cairo_save(cr);
    cairo_set_source_surface(cr, surface, box->x, box->y);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surface);
    return true;
}

}  // namespace nordwind
