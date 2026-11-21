// Skity backend for nordwind's painter, exposed through the subset of the
// cairo API that src/paint.cpp actually calls (see src/raster/skity/cairo.h).
//
// Why a shim and not a rewrite of paint.cpp: paint.cpp owns ~2000 lines of CSS
// paint semantics (stop lists, shadow stacking, blur emulation, SVG arcs,
// object-fit) and none of that is the rasteriser. Raising cairo's API in front
// of Skity's software canvas keeps exactly one painter and makes the swap an
// A/B you can measure: same geometry, different rasteriser.

#include <cairo.h>

#include <cairo-ft.h>

#include <algorithm>
#include <cmath>
#include <cstring>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include <png.h>
#include <skity/skity.hpp>

#include "text.h"

// --- skity-backed surface ------------------------------------------------

struct _cairo_surface {
    int width = 0;
    int height = 0;
    int stride = 0;
    unsigned char* data = nullptr;
    std::shared_ptr<skity::Data> owned;   // set when this surface owns its pixels
    std::shared_ptr<skity::Pixmap> pixmap;
    cairo_status_t status = CAIRO_STATUS_SUCCESS;
    bool is_group = false;
};

namespace {

skity::Rect rect_of(double x, double y, double w, double h) {
    return skity::Rect::MakeLTRB(static_cast<float>(x), static_cast<float>(y),
                                 static_cast<float>(x + w), static_cast<float>(y + h));
}

void noop_release(const void*, void*) {}

// Cairo ARGB32 on a little-endian host is B,G,R,A in memory with premultiplied
// channels; that is exactly Skity's kBGRA + kPremul_AlphaType, so the pixel
// buffer nordwind already encodes and blits stays byte-compatible.
std::unique_ptr<skity::Bitmap> wrap_bitmap(cairo_surface_t* s) {
    if (!s || !s->data) return nullptr;
    if (!s->pixmap) {
        auto data = skity::Data::MakeWithProc(s->data, static_cast<size_t>(s->stride) * s->height,
                                             noop_release, nullptr);
        s->pixmap = std::make_shared<skity::Pixmap>(data, static_cast<size_t>(s->stride),
                                                    static_cast<uint32_t>(s->width),
                                                    static_cast<uint32_t>(s->height),
                                                    skity::AlphaType::kPremul_AlphaType,
                                                    skity::ColorType::kBGRA);
    }
    return std::make_unique<skity::Bitmap>(s->pixmap, false);
}

}  // namespace

// --- pattern -------------------------------------------------------------

struct _cairo_pattern {
    enum Kind { LINEAR, RADIAL, SURFACE } kind = LINEAR;
    double x0 = 0, y0 = 0, x1 = 0, y1 = 0;
    double r0 = 0, r1 = 0;
    cairo_matrix_t matrix{1, 0, 0, 1, 0, 0};
    bool has_matrix = false;
    cairo_extend_t extend = CAIRO_EXTEND_PAD;
    std::vector<std::pair<double, skity::Vec4>> stops;
    cairo_surface_t* surface = nullptr;
};

struct _cairo_font_face {
    std::shared_ptr<skity::Typeface> typeface;
    std::string path;
};

// --- context -------------------------------------------------------------

struct _cairo {
    cairo_surface_t* target = nullptr;
    std::unique_ptr<skity::Bitmap> bitmap;
    std::unique_ptr<skity::Canvas> canvas;

    skity::Path path;
    bool path_started = false;

    enum SourceKind { SRC_COLOR, SRC_PATTERN, SRC_IMAGE, SRC_GROUP } source = SRC_COLOR;
    skity::Vec4 color{0, 0, 0, 1};
    cairo_pattern_t* pattern = nullptr;
    cairo_surface_t* image = nullptr;
    double image_x = 0, image_y = 0;
    // Device-space origin of a popped group's surface (see cairo_pop_group_to_source).
    float group_gx = 0, group_gy = 0;

    double line_width = 1.0;
    cairo_fill_rule_t fill_rule = CAIRO_FILL_RULE_WINDING;
    cairo_font_face_t* font_face = nullptr;
    double font_size = 16.0;

    struct Saved {
        SourceKind source;
        skity::Vec4 color;
        cairo_pattern_t* pattern;
        cairo_surface_t* image;
        double image_x, image_y;
        double line_width;
        cairo_fill_rule_t fill_rule;
        cairo_font_face_t* font_face;
        double font_size;
    };
    std::vector<Saved> stack;

