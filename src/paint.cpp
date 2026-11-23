#include "paint.h"

#include "selection.h"

#include <cstring>

#include "css_color.h"

#include "text.h"

#include "image.h"
#include "js.h"          // focused_node(): the caret belongs to the keyboard target
#include "svg_image.h"

#include <cairo.h>
#include <cairo-ft.h>
#include <png.h>

#include <csetjmp>

#include <cctype>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <algorithm>
#include <cstdlib>
#include <map>
#include <string>
#include <functional>
#include <vector>
#include <vector>

namespace nordwind {
namespace {

// Paint-stage accounting (NW_DEBUG_PAINT=1). Every draw call in a paint pass is
// cairo, so "the rasteriser is slow" is only a real diagnosis if these buckets
// say so; a per-category split tells you whether the time is inside cairo or in
// this file's own CSS semantics (stop lists, blur emulation, cover scaling).
struct PaintStats {
    double shadow = 0, bg = 0, border = 0, gradient = 0, bgimage = 0, blur = 0,
           image = 0, svg = 0, text = 0, widget = 0, child = 0;
    long boxes = 0, textruns = 0;
    bool on = false;
    PaintStats() { on = std::getenv("NW_DEBUG_PAINT") != nullptr; }
};
PaintStats g_pstats;

struct StageTimer {
    double* slot;
    std::chrono::steady_clock::time_point t0;
    bool on;
    explicit StageTimer(double* s) : slot(s), on(g_pstats.on) {
        if (on) t0 = std::chrono::steady_clock::now();
    }
    ~StageTimer() {
        if (on)
            *slot += std::chrono::duration<double, std::milli>(
                         std::chrono::steady_clock::now() - t0).count();
    }
};

void print_paint_stats() {
    if (!g_pstats.on) return;
    const double tot = g_pstats.shadow + g_pstats.bg + g_pstats.border +
                       g_pstats.gradient + g_pstats.bgimage + g_pstats.blur +
                       g_pstats.image + g_pstats.svg + g_pstats.text + g_pstats.widget;
    std::fprintf(stderr,
                 "paint stages (%ld boxes, %ld text runs, %.1fms in paint_box):\n"
                 "  backgrounds %.1f  gradients %.1f  bg-images %.1f  shadows %.1f\n"
                 "  borders %.1f  blur(backdrop) %.1f  images %.1f  svg %.1f\n"
                 "  text %.1f  widgets %.1f  | accounted %.1f\n",
                 g_pstats.boxes, g_pstats.textruns, tot, g_pstats.bg, g_pstats.gradient,
                 g_pstats.bgimage, g_pstats.shadow, g_pstats.border, g_pstats.blur,
                 g_pstats.image, g_pstats.svg, g_pstats.text, g_pstats.widget, tot);
}

struct Rgb {
    double r = 0, g = 0, b = 0, a = 1;
    bool ok = false;
};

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

// Every CSS colour syntax goes through the shared parser: hex, rgb()/hsl(),
// lab()/lch(), oklab()/oklch(), color(), color-mix(), light-dark() and the full
// named-colour table. Bootstrap 6's palette is built on oklch() and
// light-dark(), so a hex-only parser would paint the whole site wrong.
Rgb parse_color(const std::string& raw) {
    Rgb c;
    double r = 0, g = 0, b = 0, a = 1;
    const std::string s = lowered(trimmed(raw));
    if (s.empty()) return c;
    if (s == "currentcolor") return c;  // caller substitutes the inherited colour
    if (!css_color(s, r, g, b, a)) return c;
    c.r = r;
    c.g = g;
    c.b = b;
    c.a = a;
    c.ok = true;
    return c;
}

void set_source_color(cairo_t* cr, const Rgb& c) {
    cairo_set_source_rgba(cr, c.r, c.g, c.b, c.a);
}


double num(const std::string& s) {
    if (s.empty()) return 0.0;
    return std::strtod(s.c_str(), nullptr);
}

// A colour string where "currentColor" (and an empty value) means the box's own
// computed `color`, which is what CSS resolves it against.
Rgb resolve_color(const std::string& value, const Box* box) {
    const std::string v = trimmed(value);
    if (v.empty() || lowered(v) == "currentcolor") {
        return box ? parse_color(box->style.color) : Rgb{};
    }
    return parse_color(v);
}

// CSS border-radius: mitered rounded rectangle. Only the first (all-corner)
// value is honoured; that covers the pills, cards and inputs on real sites.
double corner_radius(const Box* box) {
    if (box->style.border_radius.empty() || box->style.border_radius == "0") return 0.0;
    // Only the first radius is honoured ("8px 8px 0 0" keeps its top corners).
    // The value goes through css_px, not strtod: Bootstrap writes `var(--bs-radius-5)`
    // which resolves to `.375rem`, and reading that with strtod gave 0.375px —
    // i.e. every button and field came out with square corners.
    std::string first = box->style.border_radius;
    const size_t sp = first.find_first_of(" \t");
    if (sp != std::string::npos) first = first.substr(0, sp);
    double r;
    if (!first.empty() && first.back() == '%') {
        r = std::atof(first.c_str()) / 100.0 * std::min(box->width, box->height);
    } else {
        r = css_px(first, 0.0f);
    }
    const double limit = std::min(box->width, box->height) / 2.0;
    if (limit <= 0) return 0.0;
    if (r < 0) r = std::min(-r, limit);   // the pill idiom `border-radius: 9999px`
    return std::max(0.0, std::min(r, limit));
}

void rounded_rect(cairo_t* cr, double x, double y, double w, double h, double r) {
    if (r <= 0.5) {
        cairo_rectangle(cr, x, y, w, h);
        return;
    }
    const double deg = M_PI / 180.0;
    cairo_new_sub_path(cr);
    cairo_arc(cr, x + w - r, y + r, r, -90 * deg, 0);
    cairo_arc(cr, x + w - r, y + h - r, r, 0, 90 * deg);
    cairo_arc(cr, x + r, y + h - r, r, 90 * deg, 180 * deg);
    cairo_arc(cr, x + r, y + r, r, 180 * deg, 270 * deg);
    cairo_close_path(cr);
}

// ---- gradients ------------------------------------------------------------

std::vector<std::string> split_top_commas(const std::string& s) {
    std::vector<std::string> out;
    std::string cur;
    int depth = 0;
    for (char c : s) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (c == ',' && depth == 0) {
            out.push_back(trimmed(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!trimmed(cur).empty()) out.push_back(trimmed(cur));
    return out;
}

struct Stop {
    double offset = -1;
    Rgb color;
};

// Splits "color 30%" into a colour and an optional position. Colour functions
// like color-mix() carry their own commas and percentages, so the position is
// only taken when the value ends with a bare `<number>%` or `<number>px` token.
Stop parse_stop(const std::string& text, double basis = 1.0) {
    Stop s;
    std::string color_text = trimmed(text);
    const size_t space = color_text.find_last_of(" \t");
    if (space != std::string::npos) {
        std::string tail = color_text.substr(space + 1);
        double scale = 0.0;
        size_t unit_len = 0;
        if (!tail.empty() && tail.back() == '%') { scale = 0.01; unit_len = 1; }
        else if (tail.size() > 2 && tail.compare(tail.size() - 2, 2, "px") == 0) { scale = 1.0 / basis; unit_len = 2; }
        if (scale > 0.0) {
            tail.resize(tail.size() - unit_len);
            char* end = nullptr;
            const double v = std::strtod(tail.c_str(), &end);
            if (end && end != tail.c_str() && *end == '\0') {
                s.offset = std::min(1.0, std::max(0.0, v * scale));
                color_text = trimmed(color_text.substr(0, space));
            }
        }
    }
    s.color = parse_color(color_text);
    return s;
}

// CSS angles: 0deg points up, 90deg right. Returns the gradient line's
// endpoints across the box.
void gradient_line(const Box* box, double deg, double& x0, double& y0, double& x1, double& y1) {
    const double rad = (deg - 90.0) * M_PI / 180.0;
    const double cx = box->x + box->width / 2.0;
    const double cy = box->y + box->height / 2.0;
    const double half = std::fabs(box->width * std::cos(rad)) + std::fabs(box->height * std::sin(rad));
    const double dx = std::cos(rad) * half / 2.0;
    const double dy = std::sin(rad) * half / 2.0;
    x0 = cx - dx;
    y0 = cy - dy;
    x1 = cx + dx;
    y1 = cy + dy;
}

// `<position>` for radial gradients: `at left top`, `at 20% 30%`, `at center`.
// Returns fractional coordinates relative to the box (0 = left/top).
void parse_position(const std::string& text, double w, double h, double& fx, double& fy) {
    fx = 0.5;
    fy = 0.5;
    std::vector<std::string> toks;
    std::string cur;
    for (char c : text) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) toks.push_back(cur);
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) toks.push_back(cur);

    // Resolve one position token to a fraction of w/h. `ok` is false for
    // keywords that do not belong to the requested axis.
    // Keywords are axis-specific: "left" is not a vertical position, and
    // accepting it as one put `at center left` on the *top* edge, which is why
    // the masthead's pink blob sat at the top of the band instead of the middle.
    auto resolve = [&](const std::string& t, bool horizontal, double& out) -> bool {
        if (horizontal && (t == "left" || t == "right")) { out = t == "left" ? 0.0 : 1.0; return true; }
        if (!horizontal && (t == "top" || t == "bottom")) { out = t == "top" ? 0.0 : 1.0; return true; }
        if (t == "center") { out = 0.5; return true; }
        const double dim = horizontal ? w : h;
        if (dim <= 0) return false;
        if (!t.empty() && t.back() == '%') {
            char* end = nullptr;
            const double v = std::strtod(t.c_str(), &end);
            if (end && *end == '%') { out = v / 100.0; return true; }
            return false;
        }
        // A bare number is a length in px: "at 0 0", "at 20px 30%".
        std::string num = t;
        if (num.size() > 2 && num.compare(num.size() - 2, 2, "px") == 0) num.resize(num.size() - 2);
        char* end = nullptr;
        const double v = std::strtod(num.c_str(), &end);
        if (end && end != num.c_str() && *end == '\0') { out = v / dim; return true; }
        return false;
    };

    if (toks.empty()) return;
    auto y_keyword = [](const std::string& t) { return t == "top" || t == "bottom"; };
    if (toks.size() == 1) {
        double v = 0;
        if (y_keyword(toks[0])) { if (resolve(toks[0], false, v)) fy = v; }
        else if (resolve(toks[0], true, v)) fx = v;
        return;
    }
    // Two values, in either order ("top center", "center left"). The axis is
    // decided by the keyword itself, not by its position.
    std::string a = toks[0], b = toks[1];
    const bool a_y = y_keyword(a), b_y = y_keyword(b);
    const bool a_x = a == "left" || a == "right", b_x = b == "left" || b == "right";
    if ((a_y && !b_y) || (b_x && !a_x)) std::swap(a, b);
    double v = 0;
    if (resolve(a, true, v)) fx = v;
    if (resolve(b, false, v)) fy = v;
}

bool is_color_token(const std::string& t) {
    return parse_color(t).ok;
}

bool paint_gradient(cairo_t* cr, const Box* box, const std::string& raw) {
    if (box->width <= 0 || box->height <= 0) return false;
    const std::string css = lowered(raw);
    const size_t open = css.find('(');
    if (open == std::string::npos) return false;
    const std::string fn = trimmed(css.substr(0, open));
    const size_t close = css.rfind(')');
    const std::string body = css.substr(open + 1, close == std::string::npos ? std::string::npos : close - open - 1);
    std::vector<std::string> parts = split_top_commas(body);
    if (getenv("NW_DEBUG_BG")) fprintf(stderr, "    fn=%s parts=%zu bodylen=%zu lastchar=%c\n", fn.c_str(), parts.size(), body.size(), body.empty()?'?':body.back());
    if (parts.size() < 2) return false;

    const bool repeating = fn.rfind("repeating-", 0) == 0;
    const bool radial = fn.find("radial") != std::string::npos;
    const bool conic = fn.find("conic") != std::string::npos;

    double deg = 180.0;  // default `to bottom`
    size_t first_stop = 0;
    const std::string head = lowered(trimmed(parts[0]));
    double fx = 0.5, fy = 0.5;      // radial centre
    double rx = -1, ry = -1;        // radial radii in px (-1 = farthest-corner)
    if (head.rfind("to ", 0) == 0) {
        const std::string dir = head.substr(3);
        if (dir.find("right") != std::string::npos) deg = 90.0;
        else if (dir.find("left") != std::string::npos) deg = 270.0;
        else if (dir.find("top") != std::string::npos) deg = dir.find("left") != std::string::npos ? 225.0 : (dir.find("right") != std::string::npos ? 315.0 : 0.0);
        else deg = dir.find("left") != std::string::npos ? 135.0 : (dir.find("right") != std::string::npos ? 45.0 : 180.0);
        first_stop = 1;
    } else if (!head.empty() && head.find("deg") != std::string::npos) {
        char* end = nullptr;
        deg = std::strtod(head.c_str(), &end);
        first_stop = 1;
    } else if (!head.empty() && head.find("turn") != std::string::npos) {
        deg = std::strtod(head.c_str(), nullptr) * 360.0;
        first_stop = 1;
    } else if (!head.empty() && head.find("grad") != std::string::npos) {
        deg = std::strtod(head.c_str(), nullptr) * 0.9;
        first_stop = 1;
    } else if (!head.empty() && head.find("rad") != std::string::npos) {
        deg = std::strtod(head.c_str(), nullptr) * 180.0 / M_PI;
        first_stop = 1;
    } else if (radial && !is_color_token(head)) {
        // `ellipse at top left`, `circle closest-side at 20% 30%`, `at 10% 40%`
        first_stop = 1;
        const size_t at = head.find(" at ");
        const std::string shape = at == std::string::npos ? head : trimmed(head.substr(0, at));
        if (at != std::string::npos) parse_position(trimmed(head.substr(at + 4)), box->width, box->height, fx, fy);
        const bool circle = shape.find("circle") != std::string::npos;
        if (shape.find("closest-side") != std::string::npos) {
            rx = std::min(fx, 1.0 - fx) * box->width;
            ry = std::min(fy, 1.0 - fy) * box->height;
        } else if (shape.find("farthest-side") != std::string::npos) {
            rx = std::max(fx, 1.0 - fx) * box->width;
            ry = std::max(fy, 1.0 - fy) * box->height;
        }
        if (circle) {
            const double r = std::max(rx > 0 ? rx : std::max(fx, 1.0 - fx) * box->width,
                                      ry > 0 ? ry : std::max(fy, 1.0 - fy) * box->height);
            rx = ry = r;
        }
    } else if (!head.empty() && is_color_token(head) == false && head.back() == ')') {
        first_stop = 1;
    }
    if (conic) return false;  // not implemented; the layer is skipped, not fatal

    std::vector<Stop> stops;
    for (size_t i = first_stop; i < parts.size(); ++i) {
        Stop s = parse_stop(parts[i]);
        if (getenv("NW_DEBUG_BG"))
            fprintf(stderr, "  stop[%zu] ok=%d off=%.2f rgba=%.3f,%.3f,%.3f,%.3f '%s'\n", i, s.color.ok, s.offset,
                s.color.r, s.color.g, s.color.b, s.color.a, parts[i].substr(0, 60).c_str());
        if (s.color.ok) stops.push_back(s);
    }
    if (stops.empty()) { if (getenv("NW_DEBUG_BG")) fprintf(stderr, "  -> no stops\n"); return false; }

    // Fill in missing offsets: first 0, last 1, the rest evenly spaced.
    if (stops.front().offset < 0) stops.front().offset = 0.0;
    if (stops.back().offset < 0) stops.back().offset = 1.0;
    for (size_t i = 0; i < stops.size(); ++i) {
        if (stops[i].offset >= 0) continue;
        size_t next = i + 1;
        while (next < stops.size() && stops[next].offset < 0) ++next;
        const double lo = stops[i - 1].offset;
        const double hi = next < stops.size() ? stops[next].offset : 1.0;
        const double step = (hi - lo) / static_cast<double>(next - i + 1);
        for (size_t k = i; k < next; ++k) stops[k].offset = lo + step * static_cast<double>(k - i + 1);
    }

    cairo_pattern_t* pattern = nullptr;
    if (radial) {
        const double cx = box->x + fx * box->width;
        const double cy = box->y + fy * box->height;
        // CSS default is `farthest-corner`; an ellipse spanning the box is the
        // closest cheap approximation and matches how gradients are authored.
        // `farthest-corner` (the default): the ellipse has to reach the far
        // corner, so each radius is the far-side distance times sqrt(2) — using
        // the plain side distance stopped every blob at 50% of the half-box and
        // left the middle of the band washed out.
        if (rx <= 0) rx = std::max(fx, 1.0 - fx) * box->width * M_SQRT2;
        if (ry <= 0) ry = std::max(fy, 1.0 - fy) * box->height * M_SQRT2;
        rx = std::max(1.0, rx);
        ry = std::max(1.0, ry);
        if (getenv("NW_DEBUG_BG"))
            fprintf(stderr, "  radial fx=%.3f fy=%.3f rx=%.1f ry=%.1f c=%.1f,%.1f\n", fx, fy, rx, ry, cx, cy);
        pattern = cairo_pattern_create_radial(0, 0, 0, 0, 0, 1);
        cairo_matrix_t m;
        cairo_matrix_init(&m, 1.0 / rx, 0, 0, 1.0 / ry, -cx / rx, -cy / ry);
        cairo_pattern_set_matrix(pattern, &m);
    } else {
        double x0, y0, x1, y1;
        gradient_line(box, deg, x0, y0, x1, y1);
        pattern = cairo_pattern_create_linear(x0, y0, x1, y1);
    }
    if (repeating) cairo_pattern_set_extend(pattern, CAIRO_EXTEND_REPEAT);
    // CSS interpolates gradients in *premultiplied* space: fading to
    // `transparent` keeps the hue and only drops alpha. Cairo interpolates the
    // channels independently, so a stop fading to (0,0,0,0) drifts toward black
    // — every translucent overlay (the hero's radial glows) came out muddy and
    // darker than Chromium. Bake the premultiplied result into the stop list.
    std::vector<Stop> painted;
    painted.reserve(stops.size() * 8);
    for (size_t i = 0; i < stops.size(); ++i) {
        painted.push_back(stops[i]);
        if (i + 1 >= stops.size()) break;
        const Stop& a = stops[i];
        const Stop& b = stops[i + 1];
        if (!a.color.ok || !b.color.ok) continue;
        if (std::fabs(a.color.a - b.color.a) < 0.004) continue;
        const int kSteps = 12;
        for (int k = 1; k < kSteps; ++k) {
            const double t = static_cast<double>(k) / kSteps;
            Stop m;
            m.offset = a.offset + (b.offset - a.offset) * t;
            m.color.ok = true;
            m.color.a = a.color.a + (b.color.a - a.color.a) * t;
            const double pr = a.color.r * a.color.a * (1 - t) + b.color.r * b.color.a * t;
            const double pg = a.color.g * a.color.a * (1 - t) + b.color.g * b.color.a * t;
            const double pb = a.color.b * a.color.a * (1 - t) + b.color.b * b.color.a * t;
            if (m.color.a > 1e-4) {
                m.color.r = pr / m.color.a;
                m.color.g = pg / m.color.a;
                m.color.b = pb / m.color.a;
            } else {
                m.color.r = a.color.r;
                m.color.g = a.color.g;
                m.color.b = a.color.b;
            }
            painted.push_back(m);
        }
    }
    for (const Stop& s : painted) {
        cairo_pattern_add_color_stop_rgba(pattern, s.offset, s.color.r, s.color.g, s.color.b, s.color.a);
    }
    if (getenv("NW_DEBUG_BG"))
        fprintf(stderr, "  paint %s box=%.0f,%.0f %.0fx%.0f stops=%zu radial=%d deg=%.0f\n",
                fn.c_str(), box->x, box->y, box->width, box->height, stops.size(), (int)radial, deg);
    cairo_save(cr);
    rounded_rect(cr, box->x, box->y, box->width, box->height, corner_radius(box));
    cairo_clip(cr);
    cairo_set_source(cr, pattern);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_pattern_destroy(pattern);
    return true;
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
    Font* font = load_font_for_text(tb.family, tb.font_size, tb.bold, tb.text);
    if (!font || !font->face) return;

    const Rgb color = parse_color(tb.color);
    if (!color.ok) return;

    // Shaped at layout time; only a TextBox built at paint time (a form field's
    // value) has none and shapes here.
    const std::vector<Glyph> shaped = tb.glyphs.empty() ? shape_text(*font, tb.text) : tb.glyphs;
    if (shaped.empty()) return;

    // TextBox::y is the top of the line box; centre the face inside it.
    const float baseline =
        tb.y + (tb.line_height - (font->ascent - font->descent)) * 0.5f + font->ascent;

    std::vector<cairo_glyph_t> glyphs;
    glyphs.reserve(shaped.size());
    for (const Glyph& g : shaped) {
        // Glyph 0 is .notdef. Painting it draws a tofu box for every icon-font
        // codepoint we have no face for (Wikipedia's TOC icons are PUA glyphs).
        // Skipping leaves a gap, which is what a browser does when a font is
        // missing rather than printing boxes across the UI.
        if (g.glyph_id == 0) continue;
        cairo_glyph_t cg;
        cg.index = g.glyph_id;
        cg.x = tb.x + g.x;
        cg.y = baseline - g.y;
        glyphs.push_back(cg);
    }

    if (std::getenv("NW_DEBUG_DRAW") && tb.text.rfind("Read", 0) == 0)
        std::fprintf(stderr, "DRAWDT '%s' font=%p face=%p shaped=%zu glyphs=%zu col_ok=%d fs=%.1f\n",
                     tb.text.c_str(), (void*)font, (void*)font->face, shaped.size(), glyphs.size(),
                     (int)color.ok, tb.font_size);
    cairo_set_font_face(cr, face_for(*font));
    cairo_set_font_size(cr, tb.font_size);
    set_source_color(cr, color);
    cairo_show_glyphs(cr, glyphs.data(), static_cast<int>(glyphs.size()));
    cairo_new_path(cr);
}

// Replaced content: blit the decoded bitmap, scaled into the box. cairo's
// ARGB32 wants BGRA byte order on little-endian hosts, so swap once per URL.
// Cairo surface for a decoded bitmap, swapped to BGRA once per URL. Returns
// nullptr when the fetch or decode failed; `*out` is still set to the Image.
static cairo_surface_t* image_surface(const std::string& url, const Image** out) {
    static std::map<std::string, std::vector<unsigned char>> converted;
    const Image* img = load_image(url);
    if (out) *out = img;
    if (!img || img->rgba.empty()) return nullptr;
    auto it = converted.find(url);
    if (it == converted.end()) {
        std::vector<unsigned char> bgra(img->rgba.size(), 0);
        for (size_t i = 0; i + 3 < bgra.size(); i += 4) {
            bgra[i + 0] = img->rgba[i + 2];
            bgra[i + 1] = img->rgba[i + 1];
            bgra[i + 2] = img->rgba[i + 0];
            bgra[i + 3] = img->rgba[i + 3];
        }
        it = converted.emplace(url, std::move(bgra)).first;
    }
    return cairo_image_surface_create_for_data(it->second.data(), CAIRO_FORMAT_ARGB32,
                                              img->width, img->height, img->width * 4);
}

// True for a URL that names SVG even though it does not end in `.svg`: inline
// data URLs (`data:image/svg+xml;utf8,<svg…>`, `;base64,…`) and icon endpoints
// like `load.php?…&format=original`. Vector's header icons ship the second kind
// and Codex's search glyph the first; testing only the suffix sent both to
// stb_image, which cannot decode SVG, so they painted nothing at all.
bool is_svg_url(const std::string& raw) {
    std::string u = lowered(raw);
    const size_t q = u.find_first_of("?#");
    if (q != std::string::npos) u.resize(q);
    if (u.size() > 4 && u.compare(u.size() - 4, 4, ".svg") == 0) return true;
    return u.rfind("data:image/svg+xml", 0) == 0;
}

void paint_image(cairo_t* cr, const Box* box) {
    {
        if (is_svg_url(box->image_url)) {
            std::string bytes;
            if (load_asset_bytes(box->image_url, bytes) && paint_svg_image(cr, box, bytes)) return;
        }
    }
    const Image* img = nullptr;
    cairo_surface_t* surf = image_surface(box->image_url, &img);
    if (!surf || box->width <= 0 || box->height <= 0) {
        if (surf) cairo_surface_destroy(surf);
        return;
    }
    // object-fit decides the drawn size inside the box, object-position where
    // the leftover space goes. `fill` (the default) stretches, which is what the
    // plain blit has always done.
    const std::string fit = lowered(box->style.object_fit);
    const double iw = img->width, ih = img->height;
    double dw = box->width, dh = box->height;
    if (fit == "contain" || fit == "cover") {
        const double s = fit == "contain" ? std::min(box->width / iw, box->height / ih)
                                          : std::max(box->width / iw, box->height / ih);
        dw = iw * s;
        dh = ih * s;
    } else if (fit == "none") {
        dw = iw;
        dh = ih;
    } else if (fit == "scale-down") {
        const double s = std::min(1.0, std::min(box->width / iw, box->height / ih));
        dw = iw * s;
        dh = ih * s;
    }
    double fx = 0.5, fy = 0.5;
    {
        // object-position: "50% 50%", "left top", "10px 20px".
        std::vector<std::string> toks;
        std::string cur;
        for (char c : box->style.object_position) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) toks.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) toks.push_back(cur);
        auto axis = [](const std::string& s, double box_size, double draw_size) {
            const std::string v = lowered(s);
            if (v == "center") return 0.5;
            if (v == "left" || v == "top") return 0.0;
            if (v == "right" || v == "bottom") return 1.0;
            if (!v.empty() && v.back() == '%') return std::atof(v.c_str()) / 100.0;
            // A length positions the edge; convert to the fractional offset.
            if (draw_size - box_size == 0) return 0.0;
            return css_px(v, 0) / (draw_size - box_size);
        };
        if (!toks.empty()) fx = axis(toks[0], box->width, dw);
        if (toks.size() > 1) fy = axis(toks[1], box->height, dh);
    }
    const double ox = (box->width - dw) * fx;
    const double oy = (box->height - dh) * fy;
    cairo_save(cr);
    // Every fit crops to the box: `cover`/`none` draw larger than the box.
    cairo_rectangle(cr, box->x, box->y, box->width, box->height);
    cairo_clip(cr);
    cairo_translate(cr, box->x + ox, box->y + oy);
    cairo_scale(cr, dw / iw, dh / ih);
    cairo_set_source_surface(cr, surf, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surf);
}

