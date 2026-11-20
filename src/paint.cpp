#include "paint.h"

#include "text.h"

#include "image.h"

#include <cairo.h>
#include <cairo-ft.h>

#include <cctype>
#include <cmath>
#include <cstdio>
#include <map>
#include <string>
#include <vector>

namespace nordwind {
namespace {

struct Rgb {
    double r = 0, g = 0, b = 0;
    bool ok = false;
};

int hexval(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

std::string lowered(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

std::string trimmed(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

// Supports #rgb, #rrggbb and a small set of keywords. Enough for the samples;
// a full CSS colour parser is not part of P6.
Rgb parse_color(const std::string& raw) {
    Rgb c;
    const std::string s = lowered(trimmed(raw));
    if (s.empty() || s == "transparent") return c;

    if (s[0] == '#') {
        const std::string hex = s.substr(1);
        if (hex.size() == 3) {
            int v[3];
            for (int i = 0; i < 3; ++i) {
                const int h = hexval(hex[i]);
                if (h < 0) return c;
                v[i] = h * 17;
            }
            c.r = v[0] / 255.0;
            c.g = v[1] / 255.0;
            c.b = v[2] / 255.0;
            c.ok = true;
            return c;
        }
        if (hex.size() == 6) {
            const int r0 = hexval(hex[0]), r1 = hexval(hex[1]);
            const int g0 = hexval(hex[2]), g1 = hexval(hex[3]);
            const int b0 = hexval(hex[4]), b1 = hexval(hex[5]);
            if (r0 < 0 || r1 < 0 || g0 < 0 || g1 < 0 || b0 < 0 || b1 < 0) return c;
            c.r = (r0 * 16 + r1) / 255.0;
            c.g = (g0 * 16 + g1) / 255.0;
            c.b = (b0 * 16 + b1) / 255.0;
            c.ok = true;
            return c;
        }
        return c;
    }

    static const std::map<std::string, Rgb> kNames = {
        {"black", {0.0, 0.0, 0.0, true}},
        {"white", {1.0, 1.0, 1.0, true}},
        {"red", {1.0, 0.0, 0.0, true}},
        {"green", {0.0, 0.5, 0.0, true}},
        {"blue", {0.0, 0.0, 1.0, true}},
        {"gray", {0.5, 0.5, 0.5, true}},
        {"grey", {0.5, 0.5, 0.5, true}},
        {"silver", {0.75, 0.75, 0.75, true}},
        {"navy", {0.0, 0.0, 0.5, true}},
        {"teal", {0.0, 0.5, 0.5, true}},
        {"orange", {1.0, 0.65, 0.0, true}},
    };
    auto it = kNames.find(s);
    if (it != kNames.end()) return it->second;
    return c;
}

void set_source_color(cairo_t* cr, const Rgb& c) {
    cairo_set_source_rgb(cr, c.r, c.g, c.b);
}

// One cairo font face per FreeType face; caches the wrapper, not the FT data.
std::map<const void*, cairo_font_face_t*> g_faces;

cairo_font_face_t* face_for(const Font& font) {
    auto it = g_faces.find(font.face);
    if (it != g_faces.end()) return it->second;
    cairo_font_face_t* ff =
        cairo_ft_font_face_create_for_ft_face(static_cast<FT_Face>(font.face), 0);
    g_faces.emplace(font.face, ff);
    return ff;
}

void draw_text(cairo_t* cr, const TextBox& tb) {
    if (tb.text.empty()) return;
    Font* font = load_font_for(tb.family, tb.font_size, tb.bold);
    if (!font || !font->face) return;

    const Rgb color = parse_color(tb.color);
    if (!color.ok) return;

    const std::vector<Glyph> shaped = shape_text(*font, tb.text);
    if (shaped.empty()) return;

    // TextBox::y is the top of the line box; centre the face inside it.
    const float baseline =
        tb.y + (tb.line_height - (font->ascent - font->descent)) * 0.5f + font->ascent;

    std::vector<cairo_glyph_t> glyphs;
    glyphs.reserve(shaped.size());
    for (const Glyph& g : shaped) {
        cairo_glyph_t cg;
        cg.index = g.glyph_id;
        cg.x = tb.x + g.x;
        cg.y = baseline - g.y;
        glyphs.push_back(cg);
    }

    cairo_set_font_face(cr, face_for(*font));
    cairo_set_font_size(cr, tb.font_size);
    set_source_color(cr, color);
    cairo_show_glyphs(cr, glyphs.data(), static_cast<int>(glyphs.size()));
    cairo_new_path(cr);
}

// Replaced content: blit the decoded bitmap, scaled into the box. cairo's
// ARGB32 wants BGRA byte order on little-endian hosts, so swap once per URL.
void paint_image(cairo_t* cr, const Box* box) {
    const Image* img = load_image(box->image_url);
    if (!img || img->rgba.empty() || box->width <= 0 || box->height <= 0) return;
    static std::map<std::string, std::vector<unsigned char>> converted;
    auto it = converted.find(box->image_url);
    if (it == converted.end()) {
        std::vector<unsigned char> bgra(img->rgba.size(), 0);
        for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
            bgra[i + 0] = img->rgba[i + 2];
            bgra[i + 1] = img->rgba[i + 1];
            bgra[i + 2] = img->rgba[i + 0];
            bgra[i + 3] = img->rgba[i + 3];
        }
        it = converted.emplace(box->image_url, std::move(bgra)).first;
    }
    cairo_surface_t* surf = cairo_image_surface_create_for_data(
        it->second.data(), CAIRO_FORMAT_ARGB32, img->width, img->height, img->width * 4);
    cairo_save(cr);
    cairo_translate(cr, box->x, box->y);
    cairo_scale(cr, box->width / img->width, box->height / img->height);
    cairo_set_source_surface(cr, surf, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surf);
}

void paint_box(cairo_t* cr, const Box* box) {
    if (!box) return;

    if (!box->background.empty()) {
        const Rgb bg = parse_color(box->background);
        if (bg.ok) {
            set_source_color(cr, bg);
            cairo_rectangle(cr, box->x, box->y, box->width, box->height);
            cairo_fill(cr);
        }
    }

    if (!box->border_color.empty() && box->border_width > 0) {
        const Rgb bc = parse_color(box->border_color == "currentColor" ? box->style.color
                                                                      : box->border_color);
        if (bc.ok) {
            set_source_color(cr, bc);
            cairo_set_line_width(cr, box->border_width);
            const double inset = box->border_width / 2.0;
            cairo_rectangle(cr, box->x + inset, box->y + inset,
                            std::max(0.0f, box->width - box->border_width),
                            std::max(0.0f, box->height - box->border_width));
            cairo_stroke(cr);
        }
    }

    if (!box->image_url.empty()) paint_image(cr, box);
    for (const TextBox& tb : box->textboxes) draw_text(cr, tb);
    for (const Box* child : box->children) paint_box(cr, child);
}

}  // namespace

bool paint_to_png(const Layout& layout, const std::string& out_path, int width, int height,
                  const std::string& background) {
    if (width < 1 || height < 1) return false;

    cairo_surface_t* surface =
        cairo_image_surface_create(CAIRO_FORMAT_ARGB32, width, height);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return false;
    }

    cairo_t* cr = cairo_create(surface);
    const Rgb bg = parse_color(background);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    if (bg.ok) {
        set_source_color(cr, bg);
        cairo_paint(cr);
    }

    paint_box(cr, layout.root);

    cairo_surface_flush(surface);
    const cairo_status_t st = cairo_surface_write_to_png(surface, out_path.c_str());
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    if (st != CAIRO_STATUS_SUCCESS) {
        std::fprintf(stderr, "paint: png write failed (%s)\n", cairo_status_to_string(st));
        return false;
    }
    return true;
}

}  // namespace nordwind