    struct Group {
        cairo_surface_t* surf = nullptr;
        std::unique_ptr<skity::Bitmap> bitmap;
        std::unique_ptr<skity::Canvas> canvas;
        cairo_surface_t* target = nullptr;
        size_t stack_size = 0;
        // Device-space origin of the group surface: groups are clipped to the
        // current clip bounds, not to the whole frame.
        int gx = 0, gy = 0;
    };
    std::vector<Group> groups;
};

namespace {

skity::Paint make_paint(cairo_t* cr, bool stroke) {
    skity::Paint p;
    p.SetAntiAlias(true);
    if (stroke) {
        p.SetStyle(skity::Paint::kStroke_Style);
        p.SetStrokeWidth(static_cast<float>(cr->line_width));
    } else {
        p.SetStyle(skity::Paint::kFill_Style);
    }
    if (cr->source == _cairo::SRC_PATTERN && cr->pattern) {
        cairo_pattern_t* pat = cr->pattern;
        std::vector<skity::Vec4> colors;
        std::vector<float> offsets;
        for (auto& s : pat->stops) {
            colors.push_back(s.second);
            offsets.push_back(static_cast<float>(s.first));
        }
        if (colors.size() >= 2) {
            skity::TileMode tile = skity::TileMode::kClamp;
            if (pat->extend == CAIRO_EXTEND_REPEAT) tile = skity::TileMode::kRepeat;
            if (pat->extend == CAIRO_EXTEND_REFLECT) tile = skity::TileMode::kMirror;
            std::shared_ptr<skity::Shader> shader;
            if (pat->kind == _cairo_pattern::LINEAR) {
                skity::Point pts[2];
                pts[0] = skity::Point(static_cast<float>(pat->x0), static_cast<float>(pat->y0), 0, 1);
                pts[1] = skity::Point(static_cast<float>(pat->x1), static_cast<float>(pat->y1), 0, 1);
                shader = skity::Shader::MakeLinear(pts, colors.data(), offsets.data(),
                                                   static_cast<int>(colors.size()), tile);
            } else if (pat->kind == _cairo_pattern::RADIAL) {
                shader = skity::Shader::MakeRadial(skity::Point(0, 0, 0, 1), 1.f, colors.data(),
                                                   offsets.data(),
                                                   static_cast<int>(colors.size()), tile);
            }
            if (shader) p.SetShader(shader);
        }
    } else {
        p.SetColor4f(skity::Color4f{cr->color.x, cr->color.y, cr->color.z, cr->color.w});
    }
    return p;
}

std::map<const void*, std::shared_ptr<skity::Typeface>> g_typefaces;
std::map<std::pair<const void*, int>, std::shared_ptr<skity::Font>> g_fonts;

std::shared_ptr<skity::Typeface> typeface_for(cairo_font_face_t* ff) {
    if (!ff) return nullptr;
    if (ff->typeface) return ff->typeface;
    if (ff->path.empty()) return nullptr;
    auto it = g_typefaces.find(ff);
    if (it != g_typefaces.end()) return it->second;
    auto tf = skity::Typeface::MakeFromFile(ff->path.c_str());
    g_typefaces.emplace(ff, tf);
    return tf;
}

const char* g_png_target = nullptr;
std::string* g_png_buffer = nullptr;

void png_write_mem(png_structp png, png_bytep data, png_size_t len) {
    g_png_buffer->append(reinterpret_cast<const char*>(data), len);
}

}  // namespace

// --- surface API ---------------------------------------------------------