// Box blur of an already-painted rectangle, used to approximate
// Modal dialogs paint in the top layer: their ::backdrop dims the whole page, so
// they must be painted after everything else, not in document order where the
// sections below would paint over the dim.
const std::vector<const Box*>* g_top_layer_skip = nullptr;
// The band currently on screen, in page coordinates. The target surface is
// viewport-sized, so a box that cannot land on it needs no work at all: no path
// parsing, no pattern creation, no glyph array. On a page 87000px tall that is
// the difference between painting the document and painting the window.
float g_band_top = 0, g_band_bottom = 1e9f;
bool g_band_valid = false;

// Subtree paint extent, cached per pass: a box's own rect says nothing about
// where its descendants paint (body is 900 px tall, its article is 5,504 px).
static std::unordered_map<const Box*, std::pair<float, float>> g_extent_cache;
static void subtree_extent(const Box* b, float& top, float& bottom) {
    const auto it = g_extent_cache.find(b);
    if (it != g_extent_cache.end()) {
        top = it->second.first;
        bottom = it->second.second;
        return;
    }
    float t = b->y, bo = b->y + b->height;
    for (const Box* c : b->children) {
        float ct = 0, cb = 0;
        subtree_extent(c, ct, cb);
        t = std::min(t, ct);
        bo = std::max(bo, cb);
    }
    g_extent_cache[b] = {t, bo};
    top = t;
    bottom = bo;
}

