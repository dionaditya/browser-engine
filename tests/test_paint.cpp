#include "dom.h"
#include "layout.h"
#include "paint.h"

#include <cairo.h>

#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>

using namespace nordwind;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

#ifndef SAMPLE_DIR
#define SAMPLE_DIR "samples"
#endif

int main() {
    std::ifstream in(std::string(SAMPLE_DIR) + "/layout-rich.html");
    if (!in) {
        std::printf("FAIL: cannot open sample\n");
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    auto doc = parse_html(ss.str());

    const int width = 800;
    auto layout = compute_layout(doc.get(), static_cast<float>(width));
    check(layout && layout->root, "layout produced a root box");
    if (!layout || !layout->root) return 1;

    const int height = static_cast<int>(std::ceil(layout->root->height));
    check(height > 100, "page is tall enough to paint");

    const std::string out = "paint-test.png";
    check(paint_to_png(*layout, out, width, height, "#ffffff"), "painting to PNG succeeds");

    // Read the PNG back: dimensions must match and the pixels must not be blank.
    cairo_surface_t* png = cairo_image_surface_create_from_png(out.c_str());
    check(cairo_surface_status(png) == CAIRO_STATUS_SUCCESS, "the PNG is readable by cairo");
    if (cairo_surface_status(png) == CAIRO_STATUS_SUCCESS) {
        check(cairo_image_surface_get_width(png) == width, "PNG width matches the viewport");
        check(cairo_image_surface_get_height(png) == height, "PNG height matches the layout");

        cairo_surface_flush(png);
        const unsigned char* data = cairo_image_surface_get_data(png);
        const int stride = cairo_image_surface_get_stride(png);
        long non_white = 0;
        if (data) {
            for (int y = 0; y < height; ++y) {
                const unsigned char* row = data + y * stride;
                for (int x = 0; x < width; ++x) {
                    const unsigned char b = row[x * 4 + 0];
                    const unsigned char g = row[x * 4 + 1];
                    const unsigned char r = row[x * 4 + 2];
                    if (r < 240 || g < 240 || b < 240) ++non_white;
                }
            }
        }
        std::printf("painted %s: %dx%d, %ld non-white pixels\n", out.c_str(), width, height,
                    non_white);
        check(non_white > 5000, "text and backgrounds actually got painted");
    }
    cairo_surface_destroy(png);

    std::ifstream f(out, std::ios::binary | std::ios::ate);
    check(f && f.tellg() > 2000, "PNG file has real content");

    if (failures == 0) std::printf("test_paint: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