extern "C" {

void cairo_matrix_init(cairo_matrix_t* m, double xx, double yx, double xy, double yy, double x0,
                       double y0) {
    if (!m) return;
    m->xx = xx;
    m->yx = yx;
    m->xy = xy;
    m->yy = yy;
    m->x0 = x0;
    m->y0 = y0;
}

cairo_surface_t* cairo_image_surface_create(cairo_format_t format, int width, int height) {
    (void)format;
    if (width < 1 || height < 1) return nullptr;
    auto* s = new _cairo_surface();
    s->width = width;
    s->height = height;
    s->stride = width * 4;
    // One zero-filled allocation, like cairo's image surface. (Copying a
    // std::vector of zeros here cost 2x the memory and a full memcpy — on a
    // 1280x20000 frame that alone was ~400 ms per group surface.)
    const size_t bytes = static_cast<size_t>(s->stride) * height;
    void* pixels = std::calloc(1, bytes);
    if (!pixels) {
        delete s;
        return nullptr;
    }
    s->owned = skity::Data::MakeWithProc(pixels, bytes, [](const void* p, void*) { std::free(const_cast<void*>(p)); }, nullptr);
    s->data = static_cast<unsigned char*>(pixels);
    s->pixmap = std::make_shared<skity::Pixmap>(s->owned, static_cast<size_t>(s->stride),
                                                static_cast<uint32_t>(width),
                                                static_cast<uint32_t>(height),
                                                skity::AlphaType::kPremul_AlphaType,
                                                skity::ColorType::kBGRA);
    return s;
}

cairo_surface_t* cairo_image_surface_create_for_data(unsigned char* data, cairo_format_t format,
                                                     int width, int height, int stride) {
    (void)format;
    if (!data || width < 1 || height < 1) return nullptr;
    auto* s = new _cairo_surface();
    s->width = width;
    s->height = height;
    s->stride = stride;
    s->data = data;
    return s;
}

void cairo_surface_destroy(cairo_surface_t* s) { delete s; }

cairo_status_t cairo_surface_status(cairo_surface_t* s) {
    return s ? s->status : CAIRO_STATUS_NULL_POINTER;
}

cairo_surface_t* cairo_image_surface_create_from_png(const char* filename) {
    if (!filename) return nullptr;
    FILE* f = std::fopen(filename, "rb");
    if (!f) return nullptr;
    png_structp png = png_create_read_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!png || !info || setjmp(png_jmpbuf(png))) {
        if (png) png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(f);
        return nullptr;
    }
    png_init_io(png, f);
    png_read_info(png, info);
    const int w = static_cast<int>(png_get_image_width(png, info));
    const int h = static_cast<int>(png_get_image_height(png, info));
    const int color = png_get_color_type(png, info);
    const int depth = png_get_bit_depth(png, info);
    if (depth == 16) png_set_strip_16(png);
    if (color == PNG_COLOR_TYPE_PALETTE) png_set_palette_to_rgb(png);
    if (color == PNG_COLOR_TYPE_GRAY && depth < 8) png_set_expand_gray_1_2_4_to_8(png);
    if (png_get_valid(png, info, PNG_INFO_tRNS)) png_set_tRNS_to_alpha(png);
    if (color == PNG_COLOR_TYPE_RGB || color == PNG_COLOR_TYPE_GRAY ||
        color == PNG_COLOR_TYPE_PALETTE)
        png_set_filler(png, 0xFF, PNG_FILLER_AFTER);
    if (color == PNG_COLOR_TYPE_GRAY || color == PNG_COLOR_TYPE_GRAY_ALPHA)
        png_set_gray_to_rgb(png);
    png_read_update_info(png, info);
    auto* s = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
    if (!s) {
        png_destroy_read_struct(&png, &info, nullptr);
        std::fclose(f);
        return nullptr;
    }
    std::vector<unsigned char> row(static_cast<size_t>(png_get_rowbytes(png, info)));
    for (int y = 0; y < h; ++y) {
        png_read_row(png, row.data(), nullptr);
        unsigned char* dst = s->data + static_cast<size_t>(y) * s->stride;
        for (int x = 0; x < w; ++x) {
            const unsigned a = row[x * 4 + 3];
            const unsigned r = row[x * 4 + 0], g = row[x * 4 + 1], b = row[x * 4 + 2];
            dst[x * 4 + 0] = static_cast<unsigned char>(b * a / 255);
            dst[x * 4 + 1] = static_cast<unsigned char>(g * a / 255);
            dst[x * 4 + 2] = static_cast<unsigned char>(r * a / 255);
            dst[x * 4 + 3] = static_cast<unsigned char>(a);
        }
    }
    png_read_end(png, nullptr);
    png_destroy_read_struct(&png, &info, nullptr);
    std::fclose(f);
    s->pixmap->NotifyPixelsChanged();
    return s;
}

void cairo_surface_flush(cairo_surface_t* s) {
    if (s && s->pixmap) s->pixmap->NotifyPixelsChanged();
}

void cairo_surface_mark_dirty(cairo_surface_t* s) {
    if (s && s->pixmap) s->pixmap->NotifyPixelsChanged();
}

unsigned char* cairo_image_surface_get_data(cairo_surface_t* s) { return s ? s->data : nullptr; }
int cairo_image_surface_get_stride(cairo_surface_t* s) { return s ? s->stride : 0; }
int cairo_image_surface_get_width(cairo_surface_t* s) { return s ? s->width : 0; }
int cairo_image_surface_get_height(cairo_surface_t* s) { return s ? s->height : 0; }

cairo_surface_type_t cairo_surface_get_type(cairo_surface_t* s) {
    (void)s;
    return CAIRO_SURFACE_TYPE_IMAGE;
}