// `backdrop-filter: blur()` (Carbon's ad card blurs the photo behind its text).
// Works in place on the ARGB32 image surface; premultiplied samples average
// correctly, so a straight channel mean is the right filter here.
static void blur_rect(cairo_surface_t* surf, int bx, int by, int bw, int bh, int radius) {
    if (!surf || radius <= 0 || cairo_surface_get_type(surf) != CAIRO_SURFACE_TYPE_IMAGE) return;
    const int sw = cairo_image_surface_get_width(surf), sh = cairo_image_surface_get_height(surf);
    const int stride = cairo_image_surface_get_stride(surf);
    bx = std::max(0, bx); by = std::max(0, by);
    bw = std::min(bw, sw - bx); bh = std::min(bh, sh - by);
    if (bw <= 0 || bh <= 0) return;
    cairo_surface_flush(surf);
    unsigned char* data = cairo_image_surface_get_data(surf);
    std::vector<unsigned char> tmp(static_cast<size_t>(bw) * bh * 4);
    const int r = std::max(1, radius);
    for (int pass = 0; pass < 2; ++pass) {
        for (int y = 0; y < bh; ++y) {
            for (int x = 0; x < bw; ++x) {
                int sum[4] = {0, 0, 0, 0}, n = 0;
                for (int k = -r; k <= r; ++k) {
                    const int sx = pass == 0 ? std::clamp(x + k, 0, bw - 1) : x;
                    const int sy = pass == 0 ? y : std::clamp(y + k, 0, bh - 1);
                    const unsigned char* s = data + static_cast<size_t>(by + sy) * stride + (bx + sx) * 4;
                    for (int c = 0; c < 4; ++c) sum[c] += s[c];
                    ++n;
                }
                unsigned char* d = tmp.data() + (static_cast<size_t>(y) * bw + x) * 4;
                for (int c = 0; c < 4; ++c) d[c] = static_cast<unsigned char>(sum[c] / n);
            }
        }
        for (int y = 0; y < bh; ++y)
            std::memcpy(data + static_cast<size_t>(by + y) * stride + bx * 4, tmp.data() + static_cast<size_t>(y) * bw * 4, static_cast<size_t>(bw) * 4);
    }
    cairo_surface_mark_dirty(surf);
}

// Maps a box (user-space) rect into surface pixels through the live CTM. Without
// this, a blurred box painted under a scroll translate blurred the pixels at its
// unscrolled position — the frosted navbar blurred a band 200px below itself.
static void blur_box(cairo_t* cr, float x, float y, float w, float h, float radius) {
    if (radius <= 0) return;
    double dx = x, dy = y, dw = w, dh = h;
    cairo_user_to_device(cr, &dx, &dy);
    cairo_user_to_device_distance(cr, &dw, &dh);
    blur_rect(cairo_get_target(cr), static_cast<int>(dx), static_cast<int>(dy),
              static_cast<int>(dw), static_cast<int>(dh), static_cast<int>(radius));
}


// background-image: url(...) — painted `cover`, clipped to the box. Carbon's
// wider ad formats put the photo behind the text this way; only gradient()
// layers used to be painted, so such a card came out as its flat
// background-color (a translucent grey) with the picture missing.
void paint_background_image(cairo_t* cr, const Box* box, const std::string& layer) {
    const size_t open = layer.find("url(");
    if (open == std::string::npos || box->width <= 0 || box->height <= 0) return;
    size_t close = layer.find(')', open + 4);
    if (close == std::string::npos) close = layer.size();
    std::string url = layer.substr(open + 4, close - (open + 4));
    while (!url.empty() && (url.front() == ' ' || url.front() == '"' || url.front() == '\'')) url.erase(url.begin());
    while (!url.empty() && (url.back() == ' ' || url.back() == '"' || url.back() == '\'')) url.pop_back();
    {
        if (is_svg_url(url)) {
            if (paint_svg_url(cr, url, box->x, box->y, box->width, box->height, "")) return;
        }
    }
    const Image* img = nullptr;
    cairo_surface_t* surf = image_surface(url, &img);
    if (!surf) return;
    const double bw = box->width, bh = box->height;
    const double s = std::max(bw / img->width, bh / img->height);  // cover
    const double dw = img->width * s, dh = img->height * s;
    cairo_save(cr);
    cairo_rectangle(cr, box->x, box->y, bw, bh);
    cairo_clip(cr);
    cairo_translate(cr, box->x + (bw - dw) / 2.0, box->y + (bh - dh) / 2.0);
    cairo_scale(cr, s, s);
    cairo_set_source_surface(cr, surf, 0, 0);
    cairo_paint(cr);
    cairo_restore(cr);
    cairo_surface_destroy(surf);
    if (box->backdrop_blur > 0)
        blur_box(cr, static_cast<float>(box->x), static_cast<float>(box->y),
                 static_cast<float>(bw), static_cast<float>(bh), box->backdrop_blur);
}

// --- inline <svg> -------------------------------------------------------
// Path data is replayed into cairo's path, scaled from the element's viewBox
// into the box, so the Bootstrap logo and the navbar/chevron icons render as
// vectors instead of vanishing (they used to paint nothing at all).
struct PathParser {
    const char* s;
    const char* end;
    double cur[2] = {0, 0};
    double start[2] = {0, 0};
    double last_ctrl[2] = {0, 0};
    char last_cmd = 0;
};

static bool num_at(PathParser& p, double* out) {
    while (p.s < p.end && (std::isspace((unsigned char)*p.s) || *p.s == ',')) ++p.s;
    if (p.s >= p.end) return false;
    char* e = nullptr;
    const double v = std::strtod(p.s, &e);
    if (e == p.s) return false;
    p.s = e;
    *out = v;
    return true;
}

// SVG elliptical arc (the `A`/`a` command) -> cairo curves. Icons draw their
// circles as arcs (Bootstrap's magnifier is two 6.5/5.5-radius arcs), so
// approximating an arc with a straight line to its endpoint left the circle
// missing and only the little handle visible.
static void svg_arc_to(cairo_t* cr, const double from[2], double x2, double y2,
                       double rx, double ry, double phi_deg, bool large_arc, bool sweep,
                       double cur[2]) {
    const double PI = M_PI;
    rx = std::fabs(rx);
    ry = std::fabs(ry);
    if (rx < 1e-9 || ry < 1e-9) {
        cairo_line_to(cr, x2, y2);
        cur[0] = x2; cur[1] = y2;
        return;
    }
    const double phi = phi_deg * PI / 180.0;
    const double cphi = std::cos(phi), sphi = std::sin(phi);
    const double dx2 = (from[0] - x2) / 2.0, dy2 = (from[1] - y2) / 2.0;
    const double x1p =  cphi * dx2 + sphi * dy2;
    const double y1p = -sphi * dx2 + cphi * dy2;
    const double lam = (x1p * x1p) / (rx * rx) + (y1p * y1p) / (ry * ry);
    if (lam > 1.0) {
        const double k = std::sqrt(lam);
        rx *= k;
        ry *= k;
    }
    const double rx2 = rx * rx, ry2 = ry * ry;
    const double num = rx2 * ry2 - rx2 * y1p * y1p - ry2 * x1p * x1p;
    const double den = rx2 * y1p * y1p + ry2 * x1p * x1p;
    double coef = (den > 1e-12) ? std::sqrt(std::max(0.0, num / den)) : 0.0;
    if (large_arc == sweep) coef = -coef;
    const double cxp =  coef * rx * y1p / ry;
    const double cyp = -coef * ry * x1p / rx;
    const double cx = cphi * cxp - sphi * cyp + (from[0] + x2) / 2.0;
    const double cy = sphi * cxp + cphi * cyp + (from[1] + y2) / 2.0;
    auto ang = [](double ux, double uy, double vx, double vy) {
        const double d = (ux * vx + uy * vy) /
                         std::max(1e-12, std::sqrt((ux * ux + uy * uy) * (vx * vx + vy * vy)));
        const double a = std::acos(std::max(-1.0, std::min(1.0, d)));
        return (ux * vy - uy * vx < 0) ? -a : a;
    };
    const double ux = (x1p - cxp) / rx, uy = (y1p - cyp) / ry;
    const double vx = (-x1p - cxp) / rx, vy = (-y1p - cyp) / ry;
    const double theta1 = ang(1, 0, ux, uy);
    double dtheta = ang(ux, uy, vx, vy);
    if (!sweep && dtheta > 0) dtheta -= 2 * PI;
    if (sweep && dtheta < 0) dtheta += 2 * PI;
    const int segs = std::max(1, static_cast<int>(std::ceil(std::fabs(dtheta) / (PI / 2))));
    const double step = dtheta / segs;
    double t = theta1;
    for (int i = 0; i < segs; ++i) {
        const double t2 = t + step;
        const double alpha = 4.0 / 3.0 * std::tan(step / 4.0);
        const double c0 = std::cos(t), s0 = std::sin(t), c1 = std::cos(t2), s1 = std::sin(t2);
        const double p0x = cx + cphi * rx * c0 - sphi * ry * s0;
        const double p0y = cy + sphi * rx * c0 + cphi * ry * s0;
        const double p1x = cx + cphi * rx * c1 - sphi * ry * s1;
        const double p1y = cy + sphi * rx * c1 + cphi * ry * s1;
        const double d0x = cphi * (-rx * s0) - sphi * (ry * c0);
        const double d0y = sphi * (-rx * s0) + cphi * (ry * c0);
        const double d1x = cphi * (-rx * s1) - sphi * (ry * c1);
        const double d1y = sphi * (-rx * s1) + cphi * (ry * c1);
        cairo_curve_to(cr, p0x + alpha * d0x, p0y + alpha * d0y,
                       p1x - alpha * d1x, p1y - alpha * d1y, p1x, p1y);
        t = t2;
    }
    cur[0] = x2;
    cur[1] = y2;
}

static void svg_path_to_cairo(cairo_t* cr, const std::string& d) {
    PathParser p{d.c_str(), d.c_str() + d.size()};
    cairo_new_path(cr);
    bool open = false;
    while (p.s < p.end) {
        while (p.s < p.end && (std::isspace((unsigned char)*p.s) || *p.s == ',')) ++p.s;
        if (p.s >= p.end) break;
        char cmd = *p.s;
        if (std::isalpha((unsigned char)cmd)) {
            ++p.s;
            if (cmd == 'Z' || cmd == 'z') {
                if (open) cairo_close_path(cr);
                // A closed subpath ends the figure: a following `M` must start a
                // new one, not continue the old one with a line.
                open = false;
                p.cur[0] = p.start[0];
                p.cur[1] = p.start[1];
                p.last_cmd = cmd;
                continue;
            }
        } else {
            cmd = p.last_cmd;
            if (cmd == 'M') cmd = 'L';
            else if (cmd == 'm') cmd = 'l';
        }
        const bool rel = std::islower((unsigned char)cmd) != 0;
        const char up = (char)std::toupper((unsigned char)cmd);
        double a[8];
        auto take = [&](int n) {
            for (int i = 0; i < n; ++i)
                if (!num_at(p, &a[i])) return false;
            return true;
        };
        auto abs_x = [&](double v) { return rel ? p.cur[0] + v : v; };
        auto abs_y = [&](double v) { return rel ? p.cur[1] + v : v; };
        if (up == 'M' || up == 'L') {
            if (!take(2)) break;
            const double x = abs_x(a[0]), y = abs_y(a[1]);
            if (up == 'M' && !open) {
                cairo_move_to(cr, x, y);
                open = true;
                p.start[0] = x;
                p.start[1] = y;
            } else {
                // Implicit repetition of `M` is a line, and `M` after a closed
                // subpath is a new figure handled above.
                cairo_line_to(cr, x, y);
            }
            if (up == 'M') { p.start[0] = x; p.start[1] = y; }
            p.cur[0] = x; p.cur[1] = y;
        } else if (up == 'T') {
            // Smooth quadratic: the control point is the reflection of the
            // previous quadratic's control point about the current point.
            // This branch used to take no arguments at all, so the pointer never
            // advanced past the first pair and the parser spun forever on
            // Google's icon paths (`...T80-280...`).
            if (!take(2)) break;
            const double x = abs_x(a[0]), y = abs_y(a[1]);
            const char lc = p.last_cmd;
            const bool prev_q = lc == 'Q' || lc == 'q' || lc == 'T' || lc == 't';
            const double cx = prev_q ? 2 * p.cur[0] - p.last_ctrl[0] : p.cur[0];
            const double cy = prev_q ? 2 * p.cur[1] - p.last_ctrl[1] : p.cur[1];
            const double c1x = p.cur[0] + 2.0 / 3.0 * (cx - p.cur[0]);
            const double c1y = p.cur[1] + 2.0 / 3.0 * (cy - p.cur[1]);
            const double c2x = x + 2.0 / 3.0 * (cx - x);
            const double c2y = y + 2.0 / 3.0 * (cy - y);
            cairo_curve_to(cr, c1x, c1y, c2x, c2y, x, y);
            p.last_ctrl[0] = cx;
            p.last_ctrl[1] = cy;
            p.cur[0] = x;
            p.cur[1] = y;
        } else if (up == 'H') {
            if (!take(1)) break;
            const double x = abs_x(a[0]);
            cairo_line_to(cr, x, p.cur[1]);
            p.cur[0] = x;
        } else if (up == 'V') {
            if (!take(1)) break;
            const double y = abs_y(a[0]);
            cairo_line_to(cr, p.cur[0], y);
            p.cur[1] = y;
        } else if (up == 'C') {
            if (!take(6)) break;
            const double x1 = abs_x(a[0]), y1 = abs_y(a[1]);
            const double x2 = abs_x(a[2]), y2 = abs_y(a[3]);
            const double x = abs_x(a[4]), y = abs_y(a[5]);
            cairo_curve_to(cr, x1, y1, x2, y2, x, y);
            p.last_ctrl[0] = x2; p.last_ctrl[1] = y2;
            p.cur[0] = x; p.cur[1] = y;
        } else if (up == 'S') {
            if (!take(4)) break;
            const double x2 = abs_x(a[0]), y2 = abs_y(a[1]);
            const double x = abs_x(a[2]), y = abs_y(a[3]);
            const bool prev_c = p.last_cmd == 'C' || p.last_cmd == 'c' || p.last_cmd == 'S' || p.last_cmd == 's';
            const double x1 = prev_c ? 2 * p.cur[0] - p.last_ctrl[0] : p.cur[0];
            const double y1 = prev_c ? 2 * p.cur[1] - p.last_ctrl[1] : p.cur[1];
            cairo_curve_to(cr, x1, y1, x2, y2, x, y);
            p.last_ctrl[0] = x2; p.last_ctrl[1] = y2;
            p.cur[0] = x; p.cur[1] = y;
        } else if (up == 'Q') {
            if (!take(4)) break;
            const double x1 = abs_x(a[0]), y1 = abs_y(a[1]);
            const double x = abs_x(a[2]), y = abs_y(a[3]);
            // Quadratic -> cubic, so cairo never has to special-case it.
            const double cx1 = p.cur[0] + 2.0 / 3.0 * (x1 - p.cur[0]);
            const double cy1 = p.cur[1] + 2.0 / 3.0 * (y1 - p.cur[1]);
            const double cx2 = x + 2.0 / 3.0 * (x1 - x);
            const double cy2 = y + 2.0 / 3.0 * (y1 - y);
            cairo_curve_to(cr, cx1, cy1, cx2, cy2, x, y);
            p.last_ctrl[0] = x1; p.last_ctrl[1] = y1;
            p.cur[0] = x; p.cur[1] = y;
        } else if (up == 'A') {
            if (!take(7)) break;
            const double x = abs_x(a[5]), y = abs_y(a[6]);
            svg_arc_to(cr, p.cur, x, y, a[0], a[1], a[2], a[3] != 0.0, a[4] != 0.0, p.cur);
        } else {
            break;   // unknown command: stop rather than loop forever
        }
        p.last_cmd = cmd;
    }
}

