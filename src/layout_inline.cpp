#include "layout.h"
#include "text.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <string>
#include <vector>

namespace nordwind {

// P5: real advances from HarfBuzz shaping (the P4 estimate is gone).
float measure_text_width_family(const std::string& text, float font_size, bool bold,
                                const std::string& family) {
    Font* font = load_font_for(family, font_size, bold);
    if (!font) return static_cast<float>(text.size()) * font_size * 0.55f;
    float w = 0;
    for (const Glyph& g : shape_text(*font, text)) w += g.advance;
    return w;
}

float measure_text_width(const std::string& text, float font_size, bool bold) {
    return measure_text_width_family(text, font_size, bold, "serif");
}

namespace {

struct Run {
    std::string text;
    float font_size = 16;
    float line_height = 20;
    bool bold = false;
    std::string color = "black";
    std::string family = "serif";
};

struct Piece {
    std::string text;
    bool space_before = false;
    float font_size = 16;
    float line_height = 20;
    bool bold = false;
    std::string color = "black";
    std::string family = "serif";
};

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

std::string collapse(const std::string& s) {
    std::string out;
    bool pending = false;
    for (char c : s) {
        if (is_space(c)) {
            pending = !out.empty();
            continue;
        }
        if (pending) out.push_back(' ');
        pending = false;
        out.push_back(c);
    }
    return out;
}

void collect_runs(const Box& box, std::vector<Run>& runs) {
    for (const Box* child : box.children) {
        if (child->kind == BoxKind::Text) {
            Run r;
            const std::string raw = child->node ? child->node->text : std::string();
            r.text = collapse(raw);
            if (r.text.empty()) continue;
            r.font_size = css_px(child->style.font_size, 16);
            r.bold = child->style.font_weight == "bold" || child->style.font_weight == "700";
            r.color = child->style.color;
            r.family = child->style.font_family;
            // `line-height` is already resolved to px by the cascade; `normal`
            // falls back to the face's own metric ratio, like a browser.
            const float lh = css_px(child->style.line_height, 0);
            r.line_height = lh > 0 ? lh : r.font_size * normal_line_height_ratio(r.family, r.bold);
            runs.push_back(std::move(r));
        } else {
            collect_runs(*child, runs);
        }
    }
}

void split_pieces(const std::vector<Run>& runs, std::vector<Piece>& pieces) {
    bool space_before = false;
    for (const Run& r : runs) {
        std::string word;
        for (char c : r.text) {
            if (is_space(c)) {
                if (!word.empty()) {
                    Piece p;
                    p.text = word;
                    p.space_before = space_before;
                    p.font_size = r.font_size;
                    p.line_height = r.line_height;
                    p.bold = r.bold;
                    p.color = r.color;
                    p.family = r.family;
                    pieces.push_back(std::move(p));
                    word.clear();
                }
                space_before = true;
            } else {
                word.push_back(c);
                // Browsers allow a soft break after a hyphen, so "parallax-ative"
                // is two breakable pieces rather than one unbreakable word.
                if (c == '-' && word.size() > 1) {
                    Piece p;
                    p.text = word;
                    p.space_before = space_before;
                    p.font_size = r.font_size;
                    p.line_height = r.line_height;
                    p.bold = r.bold;
                    p.color = r.color;
                    p.family = r.family;
                    p.space_before = space_before;
                    pieces.push_back(std::move(p));
                    word.clear();
                    space_before = false;
                }
            }
        }
        if (!word.empty()) {
            Piece p;
            p.text = word;
            p.space_before = space_before || !pieces.empty();
            p.font_size = r.font_size;
            p.line_height = r.line_height;
            p.bold = r.bold;
            p.color = r.color;
            p.family = r.family;
            pieces.push_back(std::move(p));
        }
        space_before = true;  // runs are separated by at least a space
    }
}

// Emits one TextBox per same-style span of a finished line.
void emit_line(Box& box, const std::vector<Piece>& line, float x, float y, float& out_height) {
    float max_lh = 0;
    for (const Piece& p : line) max_lh = std::max(max_lh, p.line_height);
    if (max_lh == 0) max_lh = 16 * 1.164f;

    float cursor = x;
    size_t i = 0;
    while (i < line.size()) {
        size_t j = i;
        std::string text;
        float fs = line[i].font_size;
        bool bold = line[i].bold;
        std::string color = line[i].color;
        std::string family = line[i].family;
        bool first = true;
        while (j < line.size() && line[j].font_size == fs && line[j].bold == bold &&
               line[j].color == color && line[j].family == family) {
            if (!first || (line[j].space_before && !text.empty())) text.push_back(' ');
            text += line[j].text;
            first = false;
            ++j;
        }
        if (line[i].space_before && !box.textboxes.empty() && cursor > x) {
            // leading space between segments
        }
        if (std::getenv("NW_LAYOUT_DEBUG")) {
            std::fprintf(stderr, "[textbox '%s' fs=%.2f lh=%.2f fam=%s]\n", text.substr(0, 20).c_str(),
                         fs, max_lh, family.c_str());
        }
        TextBox tb;
        tb.text = text;
        tb.x = cursor;
        tb.y = y;
        tb.max_x = cursor;
        tb.advance = measure_text_width_family(text, fs, bold, family);
        tb.family = family;
        tb.font_size = fs;
        tb.line_height = max_lh;
        tb.bold = bold;
        tb.color = color;
        box.textboxes.push_back(std::move(tb));
        cursor += box.textboxes.back().advance;
        i = j;
    }
    out_height = max_lh;
}

}  // namespace

float layout_inline(Box& box, float x, float start_y, float width) {
    std::vector<Run> runs;
    collect_runs(box, runs);
    std::vector<Piece> pieces;
    split_pieces(runs, pieces);

    const auto align_offset = [&](float line_w) {
        if (box.style.text_align == "center") return std::max(0.0f, (width - line_w) / 2.0f);
        if (box.style.text_align == "right") return std::max(0.0f, width - line_w);
        return 0.0f;
    };

    float y = start_y;
    float total = 0;
    std::vector<Piece> line;
    float line_width = 0;

    for (const Piece& p : pieces) {
        const float word_w = measure_text_width_family(p.text, p.font_size, p.bold, p.family);
        const float space_w = (line.empty() || !p.space_before)
                                  ? 0.0f
                                  : measure_text_width_family(" ", p.font_size, p.bold, p.family);
        const bool overflows = !line.empty() && line_width + space_w + word_w > width;
        if (overflows) {
            float h = 0;
            emit_line(box, line, x + align_offset(line_width), y, h);
            y += h;
            total += h;
            line.clear();
            line_width = 0;
        }
        Piece q = p;
        q.space_before = !line.empty() && p.space_before;
        if (!line.empty() && q.space_before) {
            line_width += measure_text_width_family(" ", p.font_size, p.bold, p.family);
        }
        line_width += word_w;
        line.push_back(std::move(q));
    }
    if (!line.empty()) {
        float h = 0;
        emit_line(box, line, x + align_offset(line_width), y, h);
        total += h;
    }
    return total;
}

}  // namespace nordwind
