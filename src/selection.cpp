#include "selection.h"

#include "paint.h"

#include <algorithm>
#include <cmath>
#include <cairo.h>

namespace nordwind {

namespace {

Selection g_selection;

// One painted text run, in document order. The selection is a range over this
// flat list, which is also reading order for ordinary prose.
struct Run {
    const Box* box = nullptr;
    const TextBox* tb = nullptr;
    float x0 = 0, x1 = 0;   // painted extent on the line
    float y0 = 0, y1 = 0;   // line box
};

void collect_runs(const Box* b, std::vector<Run>& out) {
    if (!b) return;
    for (const TextBox& tb : b->textboxes) {
        if (tb.text.empty()) continue;
        Run r;
        r.box = b;
        r.tb = &tb;
        r.x0 = tb.x;
        r.x1 = tb.x + std::max(tb.advance, tb.max_x - tb.x);
        r.y0 = tb.y;
        r.y1 = tb.y + tb.line_height;
        out.push_back(r);
    }
    for (const Box* c : b->children) collect_runs(c, out);
}

float run_width(const TextBox& tb) {
    return measure_text_width_family(tb.text, tb.font_size, tb.bold, tb.family);
}

// Width of the first `n` bytes of the run.
float prefix_width(const TextBox& tb, int n) {
    if (n <= 0) return 0.0f;
    if (static_cast<size_t>(n) >= tb.text.size()) return run_width(tb);
    return measure_text_width_family(tb.text.substr(0, static_cast<size_t>(n)), tb.font_size,
                                     tb.bold, tb.family);
}

// Character index under `x` inside one run: measured prefix by prefix, so it
// lands on the same glyph boundary the painter drew.
int char_at(const TextBox& tb, float x) {
    if (x <= tb.x) return 0;
    const float w = run_width(tb);
    if (x >= tb.x + w) return static_cast<int>(tb.text.size());
    for (size_t i = 1; i <= tb.text.size(); ++i) {
        if (tb.x + prefix_width(tb, static_cast<int>(i)) > x) return static_cast<int>(i) - 1;
    }
    return static_cast<int>(tb.text.size());
}

struct Pos {
    int run = -1;
    int ch = 0;
};

// Nearest position to a point: the closest line vertically, then the closest
// character on it. A click in the margin of a paragraph therefore snaps into the
// paragraph, which is what a browser does.
Pos pos_at(const std::vector<Run>& runs, float x, float y) {
    Pos best;
    float best_score = 0;
    for (size_t i = 0; i < runs.size(); ++i) {
        const Run& r = runs[i];
        const float dy = (y < r.y0) ? (r.y0 - y) : (y > r.y1 ? y - r.y1 : 0.0f);
        const float dx = (x < r.x0) ? 0.0f : 0.0f;
        const float score = dy * 1000.0f + dx;
        if (best.run < 0 || score < best_score) {
            best.run = static_cast<int>(i);
            best.ch = char_at(*r.tb, x);
            best_score = score;
        }
    }
    return best;
}

}  // namespace

void set_selection_points(float ax, float ay, float bx, float by) {
    g_selection.active = true;
    g_selection.ax = ax;
    g_selection.ay = ay;
    g_selection.bx = bx;
    g_selection.by = by;
}

void clear_selection() {
    g_selection = Selection{};
}

const Selection& current_selection() { return g_selection; }

std::string selection_text(const Layout& layout) {
    if (!g_selection.active) return {};
    std::vector<Run> runs;
    collect_runs(layout.root, runs);
    if (runs.empty()) return {};
    Pos a = pos_at(runs, g_selection.ax, g_selection.ay);
    Pos b = pos_at(runs, g_selection.bx, g_selection.by);
    if (a.run < 0 || b.run < 0) return {};
    if (b.run < a.run || (b.run == a.run && b.ch < a.ch)) std::swap(a, b);

    std::string out;
    for (int i = a.run; i <= b.run && i < static_cast<int>(runs.size()); ++i) {
        const Run& r = runs[static_cast<size_t>(i)];
        const int from = (i == a.run) ? a.ch : 0;
        const int to = (i == b.run) ? b.ch : static_cast<int>(r.tb->text.size());
        if (to > from) out += r.tb->text.substr(static_cast<size_t>(from),
                                                static_cast<size_t>(to - from));
        // A line break between runs on different lines, not between runs that
        // continue the same line (inline spans).
        const bool more = i < b.run;
        if (more) {
            const Run& next = runs[static_cast<size_t>(i + 1)];
            if (std::fabs(next.y0 - r.y0) > 1.0f) out += '\n';
            else out += ' ';
        }
    }
    return out;
}

void publish_selection(Node* doc, const Layout& layout) {
    if (!doc) return;
    const std::string text = selection_text(layout);
    for (auto& kv : doc->attrs) {
        if (kv.first == "data-nw-selection") {
            kv.second = text;
            return;
        }
    }
    doc->attrs.emplace_back("data-nw-selection", text);
}

void paint_selection(cairo_t* cr, const Layout& layout, float /*scroll_y*/, float /*scale*/) {
    if (!g_selection.active) return;
    std::vector<Run> runs;
    collect_runs(layout.root, runs);
    if (runs.empty()) return;
    Pos a = pos_at(runs, g_selection.ax, g_selection.ay);
    Pos b = pos_at(runs, g_selection.bx, g_selection.by);
    if (a.run < 0 || b.run < 0) return;
    if (b.run < a.run || (b.run == a.run && b.ch < a.ch)) std::swap(a, b);
    if (a.run == b.run && a.ch == b.ch) return;   // caret, nothing to paint

    cairo_save(cr);
    cairo_set_source_rgba(cr, 51 / 255.0, 151 / 255.0, 253 / 255.0, 0.32);
    for (int i = a.run; i <= b.run && i < static_cast<int>(runs.size()); ++i) {
        const Run& r = runs[static_cast<size_t>(i)];
        const int from = (i == a.run) ? a.ch : 0;
        const int to = (i == b.run) ? b.ch : static_cast<int>(r.tb->text.size());
        if (to <= from) continue;
        const float x0 = r.tb->x + prefix_width(*r.tb, from);
        const float x1 = r.tb->x + prefix_width(*r.tb, to);
        cairo_rectangle(cr, x0, r.y0, std::max(1.0f, x1 - x0), (r.y1 - r.y0));
        cairo_fill(cr);
    }
    cairo_restore(cr);
}

}  // namespace nordwind