static bool svg_viewbox(const Node* n, float* box_xywh) {
    std::string vb = n->get_attr("viewBox");
    if (vb.empty()) vb = n->get_attr("viewbox");
    if (vb.empty()) return false;
    float v[4] = {0, 0, 0, 0};
    if (std::sscanf(vb.c_str(), "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &v[0], &v[1], &v[2], &v[3]) != 4) return false;
    if (v[2] <= 0 || v[3] <= 0) return false;
    for (int i = 0; i < 4; ++i) box_xywh[i] = v[i];
    return true;
}

// Draws the <path> elements under `parent` with the CTM already set up by the
// caller, mapping (ox,oy)+scale(sx,sy) of the local user space onto the page.
static void paint_svg_subtree(cairo_t* cr, const Node* parent, const Box* box,
                              double ox, double oy, double sx, double sy, double vx, double vy,
                              int depth);

static void paint_svg_path(cairo_t* cr, const Node* path, const Box* box,
                           double ox, double oy, double sx, double sy, double vx, double vy) {
    const std::string d = path->get_attr("d");
    if (d.empty()) return;
    std::string fill = path->get_attr("fill");
    if (fill.empty() || fill == "currentColor") fill = box->style.color;
    const Rgb col = resolve_color(fill, box);
    if (!col.ok || col.a <= 0) return;
    cairo_save(cr);
    cairo_translate(cr, ox, oy);
    cairo_scale(cr, sx, sy);
    cairo_translate(cr, -vx, -vy);
    svg_path_to_cairo(cr, d);
    cairo_set_fill_rule(cr, path->get_attr("fill-rule") == "evenodd" ? CAIRO_FILL_RULE_EVEN_ODD
                                                                     : CAIRO_FILL_RULE_WINDING);
    set_source_color(cr, col);
    cairo_fill(cr);
    cairo_restore(cr);
}

static const Node* svg_document_root(const Node* n) {
    while (n->parent) n = n->parent;
    return n;
}

static const Node* svg_find_by_id(const Node* n, const std::string& id) {
    if (n->type == NodeType::Element && n->get_attr("id") == id) return n;
    for (auto& c : n->children) {
        if (const Node* hit = svg_find_by_id(c.get(), id)) return hit;
    }
    return nullptr;
}

static void paint_svg_subtree(cairo_t* cr, const Node* parent, const Box* box,
                              double ox, double oy, double sx, double sy, double vx, double vy,
                              int depth) {
    if (depth > 6) return;
    for (auto& c : parent->children) {
        if (c->type != NodeType::Element) continue;
        if (c->tag == "path") {
            paint_svg_path(cr, c.get(), box, ox, oy, sx, sy, vx, vy);
        } else if (c->tag == "g" || c->tag == "svg" || c->tag == "symbol") {
            paint_svg_subtree(cr, c.get(), box, ox, oy, sx, sy, vx, vy, depth + 1);
        } else if (c->tag == "use") {
            // `<use href="#id">` icons: the symbol lives in a hidden sprite
            // elsewhere in the document, so its <path> children are not in this
            // subtree at all. Resolve the id against the document, then paint
            // the symbol into the *use* viewport using the symbol's own viewBox
            // — reusing the outer svg's scale sizes a 28px rocket into a 16px
            // slot and it overlaps the label instead of sitting inside it.
            std::string href = c->get_attr("href");
            if (href.empty()) href = c->get_attr("xlink:href");
            if (href.size() < 2 || href[0] != '#') continue;
            const Node* target = svg_find_by_id(svg_document_root(parent), href.substr(1));
            if (!target) continue;
            float svb[4] = {0, 0, 0, 0};
            double tx = box->x, ty = box->y, tsx = box->width, tsy = box->height;
            double tvx = 0, tvy = 0;
            if (svg_viewbox(target, svb)) {
                tvx = svb[0];
                tvy = svb[1];
                tsx = box->width / svb[2];
                tsy = box->height / svb[3];
            }
            paint_svg_subtree(cr, target, box, tx, ty, tsx, tsy, tvx, tvy, depth + 1);
        }
    }
}

void paint_svg(cairo_t* cr, const Box* box) {
    if (!box->node || box->width <= 0 || box->height <= 0) return;
    float vb[4] = {0, 0, 0, 0};
    double vx = 0, vy = 0, vw = box->width, vh = box->height;
    if (svg_viewbox(box->node, vb)) {
        vx = vb[0]; vy = vb[1]; vw = vb[2]; vh = vb[3];
    }
    paint_svg_subtree(cr, box->node, box, box->x, box->y, box->width / vw, box->height / vh,
                      vx, vy, 0);
}

// ---- transform -----------------------------------------------------------
// translate()/translateX()/translateY()/scale()/rotate()/matrix(), applied as
// cairo transforms around the element's transform-origin. Skew and 3D are
// ignored (2D approximation), as are percentage translates resolving against
// the border box — which is what CSS says they resolve against.
bool apply_transform(cairo_t* cr, const Box* box) {
    std::string t = lowered(trimmed(box->style.transform));
    if (t.empty() || t == "none") return false;

    // transform-origin: "50% 50%", "0 0", "center top", "left 20px".
    double ox = box->width / 2.0, oy = box->height / 2.0;
    {
        std::vector<std::string> toks;
        std::string cur;
        for (char c : box->style.transform_origin) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) toks.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) toks.push_back(cur);
        auto axis = [](const std::string& s, double size, bool vertical) -> double {
            const std::string v = lowered(s);
            if (v == "center") return size / 2.0;
            if (v == "left" || v == "top") return 0.0;
            if (v == "right" || v == "bottom") return size;
            if (!v.empty() && v.back() == '%') return size * std::atof(v.c_str()) / 100.0;
            return css_px(v, vertical ? size / 2.0 : size / 2.0);
        };
        if (!toks.empty()) ox = axis(toks[0], box->width, false);
        if (toks.size() > 1) oy = axis(toks[1], box->height, true);
        else if (toks.size() == 1 && (lowered(toks[0]) == "top" || lowered(toks[0]) == "bottom"))
            ox = box->width / 2.0;  // single vertical keyword: x stays centred
    }

    cairo_save(cr);
    cairo_translate(cr, box->x + ox, box->y + oy);

    size_t at = 0;
    while ((at = t.find('(', at)) != std::string::npos) {
        size_t fn_start = at;
        while (fn_start > 0 && (std::isalpha(static_cast<unsigned char>(t[fn_start - 1])) ||
                                t[fn_start - 1] == '-'))
            --fn_start;
        const std::string fn = t.substr(fn_start, at - fn_start);
        const size_t close = t.find(')', at);
        if (close == std::string::npos) break;
        const std::string body = t.substr(at + 1, close - at - 1);
        std::vector<std::string> args;
        {
            std::string cur;
            for (char c : body) {
                if (c == ',' || std::isspace(static_cast<unsigned char>(c))) {
                    if (!cur.empty()) args.push_back(cur);
                    cur.clear();
                    continue;
                }
                cur.push_back(c);
            }
            if (!cur.empty()) args.push_back(cur);
        }
        auto len = [&](const std::string& v, double basis) {
            if (!v.empty() && v.back() == '%') return basis * std::atof(v.c_str()) / 100.0;
            return static_cast<double>(css_px(v, 0));
        };
        auto scalar = [](const std::string& v) { return std::atof(v.c_str()); };
        if (fn == "translate" && !args.empty()) {
            cairo_translate(cr, len(args[0], box->width), args.size() > 1 ? len(args[1], box->height) : 0.0);
        } else if (fn == "translatex" && !args.empty()) {
            cairo_translate(cr, len(args[0], box->width), 0);
        } else if (fn == "translatey" && !args.empty()) {
            cairo_translate(cr, 0, len(args[0], box->height));
        } else if (fn == "scale" && !args.empty()) {
            const double sx = scalar(args[0]);
            cairo_scale(cr, sx, args.size() > 1 ? scalar(args[1]) : sx);
        } else if (fn == "scalex" && !args.empty()) {
            cairo_scale(cr, scalar(args[0]), 1);
        } else if (fn == "scaley" && !args.empty()) {
            cairo_scale(cr, 1, scalar(args[0]));
        } else if (fn == "rotate" && !args.empty()) {
            double deg = std::atof(args[0].c_str());
            if (args[0].find("turn") != std::string::npos) deg *= 360.0;
            else if (args[0].find("grad") != std::string::npos) deg *= 0.9;
            else if (args[0].find("rad") != std::string::npos) deg *= 180.0 / M_PI;
            cairo_rotate(cr, deg * M_PI / 180.0);
        } else if (fn == "matrix" && args.size() >= 6) {
            cairo_matrix_t m;
            cairo_matrix_init(&m, scalar(args[0]), scalar(args[1]), scalar(args[2]),
                              scalar(args[3]), scalar(args[4]), scalar(args[5]));
            cairo_transform(cr, &m);
        }
        at = close + 1;
    }
    cairo_translate(cr, -(box->x + ox), -(box->y + oy));
    return true;
}

// One outer box-shadow layer: "x y blur spread colour". Painted as a stack of
// rounded rects with a quadratic alpha ramp, which reads as a soft edge at
// screenshot scale without a full gaussian pass.
void paint_box_shadow(cairo_t* cr, const Box* box, double radius) {
    const std::string raw = lowered(box->style.box_shadow);
    // Split the layer list on top-level commas and paint the last one first.
    std::vector<std::string> layers;
    {
        std::string cur;
        int depth = 0;
        for (char c : raw) {
            if (c == '(') ++depth;
            if (c == ')') --depth;
            if (c == ',' && depth == 0) {
                layers.push_back(trimmed(cur));
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!trimmed(cur).empty()) layers.push_back(trimmed(cur));
    }
    for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
        std::vector<std::string> toks;
        {
            std::string cur;
            int depth = 0;
            for (char c : *it) {
                if (c == '(') ++depth;
                if (c == ')') --depth;
                if (std::isspace(static_cast<unsigned char>(c)) && depth == 0) {
                    if (!cur.empty()) toks.push_back(cur);
                    cur.clear();
                    continue;
                }
                cur.push_back(c);
            }
            if (!cur.empty()) toks.push_back(cur);
        }
        std::vector<double> nums;
        Rgb colour{0, 0, 0, 0.25, true};
        bool have_colour = false;
        bool inset = false;
        for (const std::string& tok : toks) {
            const size_t lp = tok.find('(');
            const std::string head = lp == std::string::npos ? tok : tok.substr(0, lp);
            if (head.rfind("rgb", 0) == 0 || head.rfind("hsl", 0) == 0 ||
                head.rfind("color", 0) == 0 || head.rfind("oklch", 0) == 0 ||
                head.rfind("oklab", 0) == 0 || head.rfind("var", 0) == 0 ||
                parse_color(tok).ok) {
                const Rgb c = parse_color(tok);
                if (c.ok) {
                    colour = c;
                    have_colour = true;
                }
                continue;
            }
            if (tok == "inset") {
                inset = true;
                continue;
            }
            const double v = tok.back() == '%' ? std::atof(tok.c_str()) * 0.0 : css_px(tok, 0);
            if (tok.back() == '%') continue;
            nums.push_back(v);
        }
        if (inset) continue;  // inner shadows: not painted, but skip only this layer
        if (nums.size() < 2) continue;
        // No colour token means `currentColor`; an unparseable one means we
        // cannot paint the layer faithfully. Never fall back to flat black —
        // that is what turned every Bootstrap button into a dark halo.
        if (!have_colour) {
            const Rgb cc = parse_color(box->style.color);
            if (!cc.ok) continue;
            colour = cc;
        }
        const double dx = nums[0], dy = nums[1];
        const double blur = nums.size() > 2 ? nums[2] : 0.0;
        const double spread = nums.size() > 3 ? nums[3] : 0.0;
        const double bx = box->x + dx - spread, by = box->y + dy - spread;
        const double bw = box->width + 2 * spread, bh = box->height + 2 * spread;
        if (bw <= 0 || bh <= 0) continue;
        const double r = std::max(0.0, radius + spread);
        // An outer shadow is only visible *outside* the border box: the element
        // paints over its own footprint. Painting the translated rect whole made
        // `box-shadow: 0 1px #c8ccd1` (Vector's toolbar hairline) a filled grey
        // bar across the tab strip, and did the same to every Bootstrap card.
        cairo_save(cr);
        cairo_rectangle(cr, bx - 4096, by - 4096, bw + 8192, bh + 8192);
        cairo_rectangle(cr, box->x, box->y, box->width, box->height);
        cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
        cairo_clip(cr);
        struct ClipReset {
            cairo_t* cr;
            ~ClipReset() { cairo_restore(cr); }
        } clip_reset{cr};
        if (blur <= 0.5) {
            cairo_save(cr);
            set_source_color(cr, colour);
            rounded_rect(cr, bx, by, bw, bh, r);
            cairo_fill(cr);
            cairo_restore(cr);
            continue;
        }
        const int steps = std::max(3, std::min(14, static_cast<int>(blur / 2)));
        for (int i = 0; i < steps; ++i) {
            const double t = static_cast<double>(i) / (steps - 1);  // 0 = outer
            const double grow = blur * (1.0 - t);              // 0 = inner
            // Alpha must fade to zero at the outer edge: the largest rect is
            // painted first and is completely covered by every later one, so a
            // peak at t=0 leaves a hard-edged dark halo around the box.
            const double a = colour.a * t * t / steps * 2.0;
            if (a <= 0.001) continue;
            cairo_save(cr);
            cairo_set_source_rgba(cr, colour.r, colour.g, colour.b, std::min(1.0, a));
            rounded_rect(cr, bx - grow, by - grow, bw + 2 * grow, bh + 2 * grow,
                         std::max(0.0, r + grow));
            cairo_fill(cr);
            cairo_restore(cr);
        }
    }
}