const char* cairo_status_to_string(cairo_status_t status) {
    switch (status) {
        case CAIRO_STATUS_SUCCESS: return "success";
        case CAIRO_STATUS_NULL_POINTER: return "null pointer";
        case CAIRO_STATUS_NO_MEMORY: return "no memory";
        default: return "invalid status";
    }
}

cairo_status_t cairo_surface_write_to_png_stream(cairo_surface_t* s, cairo_write_func_t write_func,
                                                 void* closure) {
    if (!s || !s->data || !write_func) return CAIRO_STATUS_NULL_POINTER;
    g_png_buffer = new std::string();
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    png_infop info = png ? png_create_info_struct(png) : nullptr;
    if (!png || !info) {
        if (png) png_destroy_write_struct(&png, &info);
        delete g_png_buffer;
        g_png_buffer = nullptr;
        return CAIRO_STATUS_NO_MEMORY;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        delete g_png_buffer;
        g_png_buffer = nullptr;
        return CAIRO_STATUS_INVALID_STATUS;
    }
    png_set_write_fn(png, nullptr, png_write_mem, nullptr);
    png_set_IHDR(png, info, s->width, s->height, 8, PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE,
                 PNG_COMPRESSION_TYPE_DEFAULT, PNG_FILTER_TYPE_DEFAULT);
    png_write_info(png, info);
    // Cairo writes straight (non-premultiplied) colour; the frames here are
    // opaque, so alpha is dropped and each channel is divided back out.
    std::vector<unsigned char> row(static_cast<size_t>(s->width) * 3);
    for (int y = 0; y < s->height; ++y) {
        const unsigned char* src = s->data + static_cast<size_t>(y) * s->stride;
        for (int x = 0; x < s->width; ++x) {
            const unsigned char a = src[x * 4 + 3];
            for (int c = 0; c < 3; ++c) {
                unsigned v = src[x * 4 + c];
                row[x * 3 + (2 - c)] = a ? static_cast<unsigned char>(std::min(255u, v * 255u / a)) : 0;
            }
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, nullptr);
    png_destroy_write_struct(&png, &info);
    write_func(closure, reinterpret_cast<const unsigned char*>(g_png_buffer->data()),
               static_cast<unsigned int>(g_png_buffer->size()));
    delete g_png_buffer;
    g_png_buffer = nullptr;
    return CAIRO_STATUS_SUCCESS;
}

cairo_status_t cairo_surface_write_to_png(cairo_surface_t* s, const char* filename) {
    if (!s || !filename) return CAIRO_STATUS_NULL_POINTER;
    FILE* f = std::fopen(filename, "wb");
    if (!f) return CAIRO_STATUS_INVALID_STATUS;
    std::string buffer;
    g_png_buffer = &buffer;
    cairo_status_t st = cairo_surface_write_to_png_stream(
        s,
        [](void* closure, const unsigned char* data, unsigned int len) {
            auto* out = static_cast<std::string*>(closure);
            out->append(reinterpret_cast<const char*>(data), len);
            return CAIRO_STATUS_SUCCESS;
        },
        &buffer);
    if (st == CAIRO_STATUS_SUCCESS) std::fwrite(buffer.data(), 1, buffer.size(), f);
    std::fclose(f);
    g_png_buffer = nullptr;
    return st;
}

// --- context ------------------------------------------------------------

cairo_t* cairo_create(cairo_surface_t* target) {
    if (!target) return nullptr;
    auto* cr = new _cairo();
    cr->target = target;
    cr->bitmap = wrap_bitmap(target);
    if (!cr->bitmap) {
        delete cr;
        return nullptr;
    }
    cr->canvas = skity::Canvas::MakeSoftwareCanvas(cr->bitmap.get());
    return cr;
}

void cairo_destroy(cairo_t* cr) { delete cr; }

cairo_surface_t* cairo_get_target(cairo_t* cr) { return cr ? cr->target : nullptr; }

void cairo_save(cairo_t* cr) {
    if (!cr) return;
    cr->stack.push_back({cr->source, cr->color, cr->pattern, cr->image, cr->image_x, cr->image_y,
                         cr->line_width, cr->fill_rule, cr->font_face, cr->font_size});
    cr->canvas->Save();
}

void cairo_restore(cairo_t* cr) {
    if (!cr || cr->stack.empty()) return;
    auto s = cr->stack.back();
    cr->stack.pop_back();
    cr->source = s.source;
    cr->color = s.color;
    cr->pattern = s.pattern;
    cr->image = s.image;
    cr->image_x = s.image_x;
    cr->image_y = s.image_y;
    cr->line_width = s.line_width;
    cr->fill_rule = s.fill_rule;
    cr->font_face = s.font_face;
    cr->font_size = s.font_size;
    cr->canvas->Restore();
}

void cairo_new_path(cairo_t* cr) {
    if (!cr) return;
    cr->path.Reset();
    cr->path_started = false;
}

void cairo_new_sub_path(cairo_t* cr) { (void)cr; }

void cairo_move_to(cairo_t* cr, double x, double y) {
    if (!cr) return;
    cr->path.MoveTo(static_cast<float>(x), static_cast<float>(y));
    cr->path_started = true;
}

void cairo_line_to(cairo_t* cr, double x, double y) {
    if (!cr) return;
    if (!cr->path_started) {
        cr->path.MoveTo(static_cast<float>(x), static_cast<float>(y));
        cr->path_started = true;
        return;
    }
    cr->path.LineTo(static_cast<float>(x), static_cast<float>(y));
}

void cairo_curve_to(cairo_t* cr, double x1, double y1, double x2, double y2, double x3, double y3) {
    if (!cr) return;
    if (!cr->path_started) cr->path.MoveTo(static_cast<float>(x1), static_cast<float>(y1));
    cr->path.CubicTo(static_cast<float>(x1), static_cast<float>(y1), static_cast<float>(x2),
                     static_cast<float>(y2), static_cast<float>(x3), static_cast<float>(y3));
    cr->path_started = true;
}

void cairo_close_path(cairo_t* cr) {
    if (!cr || !cr->path_started) return;
    cr->path.Close();
}

void cairo_rectangle(cairo_t* cr, double x, double y, double w, double h) {
    if (!cr) return;
    cr->path.MoveTo(static_cast<float>(x), static_cast<float>(y));
    cr->path.LineTo(static_cast<float>(x + w), static_cast<float>(y));
    cr->path.LineTo(static_cast<float>(x + w), static_cast<float>(y + h));
    cr->path.LineTo(static_cast<float>(x), static_cast<float>(y + h));
    cr->path.Close();
    cr->path_started = true;
}

void cairo_arc(cairo_t* cr, double cx, double cy, double radius, double a1, double a2) {
    if (!cr) return;
    const double deg = 180.0 / M_PI;
    double sweep = (a2 - a1) * deg;
    if (sweep >= 360.0) sweep = 359.999;
    if (sweep <= -360.0) sweep = -359.999;
    const skity::Rect oval = rect_of(cx - radius, cy - radius, radius * 2, radius * 2);
    cr->path.ArcTo(oval, static_cast<float>(a1 * deg), static_cast<float>(sweep), false);
    cr->path_started = true;
}

void cairo_fill_preserve(cairo_t* cr) {
    if (!cr) return;
    cr->path.SetFillType(cr->fill_rule == CAIRO_FILL_RULE_EVEN_ODD
                             ? skity::Path::PathFillType::kEvenOdd
                             : skity::Path::PathFillType::kWinding);
    cr->canvas->DrawPath(cr->path, make_paint(cr, false));
}

void cairo_fill(cairo_t* cr) {
    cairo_fill_preserve(cr);
    cairo_new_path(cr);
}

void cairo_stroke(cairo_t* cr) {
    if (!cr) return;
    cr->canvas->DrawPath(cr->path, make_paint(cr, true));
    cairo_new_path(cr);
}

void cairo_clip(cairo_t* cr) {
    if (!cr) return;
    cr->path.SetFillType(cr->fill_rule == CAIRO_FILL_RULE_EVEN_ODD
                             ? skity::Path::PathFillType::kEvenOdd
                             : skity::Path::PathFillType::kWinding);
    cr->canvas->ClipPath(cr->path, skity::Canvas::ClipOp::kIntersect);
    cairo_new_path(cr);
}

void cairo_set_fill_rule(cairo_t* cr, cairo_fill_rule_t rule) {
    if (cr) cr->fill_rule = rule;
}

void cairo_set_line_width(cairo_t* cr, double width) {
    if (cr) cr->line_width = width;
}

void cairo_translate(cairo_t* cr, double tx, double ty) {
    if (cr) cr->canvas->Translate(static_cast<float>(tx), static_cast<float>(ty));
}

void cairo_scale(cairo_t* cr, double sx, double sy) {
    if (cr) cr->canvas->Scale(static_cast<float>(sx), static_cast<float>(sy));
}

void cairo_rotate(cairo_t* cr, double angle) {
    // Cairo rotates counter-clockwise in a y-down space, which is the same
    // visual direction as a positive Skity rotation.
    if (cr) cr->canvas->Rotate(static_cast<float>(angle * 180.0 / M_PI));
}

void cairo_transform(cairo_t* cr, const cairo_matrix_t* m) {
    if (!cr || !m) return;
    skity::Matrix matrix(static_cast<float>(m->xx), static_cast<float>(m->xy),
                         static_cast<float>(m->x0), static_cast<float>(m->yx),
                         static_cast<float>(m->yy), static_cast<float>(m->y0), 0.f, 0.f, 1.f);
    cr->canvas->Concat(matrix);
}

void cairo_user_to_device(cairo_t* cr, double* x, double* y) {
    if (!cr || !x || !y) return;
    skity::Vec2 src(static_cast<float>(*x), static_cast<float>(*y));
    skity::Vec2 dst;
    cr->canvas->GetTotalMatrix().MapPoints(&dst, &src, 1);
    *x = dst.x;
    *y = dst.y;
}

void cairo_user_to_device_distance(cairo_t* cr, double* dx, double* dy) {
    if (!cr || !dx || !dy) return;
    const auto m = cr->canvas->GetTotalMatrix();
    skity::Vec2 src[2] = {skity::Vec2(0, 0), skity::Vec2(static_cast<float>(*dx),
                                                      static_cast<float>(*dy))};
    skity::Vec2 dst[2];
    m.MapPoints(dst, src, 2);
    *dx = dst[1].x - dst[0].x;
    *dy = dst[1].y - dst[0].y;
}

void cairo_set_source_rgba(cairo_t* cr, double r, double g, double b, double a) {
    if (!cr) return;
    cr->source = _cairo::SRC_COLOR;
    cr->color = skity::Vec4{static_cast<float>(r), static_cast<float>(g), static_cast<float>(b),
                            static_cast<float>(a)};
    cr->pattern = nullptr;
    cr->image = nullptr;
}

void cairo_set_source_rgb(cairo_t* cr, double r, double g, double b) {
    cairo_set_source_rgba(cr, r, g, b, 1.0);
}

void cairo_set_source(cairo_t* cr, cairo_pattern_t* pattern) {
    if (!cr) return;
    cr->source = _cairo::SRC_PATTERN;
    cr->pattern = pattern;
    cr->image = nullptr;
}

void cairo_set_source_surface(cairo_t* cr, cairo_surface_t* surface, double x, double y) {
    if (!cr) return;
    cr->source = _cairo::SRC_IMAGE;
    cr->image = surface;
    cr->image_x = x;
    cr->image_y = y;
    cr->pattern = nullptr;
}

void cairo_paint(cairo_t* cr) { cairo_paint_with_alpha(cr, 1.0); }

void cairo_paint_with_alpha(cairo_t* cr, double alpha) {
    if (!cr || !cr->canvas) return;
    skity::Paint p = make_paint(cr, false);
    p.SetAlphaF(static_cast<float>(alpha));
    if (cr->source == _cairo::SRC_IMAGE && cr->image) {
        auto bmp = wrap_bitmap(cr->image);
        if (!bmp) return;
        if (cr->image->pixmap) cr->image->pixmap->NotifyPixelsChanged();
        auto img = skity::Image::MakeImage(cr->image->pixmap);
        if (!img) return;
        cr->canvas->Save();
        cr->canvas->Translate(static_cast<float>(cr->image_x), static_cast<float>(cr->image_y));
        const skity::Rect dst = rect_of(0, 0, cr->image->width, cr->image->height);
        cr->canvas->DrawImage(img, dst, skity::SamplingOptions(), &p);
        cr->canvas->Restore();
        return;
    }
    if (cr->source == _cairo::SRC_GROUP && cr->image) {
        // The group was rendered in device space; undo the page CTM so it lands
        // 1:1 on the target instead of being transformed a second time.
        // The composite's alpha is explicit: reusing the current source colour's
        // alpha (often 0 after a restore) made every group invisible.
        skity::Paint gp;
        gp.SetColor4f(skity::Color4f{1.f, 1.f, 1.f, static_cast<float>(alpha)});
        p = gp;
        if (cr->image->pixmap) cr->image->pixmap->NotifyPixelsChanged();
        auto img = skity::Image::MakeImage(cr->image->pixmap);
        if (!img) return;
        cr->canvas->Save();
        cr->canvas->ResetMatrix();
        const skity::Rect dst = rect_of(cr->group_gx, cr->group_gy, cr->image->width, cr->image->height);
        cr->canvas->DrawImage(img, dst, skity::SamplingOptions(), &p);
        cr->canvas->Restore();
        return;
    }
    if (cr->source == _cairo::SRC_PATTERN && cr->pattern && cr->pattern->has_matrix) {
        // Cairo's pattern matrix maps user space -> pattern space; Skity's
        // shaders sample *local* space, so the canvas needs the inverse:
        // C' = C · M⁻¹. Concatenating M itself collapses the unit-radius
        // radial to a dot (a 1/320 scale) and the gradient paints nothing.
        const cairo_matrix_t& m = cr->pattern->matrix;
        const double det = m.xx * m.yy - m.xy * m.yx;
        if (std::fabs(det) > 1e-12) {
            cairo_matrix_t inv;
            inv.xx = m.yy / det;
            inv.xy = -m.xy / det;
            inv.yx = -m.yx / det;
            inv.yy = m.xx / det;
            inv.x0 = -(inv.xx * m.x0 + inv.xy * m.y0);
            inv.y0 = -(inv.yx * m.x0 + inv.yy * m.y0);
            cr->canvas->Save();
            cairo_transform(cr, &inv);
            cr->canvas->DrawPaint(p);
            cr->canvas->Restore();
            return;
        }
    }
    cr->canvas->DrawPaint(p);
}

namespace {

// Start a group whose surface covers [gx,gx+gw) x [gy,gy+gh) in device pixels.
void push_group_device(cairo_t* cr, int gx, int gy, int gw, int gh) {
    if (!cr) return;
    cairo_save(cr);
    const skity::Matrix matrix = cr->canvas->GetTotalMatrix();
    _cairo::Group g;
    g.surf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, gw, gh);
    if (!g.surf) {
        cairo_restore(cr);
        return;
    }
    g.surf->is_group = true;
    g.target = cr->target;
    g.stack_size = cr->stack.size();
    g.gx = gx;
    g.gy = gy;
    // Park the parent canvas, then draw into the group surface with the same
    // CTM, shifted so the group's origin lands on (gx, gy).
    g.bitmap = std::move(cr->bitmap);
    g.canvas = std::move(cr->canvas);
    cr->target = g.surf;
    cr->bitmap = wrap_bitmap(g.surf);
    cr->canvas = skity::Canvas::MakeSoftwareCanvas(cr->bitmap.get());
    // Device-space offset applied *after* the page CTM: M' = T(-gx,-gy) · M.
    cr->canvas->SetMatrix(skity::Matrix::Translate(static_cast<float>(-gx),
                                                  static_cast<float>(-gy)) * matrix);
    cr->groups.push_back(std::move(g));
}

}  // namespace

