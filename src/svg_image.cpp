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
        // Non-base64 data URLs are percent-encoded: `%23` is `#`, and every icon
        // that writes its fill as `fill="%23000"` parses as garbage otherwise.
        // `+` stays literal — it is only a space in query strings, not here.
        out.clear();
        out.reserve(payload.size());
        auto hex = [](char c) -> int {
            if (c >= '0' && c <= '9') return c - '0';
            if (c >= 'a' && c <= 'f') return c - 'a' + 10;
            if (c >= 'A' && c <= 'F') return c - 'A' + 10;
            return -1;
        };
        for (size_t i = 0; i < payload.size(); ++i) {
            if (payload[i] == '%' && i + 2 < payload.size()) {
                const int hi = hex(payload[i + 1]), lo = hex(payload[i + 2]);
                if (hi >= 0 && lo >= 0) {
                    out.push_back(static_cast<char>(hi * 16 + lo));
                    i += 2;
                    continue;
                }
            }
            out.push_back(payload[i]);
        }
        return !out.empty();
    }
    if (url.rfind("http", 0) == 0) {
        std::string err;
        return fetch_url(url, out, err) && !out.empty();
    }
    std::string path = url;
    if (path.rfind("file://", 0) == 0) path = path.substr(7);
    std::ifstream in(path, std::ios::binary);
    if (!in) return false;
    std::ostringstream ss;
    ss << in.rdbuf();
    out = ss.str();
    return !out.empty();
}

bool paint_svg_url(cairo_t* cr, const std::string& url, double x, double y, double w, double h,
                   const std::string& tint) {
    std::string svg;
    if (!load_asset_bytes(url, svg)) return false;
    if (svg.find("<svg") == std::string::npos) return false;
    const int iw = static_cast<int>(std::lround(w));
    const int ih = static_cast<int>(std::lround(h));
    if (iw < 1 || ih < 1) return false;
    std::vector<char> text(svg.begin(), svg.end());
    text.push_back('\0');
    NSVGimage* image = nsvgParse(text.data(), "px", 96.0f);
    if (!image || image->width <= 0 || image->height <= 0) {
        if (image) nsvgDelete(image);
        return false;
    }
    NSVGrasterizer* rast = nsvgCreateRasterizer();
    if (!rast) { nsvgDelete(image); return false; }
    std::vector<unsigned char> rgba(static_cast<size_t>(iw) * ih * 4, 0);
    const float scale = std::min(static_cast<float>(iw) / image->width,
                                 static_cast<float>(ih) / image->height);
    const float ox = (iw - image->width * scale) * 0.5f;
    const float oy = (ih - image->height * scale) * 0.5f;
    nsvgRasterize(rast, image, ox, oy, scale, rgba.data(), iw, ih, iw * 4);
    nsvgDeleteRasterizer(rast);
    nsvgDelete(image);

    unsigned tr = 0, tg = 0, tb = 0;
    const bool recolor = !tint.empty() && tint != "transparent";
    if (recolor) {
        unsigned v = 0;
        std::sscanf(tint.c_str() + (tint[0] == '#' ? 1 : 0), "%x", &v);
        if (tint.size() >= 7) { tr = (v >> 16) & 255; tg = (v >> 8) & 255; tb = v & 255; }
    }
    std::vector<unsigned char> bgra(rgba.size(), 0);
    bool any = false;
    for (size_t i = 0; i + 3 < rgba.size(); i += 4) {
        const unsigned a = rgba[i + 3];
        if (a == 0) continue;
        any = true;
        const unsigned r = recolor ? tr : rgba[i + 0];
        const unsigned g = recolor ? tg : rgba[i + 1];
        const unsigned b = recolor ? tb : rgba[i + 2];
        bgra[i + 0] = static_cast<unsigned char>((b * a + 127) / 255);
        bgra[i + 1] = static_cast<unsigned char>((g * a + 127) / 255);
        bgra[i + 2] = static_cast<unsigned char>((r * a + 127) / 255);
        bgra[i + 3] = static_cast<unsigned char>(a);
    }
    if (!any) return false;
    cairo_surface_t* surface =
        cairo_image_surface_create_for_data(bgra.data(), CAIRO_FORMAT_ARGB32, iw, ih, iw * 4);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return false;
    }
    cairo_save(cr);
    cairo_set_source_surface(cr, surface, x, y);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surface);
    return true;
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
    if (std::getenv("NW_DEBUG_SVG"))
        std::fprintf(stderr, "[svg] %s bytes=%zu parsed=%d\n",
                     box->image_url.substr(0, 100).c_str(), svg.size(), image ? 1 : 0);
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