// ---- clip-path -----------------------------------------------------------
// inset() / circle() / ellipse() / polygon(), in that order of usefulness.
// Percentages resolve against the border box. `path()` and url() are skipped.
bool apply_clip_path(cairo_t* cr, const Box* box) {
    const std::string cp = lowered(trimmed(box->style.clip_path));
    if (cp.empty() || cp == "none") return false;
    const double x = box->x, y = box->y, w = box->width, h = box->height;
    if (w <= 0 || h <= 0) return false;
    auto len = [](const std::string& v, double basis) {
        if (!v.empty() && v.back() == '%') return basis * std::atof(v.c_str()) / 100.0;
        return static_cast<double>(css_px(v, 0));
    };
    cairo_new_path(cr);
    if (cp.rfind("inset(", 0) == 0) {
        const size_t close = cp.rfind(')');
        std::string body = cp.substr(6, close == std::string::npos ? std::string::npos : close - 6);
        const size_t round_at = body.find("round");
        if (round_at != std::string::npos) body = body.substr(0, round_at);
        std::vector<std::string> v;
        {
            std::string cur;
            for (char c : body) {
                if (std::isspace(static_cast<unsigned char>(c))) {
                    if (!cur.empty()) v.push_back(cur);
                    cur.clear();
                    continue;
                }
                cur.push_back(c);
            }
            if (!cur.empty()) v.push_back(cur);
        }
        if (v.empty()) return false;
        const double top = len(v[0], h);
        const double right = len(v.size() > 1 ? v[1] : v[0], w);
        const double bottom = len(v.size() > 2 ? v[2] : v[0], h);
        const double left = len(v.size() > 3 ? v[3] : (v.size() > 1 ? v[1] : v[0]), w);
        cairo_rectangle(cr, x + left, y + top, std::max(0.0, w - left - right),
                        std::max(0.0, h - top - bottom));
    } else if (cp.rfind("circle(", 0) == 0) {
        const size_t close = cp.rfind(')');
        std::string body = cp.substr(7, close == std::string::npos ? std::string::npos : close - 7);
        const size_t at = body.find(" at ");
        double cx = x + w / 2, cy = y + h / 2, r = std::min(w, h) / 2;
        if (at != std::string::npos) {
            double fx = 0.5, fy = 0.5;
            parse_position(trimmed(body.substr(at + 4)), w, h, fx, fy);
            cx = x + fx * w;
            cy = y + fy * h;
            body = body.substr(0, at);
        }
        if (!trimmed(body).empty()) r = len(trimmed(body), std::max(w, h));
        cairo_arc(cr, cx, cy, std::max(0.5, r), 0, 2 * M_PI);
    } else if (cp.rfind("ellipse(", 0) == 0) {
        const size_t close = cp.rfind(')');
        std::string body = cp.substr(8, close == std::string::npos ? std::string::npos : close - 8);
        const size_t at = body.find(" at ");
        double fx = 0.5, fy = 0.5;
        if (at != std::string::npos) {
            parse_position(trimmed(body.substr(at + 4)), w, h, fx, fy);
            body = body.substr(0, at);
        }
        std::vector<std::string> v;
        {
            std::string cur;
            for (char c : body) {
                if (std::isspace(static_cast<unsigned char>(c))) {
                    if (!cur.empty()) v.push_back(cur);
                    cur.clear();
                    continue;
                }
                cur.push_back(c);
            }
            if (!cur.empty()) v.push_back(cur);
        }
        const double rx = v.empty() ? w / 2 : len(v[0], w);
        const double ry = v.size() > 1 ? len(v[1], h) : rx;
        cairo_save(cr);
        cairo_translate(cr, x + fx * w, y + fy * h);
        cairo_scale(cr, std::max(0.5, rx), std::max(0.5, ry));
        cairo_arc(cr, 0, 0, 1, 0, 2 * M_PI);
        cairo_restore(cr);
    } else if (cp.rfind("polygon(", 0) == 0) {
        const size_t close = cp.rfind(')');
        std::string body = cp.substr(8, close == std::string::npos ? std::string::npos : close - 8);
        bool first = true;
        std::string cur;
        auto point = [&](const std::string& pair) {
            size_t sp = pair.find_first_of(" \t");
            if (sp == std::string::npos) return;
            const double px = len(trimmed(pair.substr(0, sp)), w);
            const double py = len(trimmed(pair.substr(sp + 1)), h);
            if (first) {
                cairo_move_to(cr, x + px, y + py);
                first = false;
            } else {
                cairo_line_to(cr, x + px, y + py);
            }
        };
        int depth = 0;
        for (size_t i = 0; i <= body.size(); ++i) {
            const char c = i < body.size() ? body[i] : ',';
            if (c == '(') ++depth;
            if (c == ')') --depth;
            if (c == ',' && depth == 0) {
                if (!trimmed(cur).empty()) point(trimmed(cur));
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        cairo_close_path(cr);
        if (first) return false;
    } else {
        return false;
    }
    cairo_clip(cr);
    return true;
}

static long g_paint_seen = 0;   // boxes visited in this pass (paint order)

void paint_box(cairo_t* cr, const Box* box, bool cull) {
    if (!box) return;
    // NW_PAINT_LIMIT=N stops the walk after N boxes: the cheapest way to bisect
    // "what painted over this content" without a compositor.
    ++g_paint_seen;
    if (const char* lim_s = std::getenv("NW_PAINT_LIMIT")) {
        const long lim = std::atol(lim_s);
        if (lim > 0 && g_paint_seen > lim) return;
    }
    // Walk trace: which boxes the painter actually visits, in paint order. A
    // subtree that is in the box tree and hit-tested but paints nothing shows up
    // here as "never visited" or "visited with no textboxes".
    if (const char* ymax = std::getenv("NW_DEBUG_PAINT_Y")) {
        const double lim = std::atof(ymax);
        if (box->y < lim)
            std::fprintf(stderr, "PB #%ld y=%.0f h=%.0f w=%.0f %s.%s texts=%zu kids=%zu vis=%s",
                         g_paint_seen,
                         box->y, box->height, box->width,
                         box->node ? box->node->tag.c_str() : "anon",
                         box->node ? box->node->get_attr("class").substr(0, 30).c_str() : "-",
                         box->textboxes.size(), box->children.size(),
                         box->style.visibility.c_str());
            for (size_t i = 0; i < box->textboxes.size() && i < 2; ++i)
                std::fprintf(stderr, " [tb x=%.0f y=%.0f adv=%.0f '%s']",
                             box->textboxes[i].x, box->textboxes[i].y, box->textboxes[i].advance,
                             box->textboxes[i].text.substr(0, 18).c_str());
            std::fprintf(stderr, "\n");
    }
    auto why_ret = [box](const char* why) {
        if (std::getenv("NW_DEBUG_PAINT_RET") && !box->textboxes.empty())
            std::fprintf(stderr, "RET %s y=%.0f h=%.0f %s.%s\n", why, box->y, box->height,
                         box->node ? box->node->tag.c_str() : "anon",
                         box->node ? box->node->get_attr("class").substr(0, 24).c_str() : "-");
    };
    // `visibility:hidden` keeps the box in flow but paints nothing.
    if (box->style.visibility == "hidden") { why_ret("visibility"); return; }

    // `opacity` composites the whole element as one group, so overlapping
    // children never double-darken. 1 is the overwhelmingly common case, so it
    // stays on the fast path.
    double opacity = 1.0;
    if (!box->style.opacity.empty()) {
        opacity = std::min(1.0, std::max(0.0, num(box->style.opacity)));
    }
    // opacity:0 paints nothing. Without this the element still built a group
    // (a full-frame surface when no clip was active) and composited it — four
    // hidden checkboxes on the Wikipedia Cairo article cost 1.8s.
    if (opacity <= 0.001) { why_ret("opacity0"); return; }
    const bool grouped = opacity < 0.999;
    cairo_save(cr);
    if (grouped) nw_push_group_rect(cr, box->x, box->y, box->width, box->height);

    // `transform` wraps the element *and* its subtree. Applied around
    // transform-origin in page coordinates; cairo post-multiplies the CTM, so a
    // sequence of translate/scale/rotate ops reproduces CSS's left-to-right
    // function list.
    const bool transformed = apply_transform(cr, box);
    // clip-path clips the element's whole painting, background and shadow
    // included, so it goes on before any of it is drawn.
    apply_clip_path(cr, box);

    // Painted separately, after the page (see paint_surface).
    if (g_top_layer_skip && box->node && box->node->type == NodeType::Element &&
        box->node->tag == "dialog" && box->node->get_attr("data-nw-modal") == "1") {
        for (const Box* t : *g_top_layer_skip)
            if (t == box) return;
    }

    // Off-screen subtree: nothing it paints can land on the surface. A box's own
    // rect is *not* its paint extent — `body` is 900 px tall while the article
    // runs to 5,504 px, and Vector wraps the content in zero-height/zero-width
    // boxes — so the extent is the union of the subtree's boxes. Computing it
    // costs one traversal and only happens for boxes the own-rect test already
    // wants to skip; results are cached for the rest of the pass.
    if (cull && g_band_valid && box->height >= 0 &&
        (box->y > g_band_bottom || box->y + box->height < g_band_top)) {
        float top = box->y, bottom = box->y + box->height;
        subtree_extent(box, top, bottom);
        if (top > g_band_bottom || bottom < g_band_top) {
            why_ret("cull");
            if (std::getenv("NW_DEBUG_CULL")) {
                // Text inside the culled subtree: a cull that drops visible text
                // is a bug, a cull that drops an empty box is not.
                std::function<size_t(const Box*)> count_text = [&](const Box* b) -> size_t {
                    size_t n = b->textboxes.size();
                    for (const Box* c : b->children) n += count_text(c);
                    return n;
                };
                std::fprintf(stderr, "culltext %zu\n", count_text(box));
            }
            if (std::getenv("NW_DEBUG_CULL"))
                std::fprintf(stderr, "cull #%ld y=%.0f h=%.0f extent=[%.0f,%.0f] band=[%.0f,%.0f] tag=%s cls=%s kids=%d ovf=%s\n",
                             g_paint_seen,
                             box->y, box->height, top, bottom, g_band_top, g_band_bottom,
                             box->node ? box->node->tag.c_str() : "anon",
                             box->node ? box->node->get_attr("class").substr(0, 40).c_str() : "-",
                             (int)box->children.size(), box->style.overflow.c_str());
            return;
        }
    }

    const double radius = corner_radius(box);
    ++g_pstats.boxes;
    // An anonymous box is a layout artefact (the block that wraps an inline run,
    // the row a flex container generates), and CSS gives it no background and no
    // border. It carries a copy of its parent's ComputedStyle, so painting those
    // unconditionally drew the parent's border a second time inside it — the
    // duplicated rectangle across Wikipedia's search field was the input's 1px
    // border repeated on the anonymous block holding the placeholder text.
    const bool styled = box->node != nullptr;

    // A modal <dialog> paints the ::backdrop layer first: full viewport, tinted
    // by the dialog's own `::backdrop` rule when the site has one. Bootstrap 6
    // sets `background-color:#0000` there and dims nothing (its own CSS reads the
    // page as dimmed), so a hardcoded 50% black made the whole page grey.
    if (box->node && box->node->type == NodeType::Element && box->node->tag == "dialog" &&
        box->node->get_attr("data-nw-modal") == "1") {
        Rgb bd{};
        const auto it = box->node->pseudo_styles.find("backdrop");
        if (it != box->node->pseudo_styles.end()) {
            const auto bc = it->second.find("background-color");
            const auto bg = it->second.find("background");
            const std::string& raw = bc != it->second.end() ? bc->second
                                    : bg != it->second.end() ? bg->second : std::string();
            if (!raw.empty()) bd = resolve_color(raw, box);
        }
        if (!bd.ok) {
            bd.r = 0; bd.g = 0; bd.b = 0; bd.a = 0.5; bd.ok = true;
        }
        if (bd.a > 0.001) {
            cairo_save(cr);
            set_source_color(cr, bd);
            cairo_rectangle(cr, -4000, -4000, 16000, 16000);
            cairo_fill(cr);
            cairo_restore(cr);
        }
    }

    // box-shadow paints behind the box: outer shadows only (inset ones are
    // rare and would need the box's own fill as a mask).
    if (styled && !box->style.box_shadow.empty() && lowered(box->style.box_shadow) != "none") {
        StageTimer _t(&g_pstats.shadow);
        paint_box_shadow(cr, box, radius);
    }

    if (std::getenv("NW_DEBUG_BG") && !box->background.empty() &&
        box->width * box->height > 100000)
        std::fprintf(stderr, "bg %-28s y=%.0f h=%.0f w=%.0f %s\n",
                     box->node ? (box->node->tag + "." + box->node->get_attr("class")).substr(0, 28).c_str() : "anon",
                     box->y, box->height, box->width, box->background.c_str());
    if (styled && box->style.mask_image.empty() &&
        (!box->background.empty() || !box->background_image.empty() || radius > 0.5)) {
        StageTimer _t(&g_pstats.bg);
        // An empty background is transparent, NOT the element's text colour:
        // resolve_color()'s currentColor fallback would otherwise flood every
        // box that only has a background-image with opaque black text colour,
        // hiding the gradient behind it.
        const Rgb bg = box->background.empty() ? Rgb{} : resolve_color(box->background, box);
        if (bg.ok && bg.a > 0) {
            set_source_color(cr, bg);
            rounded_rect(cr, box->x, box->y, box->width, box->height, radius);
            cairo_fill(cr);
        }
    }

    // A generated ::before/::after layer (`content:""` + background/backdrop
    // filter, inset 0) paints over the element's own background and under its
    // content — that is Bootstrap's frosted navbar bar.
    if (!box->overlay_bg.empty() || box->overlay_blur > 0) {
        // backdrop-filter blurs what is BEHIND the layer, then the layer's own
        // background goes on top — blurring after the fill blurred the fill
        // itself and left the page behind sharp, so the bar read as a flat white
        // strip with the hero showing through it.
        if (box->overlay_blur > 0) {
            StageTimer _t(&g_pstats.blur);
            blur_box(cr, box->x, box->y, box->width, box->height, box->overlay_blur);
        }
        Rgb obg = box->overlay_bg.empty() ? Rgb{} : resolve_color(box->overlay_bg, box);
        if (obg.ok) obg.a = static_cast<float>(obg.a) * box->overlay_opacity;
        if (obg.ok && obg.a > 0) {
            const float ox = box->x + box->overlay_dx;
            const float ow = box->overlay_w > 0 ? box->overlay_w : box->width;
            const float oh = box->overlay_h > 0 ? box->overlay_h : box->height;
            const float oy = box->overlay_bottom ? box->y + box->height - oh : box->y + box->overlay_dy;
            set_source_color(cr, obg);
            rounded_rect(cr, ox, oy, ow, oh, box->overlay_h > 0 ? 0 : radius);
            cairo_fill(cr);
        }
    }

    // Background images stack: the FIRST layer is painted last (on top), so the
    // list is walked backwards. Multiple layers are how hero sections compose
    // several translucent radial glows over a base linear gradient.
    if (styled && !box->background_image.empty() && box->style.mask_image.empty()) {
        if (getenv("NW_DEBUG_BG"))
            fprintf(stderr, "BG <%s> %s | %s\n", box->node ? box->node->tag.c_str() : "?",
                    box->node ? box->node->get_attr("class").c_str() : "",
                    box->background_image.substr(0, 140).c_str());
        std::vector<std::string> layers = split_top_commas(box->background_image);
        for (auto it = layers.rbegin(); it != layers.rend(); ++it) {
            const std::string layer = lowered(*it);
            if (getenv("NW_DEBUG_BG")) fprintf(stderr, "  layer n=%zu '%s'\n", layers.size(), it->substr(0,90).c_str());
            if (layer.find("gradient(") != std::string::npos) {
                StageTimer _t(&g_pstats.gradient);
                paint_gradient(cr, box, *it);
            } else if (layer.find("url(") != std::string::npos) {
                StageTimer _t(&g_pstats.bgimage);
                paint_background_image(cr, box, *it);
            }
        }
    }

    // Borders. Each side is painted as its own trapezoid so asymmetric widths
    // and colours (tabs, arrows, table rules) come out right; with all sides
    // equal and a radius this is indistinguishable from a stroked rounded rect.
    const double bt = std::max(0.0, num(box->style.border_top_width));
    const double br = std::max(0.0, num(box->style.border_right_width));
    const double bb = std::max(0.0, num(box->style.border_bottom_width));
    const double bl = std::max(0.0, num(box->style.border_left_width));
    const bool any_border = styled && (bt > 0 || br > 0 || bb > 0 || bl > 0);
    if (any_border) {
        StageTimer _t(&g_pstats.border);
        const double x = box->x, y = box->y, w = box->width, h = box->height;
        auto side = [&](const std::string& color, const std::string& style,
                        const std::vector<std::pair<double, double>>& pts) {
            if (style == "none" || style == "hidden") return;
            const Rgb c = resolve_color(color, box);
            if (!c.ok || c.a <= 0) return;
            set_source_color(cr, c);
            cairo_new_path(cr);
            cairo_move_to(cr, pts[0].first, pts[0].second);
            for (size_t i = 1; i < pts.size(); ++i) cairo_line_to(cr, pts[i].first, pts[i].second);
            cairo_close_path(cr);
            cairo_fill(cr);
        };
        if (bt > 0 && bt == br && bt == bb && bt == bl) {
            // Uniform border with a radius: an even-odd ring between the outer
            // and inner rounded rects. The trapezoid path below draws square
            // corners, which is what made every Codex radio and pill a plain box
            // (`.cdx-radio__icon` is border 1px + border-radius 50%).
            const double r = corner_radius(box);
            const Rgb c = resolve_color(box->style.border_top_color, box);
            const bool same = box->style.border_top_color == box->style.border_right_color &&
                              box->style.border_top_color == box->style.border_bottom_color &&
                              box->style.border_top_color == box->style.border_left_color;
            if (r > 0.5 && same && c.ok && c.a > 0 && box->style.border_style != "none" &&
                box->style.border_style != "hidden") {
                set_source_color(cr, c);
                cairo_new_path(cr);
                rounded_rect(cr, x, y, w, h, r);
                const double iw = std::max(0.0, w - 2 * bt), ih = std::max(0.0, h - 2 * bt);
                if (iw > 0 && ih > 0) rounded_rect(cr, x + bt, y + bt, iw, ih, std::max(0.0, r - bt));
                cairo_set_fill_rule(cr, CAIRO_FILL_RULE_EVEN_ODD);
                cairo_fill(cr);
                cairo_set_fill_rule(cr, CAIRO_FILL_RULE_WINDING);
            } else {
                if (bt > 0) side(box->style.border_top_color, box->style.border_style,
                                 {{x, y}, {x + w, y}, {x + w - br, y + bt}, {x + bl, y + bt}});
                if (br > 0) side(box->style.border_right_color, box->style.border_style,
                                 {{x + w, y}, {x + w, y + h}, {x + w - br, y + h - bb}, {x + w - br, y + bt}});
                if (bb > 0) side(box->style.border_bottom_color, box->style.border_style,
                                 {{x, y + h}, {x + bl, y + h - bb}, {x + w - br, y + h - bb}, {x + w, y + h}});
                if (bl > 0) side(box->style.border_left_color, box->style.border_style,
                                 {{x, y}, {x + bl, y + bt}, {x + bl, y + h - bb}, {x, y + h}});
            }
        } else {
            if (bt > 0) side(box->style.border_top_color, box->style.border_style,
                             {{x, y}, {x + w, y}, {x + w - br, y + bt}, {x + bl, y + bt}});
            if (br > 0) side(box->style.border_right_color, box->style.border_style,
                             {{x + w, y}, {x + w, y + h}, {x + w - br, y + h - bb}, {x + w - br, y + bt}});
            if (bb > 0) side(box->style.border_bottom_color, box->style.border_style,
                             {{x, y + h}, {x + bl, y + h - bb}, {x + w - br, y + h - bb}, {x + w, y + h}});
            if (bl > 0) side(box->style.border_left_color, box->style.border_style,
                             {{x, y}, {x + bl, y + bt}, {x + bl, y + h - bb}, {x, y + h}});
        }
    }

    // `overflow: hidden|clip|scroll|auto` clips the box's content to its
    // padding box. Bootstrap's `.visually-hidden` is a 1px box with
    // `overflow:hidden`; without clipping its label ("Toggle theme") painted
    // across the navbar. `overflow-x`/`overflow-y` clip one axis only, which is
    // how a text row gets a scrollbar without losing its vertical overflow.
    const std::string ovx = lowered(box->style.overflow_x);
    const std::string ovy = lowered(box->style.overflow_y);
    auto clips_axis = [](const std::string& v) {
        return v.find("hidden") != std::string::npos || v.find("clip") != std::string::npos ||
               v.find("scroll") != std::string::npos || v.find("auto") != std::string::npos;
    };
    const bool clip_x = clips_axis(ovx);
    const bool clip_y = clips_axis(ovy);
    const bool clips = clip_x || clip_y || box->scroll_port;
    if (clips && box->width > 0 && box->height > 0) {
        cairo_save(cr);
        const double cx0 = box->x + box->border_left, cy0 = box->y + box->border_top;
        const double cw = std::max(0.0, static_cast<double>(box->width - 2 * box->border_width));
        const double chh = std::max(0.0, static_cast<double>(box->height - 2 * box->border_width));
        if (clip_x && clip_y) {
            cairo_rectangle(cr, cx0, cy0, cw, chh);
        } else if (clip_x) {
            cairo_rectangle(cr, cx0, -1e6, cw, 2e6);
        } else {
            cairo_rectangle(cr, -1e6, cy0, 2e6, chh);
        }
        cairo_clip(cr);
        if (std::getenv("NW_DEBUG_CLIP"))
            std::fprintf(stderr, "CLIP %s.%s rect=[%.0f,%.0f %.0fx%.0f] x=%d y=%d scroll_port=%d\n",
                         box->node ? box->node->tag.c_str() : "anon",
                         box->node ? box->node->get_attr("class").substr(0, 26).c_str() : "-",
                         cx0, cy0, cw, chh, (int)clip_x, (int)clip_y, (int)box->scroll_port);
        // Scrolled content moves, the box's own background and border do not.
        // The clip stays in box coordinates, so the translation applies to the
        // children and the box's own text runs only.
        if (box->scroll_y > 0) cairo_translate(cr, 0, -box->scroll_y);
    }
    // <iframe>: paint the framed document clipped to the frame box. The nested
    // layout is built during layout at the frame's own size, so no scaling.
    if (box->frame && box->frame->root && box->width > 0 && box->height > 0) {
        cairo_save(cr);
        // Clip to the padding box (inside the frame's own border) and offset by
        // it, so the framed document starts where a browser puts it.
        // Border widths come from the computed style: the per-side box fields
        // are only filled when the shorthand was expanded by the author sheet.
        const double bfl = css_px(box->style.border_left_width, 0);
        const double bft = css_px(box->style.border_top_width, 0);
        const double bfr = css_px(box->style.border_right_width, 0);
        const double bfb = css_px(box->style.border_bottom_width, 0);
        const float fx = box->x + static_cast<float>(bfl);
        const float fy = box->y + static_cast<float>(bft);
        const float fw = std::max(0.0f, box->width - static_cast<float>(bfl + bfr));
        const float fh = std::max(0.0f, box->height - static_cast<float>(bft + bfb));
        cairo_rectangle(cr, fx, fy, fw, fh);
        cairo_clip(cr);
        cairo_translate(cr, fx - box->frame->root->x, fy - box->frame->root->y);
        paint_box(cr, box->frame->root, false);
        cairo_restore(cr);
    }

    // ---- form-control widgets -------------------------------------------
    // Checkbox/radio/range/color and progress/meter are replaced content: their
    // appearance is not CSS, so it is drawn here instead of in the cascade.
    if (box->node && box->node->type == NodeType::Element && box->width > 0 && box->height > 0) {
        StageTimer _t(&g_pstats.widget);
        const std::string& tag = box->node->tag;
        const double bx = box->x, by = box->y, bw = box->width, bh = box->height;
        if (tag == "input") {
            std::string type = lowered(box->node->get_attr("type"));
            // Boolean attributes: presence counts, the value is "".
            bool checked = false;
            for (const auto& kv : box->node->attrs)
                if (kv.first == "checked" || kv.first == "data-checked") checked = true;
            if (type == "checkbox" || type == "radio") {
                // A styled checkbox (`input:checked{background:…}`) keeps its
                // background: the box's own fill was already painted above, and
                // filling white over it here made every styled control look
                // dead — the click worked, the colour never appeared.
                const Rgb own = box->background.empty() ? Rgb{} : resolve_color(box->background, box);
                const bool has_own = own.ok && own.a > 0;
                cairo_save(cr);
                cairo_set_line_width(cr, 1);
                if (type == "radio") {
                    const double r = std::min(bw, bh) / 2.0;
                    cairo_arc(cr, bx + bw / 2, by + bh / 2, r - 0.5, 0, 2 * M_PI);
                } else {
                    rounded_rect(cr, bx + 0.5, by + 0.5, bw - 1, bh - 1, 2);
                }
                if (!has_own) {
                    cairo_set_source_rgb(cr, 1, 1, 1);
                    cairo_fill_preserve(cr);
                }
                cairo_set_source_rgb(cr, 0.463, 0.463, 0.463);
                cairo_stroke(cr);
                if (checked) {
                    if (has_own) cairo_set_source_rgb(cr, 1, 1, 1);
                    else cairo_set_source_rgb(cr, 0.0, 0.4, 0.8);
                    if (type == "radio") {
                        cairo_arc(cr, bx + bw / 2, by + bh / 2, std::max(1.0, bw / 2 - 3.5), 0, 2 * M_PI);
                        cairo_fill(cr);
                    } else {
                        cairo_set_line_width(cr, 1.8);
                        cairo_move_to(cr, bx + bw * 0.24, by + bh * 0.52);
                        cairo_line_to(cr, bx + bw * 0.44, by + bh * 0.72);
                        cairo_line_to(cr, bx + bw * 0.77, by + bh * 0.30);
                        cairo_stroke(cr);
                    }
                }
                cairo_restore(cr);
            } else if (type == "range") {
                const std::string v = box->node->get_attr("value");
                const std::string mn = box->node->get_attr("min");
                const std::string mx = box->node->get_attr("max");
                const double lo = mn.empty() ? 0 : std::atof(mn.c_str());
                const double hi = mx.empty() ? 100 : std::atof(mx.c_str());
                const double val = v.empty() ? (lo + hi) / 2 : std::atof(v.c_str());
                const double frac = hi > lo ? std::min(1.0, std::max(0.0, (val - lo) / (hi - lo))) : 0.5;
                const double cy = by + bh / 2;
                cairo_save(cr);
                cairo_set_line_width(cr, 3);
                cairo_set_source_rgb(cr, 0.94, 0.94, 0.94);
                cairo_move_to(cr, bx + 2, cy);
                cairo_line_to(cr, bx + bw - 2, cy);
                cairo_stroke(cr);
                cairo_set_source_rgb(cr, 0.0, 0.4, 0.8);
                cairo_move_to(cr, bx + 2, cy);
                cairo_line_to(cr, bx + 2 + (bw - 4) * frac, cy);
                cairo_stroke(cr);
                const double tx = bx + 2 + (bw - 4) * frac;
                cairo_arc(cr, tx, cy, 7, 0, 2 * M_PI);
                cairo_set_source_rgb(cr, 0.0, 0.45, 0.85);
                cairo_fill(cr);
                cairo_restore(cr);
            } else if (type == "color") {
                const std::string v = box->node->get_attr("value");
                const Rgb c = parse_color(v.empty() ? "#000000" : v);
                cairo_save(cr);
                if (c.ok) set_source_color(cr, c);
                cairo_rectangle(cr, bx + 1, by + 1, bw - 2, bh - 2);
                cairo_fill(cr);
                cairo_restore(cr);
            }
            // A text field paints its value, or its placeholder in grey. Without
            // this, focusing a field and typing changed the DOM and nothing
            // appeared on screen — the same "the click did nothing" symptom as a
            // dead activation behavior, one layer further down.
            const bool textish = type.empty() || type == "text" || type == "search" ||
                                 type == "email" || type == "url" || type == "tel" ||
                                 type == "number" || type == "password";
            if (textish) {
                std::string text = box->node->get_attr("value");
                bool placeholder = false;
                if (text.empty()) {
                    text = box->node->get_attr("placeholder");
                    placeholder = !text.empty();
                }
                {
                    const float pl = static_cast<float>(css_px(box->style.padding_left, 0));
                    const float pt = static_cast<float>(css_px(box->style.padding_top, 0));
                    const float fs = static_cast<float>(css_px(box->style.font_size, 16.0f));
                    const std::string& lhv = box->style.line_height;
                    const float lh = (lhv == "normal" || lhv.empty())
                                         ? fs * 1.2f
                                         : static_cast<float>(css_px(lhv, fs * 1.2f));
                    const std::string& fw = box->style.font_weight;
                    const bool bold = fw == "bold" || std::atoi(fw.c_str()) >= 600;
                    float text_end = bx + pl + 1;
                    // Password fields show bullets; this font's bullet is plain
                    // '*' — one honest approximation instead of a mangled glyph.
                    if (type == "password") text.assign(text.size(), '*');
                    TextBox tb;
                    tb.text = text;
                    tb.font_size = fs;
                    tb.line_height = lh;
                    tb.bold = bold;
                    tb.family = box->style.font_family;
                    tb.color = placeholder ? "#808080" : box->style.color;
                    tb.x = bx + pl + 1;
                    tb.y = by + pt + (bh - pt * 2 - lh) / 2;
                    if (tb.y < by) tb.y = by;
                    tb.advance = measure_text_width_family(text, fs, tb.bold, tb.family);
                    tb.max_x = tb.x + tb.advance;
                    if (!text.empty()) draw_text(cr, tb);
                    text_end = tb.x + tb.advance;
                    // Caret: the focused field shows where typing lands. Steady,
                    // not blinking — a repaint timer per focused field would cost
                    // a full frame every 500 ms for a 1 px line.
                    if (box->node == focused_node()) {
                        const bool placeholder_only = placeholder;
                        const float cx = std::floor(placeholder_only ? bx + pl + 1 : text_end + 0.5f) + 0.5f;
                        const float cy = by + pt + (bh - pt * 2 - lh) / 2 < by
                                             ? by
                                             : by + pt + (bh - pt * 2 - lh) / 2;
                        cairo_save(cr);
                        const std::string& col = box->style.color;
                        cairo_set_source_rgb(cr, 0.07, 0.07, 0.07);
                        if (!col.empty()) {
                            const Rgb c = resolve_color(col, box);
                            if (c.ok && c.a > 0) set_source_color(cr, c);
                        }
                        cairo_set_line_width(cr, 1.0);
                        cairo_move_to(cr, cx, cy + 1);
                        cairo_line_to(cr, cx, cy + lh - 1);
                        cairo_stroke(cr);
                        cairo_restore(cr);
                    }
                }
            }
        } else if (tag == "progress" || tag == "meter") {
            const std::string v = box->node->get_attr("value");
            const std::string mx = box->node->get_attr("max");
            const std::string mn = box->node->get_attr("min");
            const double lo = mn.empty() ? 0 : std::atof(mn.c_str());
            const double hi = mx.empty() ? 1.0 : std::atof(mx.c_str());
            double val = v.empty() ? 0.0 : std::atof(v.c_str());
            const double frac = (v.empty() || hi <= lo) ? 0.0
                                : std::min(1.0, std::max(0.0, (val - lo) / (hi - lo)));
            cairo_save(cr);
            if (frac > 0) {
                if (tag == "progress") cairo_set_source_rgb(cr, 0.0, 0.4, 0.8);
                else cairo_set_source_rgb(cr, 0.13, 0.6, 0.28);
                cairo_rectangle(cr, bx + 1, by + 1, (bw - 2) * frac, bh - 2);
                cairo_fill(cr);
            }
            // Inner keyline, like Chrome's progress bar.
            cairo_set_source_rgba(cr, 0, 0, 0, 0.25);
            cairo_set_line_width(cr, 1);
            cairo_rectangle(cr, bx + 0.5, by + 0.5, bw - 1, bh - 1);
            cairo_stroke(cr);
            cairo_restore(cr);
        }
    }

    if (styled && !box->style.mask_image.empty()) {
        const size_t at = box->style.mask_image.find("url(");
        if (at != std::string::npos) {
            const size_t open = at + 4;
            const size_t close = box->style.mask_image.find(')', open);
            std::string ref = close == std::string::npos
                                  ? box->style.mask_image.substr(open)
                                  : box->style.mask_image.substr(open, close - open);
            while (!ref.empty() && (ref.front() == '"' || ref.front() == '\'' || ref.front() == ' '))
                ref.erase(ref.begin());
            while (!ref.empty() && (ref.back() == '"' || ref.back() == '\'' || ref.back() == ' '))
                ref.pop_back();
            const std::string tint = box->style.background != "transparent" ? box->style.background
                                                                           : box->style.color;
            paint_svg_url(cr, ref, box->x, box->y, box->width, box->height, tint);
        }
    }
    if (!box->image_url.empty()) {
        StageTimer _t(&g_pstats.image);
        paint_image(cr, box);
    }
    if (box->node && box->node->type == NodeType::Element && box->node->tag == "svg") {
        StageTimer _t(&g_pstats.svg);
        paint_svg(cr, box);
    }
    if (std::getenv("NW_DEBUG_PAINT_RET"))
        for (const TextBox& tb0 : box->textboxes)
            if (tb0.y > 140 && tb0.y < 170) {
                cairo_matrix_t m;
                cairo_get_matrix(cr, &m);
                cairo_rectangle_list_t* cl = cairo_copy_clip_rectangle_list(cr);
                std::fprintf(stderr, "CLIPSTATE %d n=%d first=[%.0f,%.0f %.0fx%.0f]\n",
                             cl ? (int)cl->status : -1, cl ? cl->num_rectangles : -1,
                             (cl && cl->num_rectangles) ? cl->rectangles[0].x : 0.0,
                             (cl && cl->num_rectangles) ? cl->rectangles[0].y : 0.0,
                             (cl && cl->num_rectangles) ? cl->rectangles[0].width : 0.0,
                             (cl && cl->num_rectangles) ? cl->rectangles[0].height : 0.0);
                if (cl) cairo_rectangle_list_destroy(cl);
                std::fprintf(stderr, "DRAW #%ld y=%.0f x=%.0f adv=%.0f c=%s ctm=[%g %g %g %g %g %g] '%s'\n",
                             g_paint_seen,
                             tb0.y, tb0.x, tb0.advance, tb0.color.c_str(), m.xx, m.yx, m.xy, m.yy,
                             m.x0, m.y0, tb0.text.substr(0, 18).c_str());
            }
    for (const TextBox& tb : box->textboxes) {
        StageTimer _t(&g_pstats.text);
        ++g_pstats.textruns;
        if (std::getenv("NW_DEBUG_TEXT") && tb.y > 150 && tb.y < 400)
            std::fprintf(stderr, "text y=%.0f x=%.0f lh=%.0f color=%s \"%s\"\n", tb.y, tb.x,
                         tb.line_height, tb.color.c_str(), tb.text.substr(0, 24).c_str());
        draw_text(cr, tb);
    }

    // text-decoration paints with the text's own colour, just under the baseline.
    const std::string deco = lowered(box->style.text_decoration);
    if (deco.find("underline") != std::string::npos) {
        for (const TextBox& tb : box->textboxes) {
            if (tb.text.empty()) continue;
            const Rgb c = resolve_color(tb.color, box);
            if (!c.ok) continue;
            set_source_color(cr, c);
            const double thickness = std::max(1.0, tb.font_size / 16.0);
            const double y = tb.y + tb.line_height - thickness * 2.0;
            cairo_rectangle(cr, tb.x, y, tb.advance > 0 ? tb.advance : tb.max_x - tb.x, thickness);
            cairo_fill(cr);
        }
    } else if (deco.find("line-through") != std::string::npos) {
        for (const TextBox& tb : box->textboxes) {
            if (tb.text.empty()) continue;
            const Rgb c = resolve_color(tb.color, box);
            if (!c.ok) continue;
            set_source_color(cr, c);
            const double thickness = std::max(1.0, tb.font_size / 16.0);
            const double y = tb.y + tb.line_height * 0.55;
            cairo_rectangle(cr, tb.x, y, tb.advance > 0 ? tb.advance : tb.max_x - tb.x, thickness);
            cairo_fill(cr);
        }
    }

    // Stacking order. A positioned box with a z-index paints above/below its
    // siblings by that number instead of by document order; that is what puts
    // dropdowns and modals on top and keeps decorative negative-z layers
    // behind the text. Equal z-values keep document order. `z-index` also
    // applies to flex and grid *items* even when they are static, which is how
    // utilities like `z-2` on a static column work.
    const std::string pdisp = lowered(box->style.display);
    const bool item_container = pdisp.find("flex") != std::string::npos ||
                                pdisp.find("grid") != std::string::npos;
    auto z_of = [item_container](const Box* c) {
        const bool positioned =
            !c->style.position.empty() && c->style.position != "static";
        if (!positioned && !item_container) return 0;
        return c->z_index;
    };
    std::vector<const Box*> negative, positive;
    for (const Box* child : box->children) {
        const int z = z_of(child);
        if (z < 0) negative.push_back(child);
        else if (z > 0) positive.push_back(child);
    }
    auto by_z = [&](const Box* a, const Box* b) { return z_of(a) < z_of(b); };
    std::stable_sort(negative.begin(), negative.end(), by_z);
    std::stable_sort(positive.begin(), positive.end(), by_z);

    const bool child_cull = cull && !box->scroll_port && !box->frame;
    for (const Box* child : negative) paint_box(cr, child, child_cull);
    for (const Box* child : box->children)
        if (z_of(child) == 0) paint_box(cr, child, child_cull);
    for (const Box* child : positive) paint_box(cr, child, child_cull);
    if (box->scroll_port && box->width > 0 && box->height > 0) {
        // Classic scrollbar of the scrolled port: a 15px track with a
        // proportional thumb, painted in the scrolled coordinate space (undo the
        // content translation first, or the bar would scroll away with it).
        cairo_save(cr);
        cairo_translate(cr, 0, box->scroll_y);
        const double track_w = 15.0;
        const double px = box->x + box->width - box->border_right - track_w;
        const double py = box->y + box->border_top;
        const double ph = std::max(0.0f, box->height - box->border_top - box->border_bottom);
        cairo_set_source_rgb(cr, 241 / 255.0, 241 / 255.0, 241 / 255.0);
        cairo_rectangle(cr, px, py, track_w, ph);
        cairo_fill(cr);
        const double ratio = box->content_h > 0 ? std::min(1.0, ph / box->content_h) : 1.0;
        const double thumb_h = std::max(24.0, ph * ratio);
        const double max_scroll = std::max(1.0f, box->content_h - box->client_h);
        const double travel = std::max(0.0, ph - thumb_h);
        const double thumb_y = py + travel * (box->scroll_y / max_scroll);
        cairo_set_source_rgb(cr, 193 / 255.0, 193 / 255.0, 193 / 255.0);
        cairo_rectangle(cr, px + 2, thumb_y + 2, track_w - 4, thumb_h - 4);
        cairo_fill(cr);
        cairo_restore(cr);
    }
    if (clips && box->width > 0 && box->height > 0) cairo_restore(cr);
    // apply_transform() saved the CTM around its translate/rotate/scale ops;
    // leaving it open leaked the transform into every later sibling.
    if (transformed) cairo_restore(cr);

    if (grouped) {
        cairo_pop_group_to_source(cr);
        cairo_paint_with_alpha(cr, opacity);
    }
    cairo_restore(cr);
}

}  // namespace

namespace {
// The viewport scrollbar. It lives in surface space (no page translate), so a
// scrolled frame can redraw just its 15px strip instead of repainting the page.
void paint_viewport_scrollbar(cairo_t* cr, const Layout& layout, int width, int height,
                              float scroll_y) {
    const float doc_h = layout.root ? std::max(layout.root->height, layout.content_height) : 0.0f;
    if (!(doc_h > layout.viewport_height + 0.5f && layout.viewport_height > 0 && width > 20)) return;
    const double track_w = 15.0;
    const double px = width - track_w;
    const double ph = std::min<double>(height, layout.viewport_height);
    cairo_set_source_rgb(cr, 241 / 255.0, 241 / 255.0, 241 / 255.0);
    cairo_rectangle(cr, px, 0, track_w, ph);
    cairo_fill(cr);
    const double thumb_h = std::max(24.0, ph * std::min(1.0, ph / doc_h));
    const double max_scroll = std::max(1.0, static_cast<double>(doc_h - layout.viewport_height));
    const double travel = std::max(0.0, ph - thumb_h);
    const double thumb_y = travel * (scroll_y / max_scroll);
    cairo_set_source_rgb(cr, 193 / 255.0, 193 / 255.0, 193 / 255.0);
    cairo_rectangle(cr, px + 2, thumb_y + 2, track_w - 4, thumb_h - 4);
    cairo_fill(cr);
}

// Rasterises the page into a fresh image surface. One surface per frame: the
// live view server re-renders whenever the DOM or the scroll offset changed, and
// a cached surface that is painted over twice would smear the previous frame.
cairo_surface_t* render_surface(const Layout& layout, int width, int height,
                                const std::string& background, float scroll_y,
                                float scale = 1.0f, int device = 1) {
    cairo_surface_t* surface = cairo_image_surface_create(CAIRO_FORMAT_ARGB32,
                                                         width * device, height * device);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return nullptr;
    }
    cairo_t* cr = cairo_create(surface);
    const Rgb bg = parse_color(background);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    if (bg.ok) {
        set_source_color(cr, bg);
        cairo_paint(cr);
    }

    // Zoom is a device scale: layout happens at viewport/scale CSS pixels and
    // the whole tree is painted through one CTM, exactly like a browser zoom.
    // `device` (Retina) multiplies that again without touching layout.
    if (scale * device != 1.0f) cairo_scale(cr, scale * device, scale * device);
    // Visible band in page coordinates, with room for shadows and sticky boxes.
    // A page with viewport-anchored boxes (sticky/fixed) is never culled: sticky
    // positioning shifts boxes at paint time, so a box's laid-out y no longer
    // says where its subtree lands, and Talk:Main_Page lost its whole article
    // column that way while its sticky sidebar still painted. Culling is an
    // optimisation for long static pages, which is exactly where it still runs.
    bool anchored = false;
    {
        std::vector<const Box*> stack{layout.root};
        while (!stack.empty() && !anchored) {
            const Box* b = stack.back();
            stack.pop_back();
            if (!b) continue;
            if (b->style.position == "sticky" || b->style.position == "fixed") anchored = true;
            for (const Box* c : b->children) stack.push_back(c);
        }
    }
    g_band_top = std::getenv("NW_NO_CULL_TOP") || anchored ? -1e9f : (std::getenv("NW_NO_CULL") ? -1e9f : scroll_y - 80.0f);
    g_band_bottom = std::getenv("NW_NO_CULL_BOTTOM") || anchored ? 1e9f : (std::getenv("NW_NO_CULL") ? 1e9f : scroll_y + static_cast<float>(height) / std::max(0.1f, scale) + 80.0f);
    g_band_valid = true;
    g_extent_cache.clear();
    // Scroll offset: the page is painted at absolute coordinates, so scrolling
    // is a translation of everything except `position: fixed` (which is anchored
    // to the viewport and therefore already correct for the scrolled window).
    if (scroll_y > 0) cairo_translate(cr, 0, -scroll_y);
    // Modal dialogs go in a second pass (the top layer): their backdrop has to
    // cover the sections that come after them in document order.
    std::vector<const Box*> top_layer;
    if (g_pstats.on) g_pstats = PaintStats();
    {
        std::function<void(const Box*)> collect = [&](const Box* b) {
            if (!b) return;
            if (b->node && b->node->type == NodeType::Element && b->node->tag == "dialog" &&
                b->node->get_attr("data-nw-modal") == "1")
                top_layer.push_back(b);
            for (const Box* c : b->children) collect(c);
        };
        collect(layout.root);
    }
    if (!top_layer.empty()) {
        if (std::getenv("NW_DEBUG_LAYER"))
            std::fprintf(stderr, "paint: top layer %zu dialog(s)\n", top_layer.size());
        g_top_layer_skip = &top_layer;
        paint_box(cr, layout.root, true);
        g_top_layer_skip = nullptr;
        for (const Box* b : top_layer) paint_box(cr, b, false);
    } else {
        paint_box(cr, layout.root, true);
    }
    if (std::getenv("NW_DEBUG_PAINT"))
        std::fprintf(stderr, "paint-status %s (save/restore imbalance shows as invalid-restore)\n",
                     cairo_status_to_string(cairo_status(cr)));
    g_band_valid = false;   // selection and the frame's own chrome are never culled
    paint_viewport_scrollbar(cr, layout, width, height, scroll_y);
    // Selection highlight: page coordinates, same CTM as the page, so it lands
    // on the glyphs whether the frame is scrolled or zoomed.
    paint_selection(cr, layout, scroll_y, scale);
    cairo_surface_flush(surface);
    print_paint_stats();
    cairo_destroy(cr);
    return surface;
}

struct PngBuffer {
    std::string* out;
};

cairo_status_t write_png_chunk(void* closure, const unsigned char* data, unsigned int length) {
    auto* buf = static_cast<PngBuffer*>(closure);
    buf->out->append(reinterpret_cast<const char*>(data), length);
    return CAIRO_STATUS_SUCCESS;
}
}  // namespace