void cairo_push_group(cairo_t* cr) {
    if (!cr) return;
    // Cairo sizes a group to the clip extents. Copying the whole frame instead
    // made every `opacity < 1` element on a 1280x20000 page allocate (and later
    // composite) 100 MB.
    int gx = 0, gy = 0, gw = cr->target->width, gh = cr->target->height;
    const skity::Rect clip = cr->canvas->GetGlobalClipBounds();
    if (!clip.IsEmpty() && clip.Width() < static_cast<float>(gw) * 0.98f &&
        clip.Height() < static_cast<float>(gh) * 0.98f) {
        gx = std::max(0, static_cast<int>(std::floor(clip.Left())) - 1);
        gy = std::max(0, static_cast<int>(std::floor(clip.Top())) - 1);
        const int x1 = std::min(gw, static_cast<int>(std::ceil(clip.Right())) + 1);
        const int y1 = std::min(gh, static_cast<int>(std::ceil(clip.Bottom())) + 1);
        if (x1 > gx && y1 > gy) {
            gw = x1 - gx;
            gh = y1 - gy;
        }
    }
    push_group_device(cr, gx, gy, gw, gh);
}

// nordwind's hook: bound the group to the element's box instead of the clip.
// An 18x18 translucent icon with no clip otherwise composites the whole frame.
void nw_skity_push_group_rect(cairo_t* cr, double x, double y, double w, double h) {
    if (!cr) return;
    double x0 = x, y0 = y, x1 = x + w, y1 = y + h;
    cairo_user_to_device(cr, &x0, &y0);
    cairo_user_to_device(cr, &x1, &y1);
    if (x0 > x1) std::swap(x0, x1);
    if (y0 > y1) std::swap(y0, y1);
    // Room for shadows, blur and sub-pixel edges; the box itself is exact.
    const double pad = 24.0;
    int gx = std::max(0, static_cast<int>(std::floor(x0 - pad)));
    int gy = std::max(0, static_cast<int>(std::floor(y0 - pad)));
    int gx1 = std::min(cr->target->width, static_cast<int>(std::ceil(x1 + pad)));
    int gy1 = std::min(cr->target->height, static_cast<int>(std::ceil(y1 + pad)));
    if (gx1 <= gx || gy1 <= gy) return;
    push_group_device(cr, gx, gy, gx1 - gx, gy1 - gy);
}

void cairo_pop_group_to_source(cairo_t* cr) {
    if (!cr || cr->groups.empty()) return;
    _cairo::Group g = std::move(cr->groups.back());
    cr->groups.pop_back();
    cr->target = g.target;
    cr->bitmap = std::move(g.bitmap);
    cr->canvas = std::move(g.canvas);
    // Resolve the group's pixels before they are read back as an image: the
    // software canvas batches work until a flush.
    if (cr->canvas) cr->canvas->Flush();
    cairo_restore(cr);
    cr->source = _cairo::SRC_GROUP;
    cr->image = g.surf;
    cr->group_gx = static_cast<float>(g.gx);
    cr->group_gy = static_cast<float>(g.gy);
    cr->image_x = 0;
    cr->image_y = 0;
    cr->pattern = nullptr;
}

// --- patterns -----------------------------------------------------------

cairo_pattern_t* cairo_pattern_create_linear(double x0, double y0, double x1, double y1) {
    auto* p = new _cairo_pattern();
    p->kind = _cairo_pattern::LINEAR;
    p->x0 = x0;
    p->y0 = y0;
    p->x1 = x1;
    p->y1 = y1;
    return p;
}

cairo_pattern_t* cairo_pattern_create_radial(double cx0, double cy0, double r0, double cx1,
                                             double cy1, double r1) {
    auto* p = new _cairo_pattern();
    p->kind = _cairo_pattern::RADIAL;
    p->x0 = cx0;
    p->y0 = cy0;
    p->r0 = r0;
    p->x1 = cx1;
    p->y1 = cy1;
    p->r1 = r1;
    return p;
}