void scroll_buffer(std::vector<unsigned char>& out, int stride, int width, int height,
                   int device, int dy_rows) {
    if (width < 1 || height < 1 || device < 1 || dy_rows == 0) return;
    // Pure row move on the byte buffer. Wrapping it in a cairo surface meant
    // cairo saw external writes and its flush could put the pre-shift snapshot
    // back, which is why a blitted frame never matched a full repaint.
    const long row_bytes = static_cast<long>(width) * device * 4;
    const long total = static_cast<long>(height) * device;
    if (stride < row_bytes) return;
    if (out.size() < static_cast<size_t>(stride) * static_cast<size_t>(std::max(1, height)) *
                         static_cast<size_t>(device))
        return;
    unsigned char* p = out.data();
    if (std::labs(static_cast<long>(dy_rows)) >= total) return;
    if (dy_rows > 0)
        std::memmove(p, p + static_cast<long>(dy_rows) * row_bytes,
                     static_cast<size_t>(total - dy_rows) * row_bytes);
    else
        std::memmove(p + (-static_cast<long>(dy_rows)) * row_bytes, p,
                     static_cast<size_t>(total + dy_rows) * row_bytes);
}

bool paint_rows_into(std::vector<unsigned char>& out, int stride, int width, int height,
                     const Layout& layout, const std::string& background, float scroll_y,
                     float scale, int device, float y0, float y1) {
    if (width < 1 || height < 1 || device < 1) return false;
    const long row_bytes = static_cast<long>(width) * device * 4;
    if (stride < row_bytes) return false;
    if (out.size() < static_cast<size_t>(stride) * static_cast<size_t>(height) * device)
        return false;
    if (y1 <= y0) return true;

    cairo_surface_t* surface = cairo_image_surface_create_for_data(
        out.data(), CAIRO_FORMAT_ARGB32, width * device, height * device, stride);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return false;
    }
    cairo_t* cr = cairo_create(surface);
    // Clip first, in surface space: everything below paints only this band.
    const double top = (static_cast<double>(y0) - scroll_y) * device;
    const double band = (static_cast<double>(y1) - static_cast<double>(y0)) * device;
    cairo_rectangle(cr, 0, top, width * device, band);
    cairo_clip(cr);

    const Rgb bg = parse_color(background);
    cairo_set_source_rgb(cr, 1, 1, 1);
    cairo_paint(cr);
    if (bg.ok) {
        set_source_color(cr, bg);
        cairo_paint(cr);
    }
    if (scale * device != 1.0f) cairo_scale(cr, scale * device, scale * device);
    g_band_top = y0 - 80.0f;
    g_band_bottom = y1 + 80.0f;
    g_band_valid = true;
    if (scroll_y > 0) cairo_translate(cr, 0, -scroll_y);
    paint_box(cr, layout.root, true);
    g_band_valid = false;
    cairo_surface_mark_dirty(surface);
    cairo_surface_flush(surface);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
    return true;
}