void cairo_pattern_add_color_stop_rgba(cairo_pattern_t* p, double offset, double r, double g, double b,
                                       double a) {
    if (!p) return;
    p->stops.emplace_back(offset, skity::Vec4{static_cast<float>(r), static_cast<float>(g),
                                              static_cast<float>(b), static_cast<float>(a)});
}

void cairo_pattern_set_matrix(cairo_pattern_t* p, const cairo_matrix_t* m) {
    if (!p || !m) return;
    p->matrix = *m;
    p->has_matrix = true;
}

void cairo_pattern_set_extend(cairo_pattern_t* p, cairo_extend_t extend) {
    if (p) p->extend = extend;
}

void cairo_pattern_destroy(cairo_pattern_t* p) { delete p; }

// --- text ---------------------------------------------------------------

cairo_font_face_t* cairo_ft_font_face_create_for_ft_face(FT_Face face, int load_flags) {
    (void)load_flags;
    if (!face) return nullptr;
    auto* ff = new _cairo_font_face();
    ff->path = nordwind::font_path_for_face(face);
    return ff;
}

void cairo_font_face_destroy(cairo_font_face_t* ff) { delete ff; }

void cairo_set_font_face(cairo_t* cr, cairo_font_face_t* ff) {
    if (cr) cr->font_face = ff;
}