void paint_chrome_into(std::vector<unsigned char>& out, int stride, int width, int height,
                       const Layout& layout, float scroll_y, int device) {
    if (width < 1 || height < 1 || device < 1) return;
    cairo_surface_t* surface = cairo_image_surface_create_for_data(
        out.data(), CAIRO_FORMAT_ARGB32, width * device, height * device, stride);
    if (cairo_surface_status(surface) != CAIRO_STATUS_SUCCESS) {
        cairo_surface_destroy(surface);
        return;
    }
    cairo_t* cr = cairo_create(surface);
    cairo_scale(cr, device, device);
    paint_viewport_scrollbar(cr, layout, width, height, scroll_y);
    cairo_surface_mark_dirty(surface);
    cairo_surface_flush(surface);
    cairo_destroy(cr);
    cairo_surface_destroy(surface);
}

bool paint_to_png(const Layout& layout, const std::string& out_path, int width, int height,
                  const std::string& background, float scroll_y, float scale, int device) {
    if (width < 1 || height < 1) return false;
    const bool stats = std::getenv("NW_DEBUG_PAINT") != nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    cairo_surface_t* surface =
        render_surface(layout, width, height, background, scroll_y, scale, device);
    if (!surface) return false;
    const auto t1 = std::chrono::steady_clock::now();
    const cairo_status_t st = cairo_surface_write_to_png(surface, out_path.c_str());
    const auto t2 = std::chrono::steady_clock::now();
    cairo_surface_destroy(surface);
    if (stats) {
        const double draw_ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
        const double png_ms = std::chrono::duration<double, std::milli>(t2 - t1).count();
        std::fprintf(stderr, "paint_to_png: draw %.1fms | png encode %.1fms (%dx%d)\n",
                     draw_ms, png_ms, width, height);
    }
    if (st != CAIRO_STATUS_SUCCESS) {
        std::fprintf(stderr, "paint: png write failed (%s)\n", cairo_status_to_string(st));
        return false;
    }
    return true;
}

// A libpng writer for the frame stream. cairo's own PNG writer runs zlib at
// level 6 with adaptive filtering, which cost 240-500 ms per frame on this host
// — more than the paint itself, on every wheel notch of the live view. The
// frames are opaque screenshots, so: RGB (no alpha channel), a low zlib level
// and no filtering trade a few hundred KB for a 3-4x faster encode.
void png_write_mem(png_structp png, png_bytep data, png_size_t len) {
    auto* out = static_cast<std::string*>(png_get_io_ptr(png));
    out->append(reinterpret_cast<const char*>(data), static_cast<size_t>(len));
}

// Encode an already-painted BGRA frame (what the window's pixel buffer holds).
// Same fast path as write_png_fast, without borrowing a cairo surface.
bool png_encode_bgra(const unsigned char* data, int stride, int w, int h, std::string& out,
                     int level) {
    if (!data || w < 1 || h < 1) return false;
    out.clear();
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return false;
    }
    png_set_write_fn(png, &out, png_write_mem, nullptr);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, level);
    png_set_filter(png, 0, PNG_FILTER_NONE);
    png_write_info(png, info);
    std::vector<unsigned char> row(static_cast<size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        const unsigned char* src = data + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = src[x * 4 + 2];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 0];
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    return true;
}

bool write_png_fast(cairo_surface_t* surface, std::string& out, int level) {
    if (!surface) return false;
    cairo_surface_flush(surface);
    const int w = cairo_image_surface_get_width(surface);
    const int h = cairo_image_surface_get_height(surface);
    const int stride = cairo_image_surface_get_stride(surface);
    const unsigned char* data = cairo_image_surface_get_data(surface);
    if (w < 1 || h < 1 || !data) return false;
    png_structp png = png_create_write_struct(PNG_LIBPNG_VER_STRING, nullptr, nullptr, nullptr);
    if (!png) return false;
    png_infop info = png_create_info_struct(png);
    if (!info) {
        png_destroy_write_struct(&png, nullptr);
        return false;
    }
    if (setjmp(png_jmpbuf(png))) {
        png_destroy_write_struct(&png, &info);
        return false;
    }
    png_set_write_fn(png, &out, png_write_mem, nullptr);
    png_set_IHDR(png, info, static_cast<png_uint_32>(w), static_cast<png_uint_32>(h), 8,
                 PNG_COLOR_TYPE_RGB, PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                 PNG_FILTER_TYPE_DEFAULT);
    png_set_compression_level(png, level);
    png_set_filter(png, 0, PNG_FILTER_NONE);
    png_write_info(png, info);
    // cairo ARGB32 on little-endian is BGRA bytes; strip alpha and swap R/B.
    std::vector<unsigned char> row(static_cast<size_t>(w) * 3);
    for (int y = 0; y < h; ++y) {
        const unsigned char* src = data + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; ++x) {
            row[x * 3 + 0] = src[x * 4 + 2];
            row[x * 3 + 1] = src[x * 4 + 1];
            row[x * 3 + 2] = src[x * 4 + 0];
        }
        png_write_row(png, row.data());
    }
    png_write_end(png, info);
    png_destroy_write_struct(&png, &info);
    return true;
}

bool paint_to_png_buffer(const Layout& layout, std::string& out, int width, int height,
                         const std::string& background, float scroll_y, float scale) {
    if (width < 1 || height < 1) return false;
    const bool stats = std::getenv("NW_DEBUG_PAINT") != nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    cairo_surface_t* surface = render_surface(layout, width, height, background, scroll_y, scale);
    if (!surface) return false;
    const auto t1 = std::chrono::steady_clock::now();
    out.clear();
    int level = 3;
    if (const char* lv = std::getenv("NW_PNG_LEVEL")) level = std::atoi(lv);
    bool ok = write_png_fast(surface, out, level);
    if (!ok) {
        PngBuffer buf{&out};
        ok = cairo_surface_write_to_png_stream(surface, write_png_chunk, &buf) == CAIRO_STATUS_SUCCESS;
    }
    const auto t2 = std::chrono::steady_clock::now();
    cairo_surface_destroy(surface);
    if (stats) {
        std::fprintf(stderr, "png frame: draw %.1fms | encode %.1fms (%.0f KB, level %d)\n",
                     std::chrono::duration<double, std::milli>(t1 - t0).count(),
                     std::chrono::duration<double, std::milli>(t2 - t1).count(),
                     out.size() / 1024.0, level);
    }
    return ok;
}

// A native window needs pixels, not a PNG: decode-per-frame would spend more
// time in zlib than in layout. cairo's ARGB32 image surface is already the
// premultiplied BGRA layout CGImage wants on little-endian, so this is a row
// copy (cairo pads rows to a 4-byte stride, so it is not one memcpy).
bool paint_to_rgba_buffer(const Layout& layout, std::vector<unsigned char>& out, int& stride,
                          int width, int height, const std::string& background, float scroll_y,
                          float scale, int device) {
    stride = 0;
    if (width < 1 || height < 1 || device < 1) return false;
    cairo_surface_t* surface = render_surface(layout, width, height, background, scroll_y, scale,
                                              device);
    if (!surface) return false;
    cairo_surface_flush(surface);
    const unsigned char* data = cairo_image_surface_get_data(surface);
    if (!data) {
        cairo_surface_destroy(surface);
        return false;
    }
    const int src_stride = cairo_image_surface_get_stride(surface);
    const int row_bytes = width * device * 4;
    const int rows = height * device;
    out.resize(static_cast<size_t>(row_bytes) * static_cast<size_t>(rows));
    for (int y = 0; y < rows; ++y)
        std::memcpy(out.data() + static_cast<size_t>(y) * row_bytes, data + static_cast<size_t>(y) * src_stride,
                    static_cast<size_t>(row_bytes));
    cairo_surface_destroy(surface);
    stride = row_bytes;
    return true;
}

}  // namespace nordwind