void cairo_set_font_size(cairo_t* cr, double size) {
    if (cr) cr->font_size = size;
}

void cairo_show_glyphs(cairo_t* cr, const cairo_glyph_t* glyphs, int num_glyphs) {
    if (!cr || !glyphs || num_glyphs <= 0 || !cr->font_face) return;
    auto tf = typeface_for(cr->font_face);
    if (!tf) return;
    auto key = std::make_pair(static_cast<const void*>(tf.get()), static_cast<int>(cr->font_size));
    auto it = g_fonts.find(key);
    if (it == g_fonts.end()) {
        it = g_fonts
                 .emplace(key, std::make_shared<skity::Font>(tf, static_cast<float>(cr->font_size)))
                 .first;
    }
    std::vector<skity::GlyphID> ids(static_cast<size_t>(num_glyphs));
    std::vector<float> xs(static_cast<size_t>(num_glyphs)), ys(static_cast<size_t>(num_glyphs));
    for (int i = 0; i < num_glyphs; ++i) {
        ids[i] = static_cast<skity::GlyphID>(glyphs[i].index);
        xs[i] = static_cast<float>(glyphs[i].x);
        ys[i] = static_cast<float>(glyphs[i].y);
    }
    cr->canvas->DrawGlyphs(num_glyphs, ids.data(), xs.data(), ys.data(), *it->second,
                           make_paint(cr, false));
}

}  // extern "C"

namespace nordwind {
void nw_push_group_rect(cairo_t* cr, double x, double y, double w, double h) {
    nw_skity_push_group_rect(cr, x, y, w, h);
}
}  // namespace nordwind
