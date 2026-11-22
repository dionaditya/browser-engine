#include "layout.h"

#include <chrono>
#include "text.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cctype>
#include <string>
#include <vector>

namespace nordwind {

long g_measure_hits = 0, g_measure_misses = 0;
long g_layout_calls = 0;
long g_intrinsic_calls = 0;
double g_t_emit = 0, g_t_inline = 0, g_t_pieces = 0, g_t_collect = 0;
double g_t_font = 0, g_t_shape = 0, g_t_measure = 0, g_t_atom = 0, g_t_split = 0;
// Inline atoms already laid out during this layout pass, with the width they
// were laid out at. Line breaking asks for the same atom once per piece pass.
std::unordered_map<const Box*, std::pair<float, std::pair<float, float>>> g_atom_cache;

// Defined in layout_block.cpp; anonymous inline boxes need to be laid out at
// their intrinsic size while a line is being broken.
void layout_block_public(Box* box, float x, float y, float width);

// P5: real advances from HarfBuzz shaping (the P4 estimate is gone).
float measure_text_width_family(const std::string& text, float font_size, bool bold,
                                const std::string& family) {
    const auto t_measure0 = std::chrono::steady_clock::now();
    struct MeasureTimer {
        std::chrono::steady_clock::time_point t;
        ~MeasureTimer() {
            g_t_measure +=
                std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        }
    } measure_timer{t_measure0};
    // Line breaking asks for the same word width over and over (once per line it
    // could fit on, plus intrinsic-size passes). Shaping every time made a
    // text-heavy Wikipedia article take 33 s to lay out; the width of a string at
    // a given face is deterministic, so memoise it.
    struct Key {
        std::string text, family;
        float size;
        bool bold;
        bool operator==(const Key& o) const {
            return size == o.size && bold == o.bold && family == o.family && text == o.text;
        }
    };
    struct KeyHash {
        size_t operator()(const Key& k) const {
            size_t h = std::hash<std::string>{}(k.text);
            h ^= std::hash<std::string>{}(k.family) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= std::hash<float>{}(k.size) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= static_cast<size_t>(k.bold) * 0x9e3779b97f4a7c15ull;
            return h;
        }
    };
    static std::unordered_map<Key, float, KeyHash> cache;
    const Key key{text, family, font_size, bold};
    auto it = cache.find(key);
    if (it != cache.end()) { ++g_measure_hits; return it->second; }
    ++g_measure_misses;
    const auto t_font0 = std::chrono::steady_clock::now();
    Font* font = load_font_for_text(family, font_size, bold, text);
    g_t_font += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_font0).count();
    float w = 0;
    if (!font) {
        w = static_cast<float>(text.size()) * font_size * 0.55f;
    } else {
        const auto t_shape0 = std::chrono::steady_clock::now();
        for (const Glyph& g : shape_text(*font, text)) w += g.advance;
        g_t_shape += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_shape0).count();
    }
    if (cache.size() < 200000) cache.emplace(key, w);
    return w;
}

float measure_text_width(const std::string& text, float font_size, bool bold) {
    return measure_text_width_family(text, font_size, bold, "serif");
}

namespace {

struct Run {
    const Box* atom = nullptr;   // inline-level box that occupies the line as-is
    float atom_w = 0, atom_h = 0;
    std::string text;
    // Whitespace that collapsed() drops at the edges of a text node still
    // separates it from its neighbours ("our contributors</a>." vs
    // "plugins.</a> Learn more").
    bool space_before_text = false;
    bool space_after_text = false;
    float font_size = 16;
    float line_height = 20;
    bool bold = false;
    bool br = false;             // <br>: force a line break after this run
    bool literal = false;        // white-space: pre — spaces are content
    std::string color = "black";
    std::string family = "serif";
};

struct Piece {
    const Box* atom = nullptr;
    float atom_w = 0, atom_h = 0;
    std::string text;
    bool space_before = false;
    bool br = false;
    bool literal = false;        // unbreakable at spaces (pre content)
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

// Inline-level boxes that occupy the line as a single opaque rectangle: icons,
// images and inline-blocks. Plain inlines (even with a background or border)
// keep flowing their text so line breaking and baselines stay unchanged.
bool is_atomic_inline(const Box& c) {
    const std::string& d = c.style.display;
    if (d == "inline-block" || d == "inline-flex" || d == "inline-grid" || d == "inline-table") return true;
    if (!c.image_url.empty()) return true;
    if (c.node && c.node->type == NodeType::Element) {
        const std::string& t = c.node->tag;
        if (t == "img" || t == "svg" || t == "canvas" || t == "video" || t == "input" ||
            t == "button" || t == "select" || t == "textarea" || t == "iframe" || t == "object")
            return true;
    }
    return false;
}

void collect_runs(const Box& box, std::vector<Run>& runs) {
    for (const Box* child : box.children) {
        // Out-of-flow inlines are positioned against their containing block,
        // never inside the line box (`.visually-hidden` spans).
        if (child->style.position == "absolute" || child->style.position == "fixed") continue;
        if (child->kind == BoxKind::Text) {
            Run r;
            const std::string raw = child->node ? child->node->text : std::string();
            // `white-space: pre*` keeps the source spacing (code blocks, ASCII
            // art); `pre-line` collapses spaces but keeps newlines.
            std::string ws = child->style.white_space;
            for (char& ch : ws) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            const bool pre = ws == "pre" || ws == "pre-wrap" || ws == "break-spaces";
            const bool pre_line = ws == "pre-line";
            r.literal = pre;
            r.text = (pre || pre_line) ? raw : collapse(raw);
            if (!raw.empty()) {
                r.space_before_text = is_space(raw.front());
                r.space_after_text = is_space(raw.back());
            }
            if (r.text.empty()) {
                if (r.space_after_text || r.space_before_text) runs.push_back(std::move(r));
                continue;
            }
            r.font_size = css_px(child->style.font_size, 16);
            r.bold = child->style.font_weight == "bold" || child->style.font_weight == "700";
            r.color = child->style.color;
            r.family = child->style.font_family;
            // `line-height` arrives either as px or as a bare multiplier
            // (Bootstrap's `--bs-body-line-height: 1.5` is unitless); a
            // multiplier is relative to this run's own font-size.
            const std::string lh_raw = child->style.line_height;
            float lh = 0;
            {
                bool numeric = !lh_raw.empty();
                int dots = 0;
                for (char c : lh_raw) {
                    if (c == '.') { if (++dots > 1) numeric = false; }
                    else if (!std::isdigit(static_cast<unsigned char>(c)) && c != '-' && c != '+') numeric = false;
                }
                if (numeric) lh = static_cast<float>(std::atof(lh_raw.c_str())) * r.font_size;
                else {
                    std::string lc = lh_raw;
                    lc.erase(0, lc.find_first_not_of(" \t\n"));
                    lc.erase(lc.find_last_not_of(" \t\n") + 1);
                    for (char& c : lc) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
                    if (lc != "normal") lh = css_px(lh_raw, 0);
                }
            }
            r.line_height = lh > 0 ? lh : r.font_size * normal_line_height_ratio(r.family, r.bold);
            runs.push_back(std::move(r));
        } else if (child->node && child->node->type == NodeType::Element &&
                   child->node->tag == "br") {
            Run r;
            r.br = true;
            runs.push_back(std::move(r));
        } else if (is_atomic_inline(*child)) {
            Run r;
            r.atom = child;
            runs.push_back(std::move(r));
        } else {
            collect_runs(*child, runs);
        }
    }
}

void split_pieces(const std::vector<Run>& runs, std::vector<Piece>& pieces) {
    bool space_before = false;
    for (const Run& r : runs) {
        if (r.space_before_text) space_before = true;
        if (r.br) {
            Piece p;
            p.br = true;
            pieces.push_back(std::move(p));
            space_before = false;
            continue;
        }
        if (r.atom) {
            Piece p;
            p.atom = r.atom;
            p.space_before = space_before;
            pieces.push_back(std::move(p));
            space_before = false;
            continue;
        }
        if (r.literal || r.text.find('\n') != std::string::npos) {
            // A `pre` run is content verbatim: newlines are forced breaks and
            // spaces inside the line are not break opportunities.
            std::string line;
            auto flush = [&](bool br) {
                if (!line.empty() || br) {
                    Piece p;
                    p.text = line;
                    p.br = br;
                    p.literal = r.literal;
                    p.space_before = space_before;
                    p.font_size = r.font_size;
                    p.line_height = r.line_height;
                    p.bold = r.bold;
                    p.color = r.color;
                    p.family = r.family;
                    pieces.push_back(std::move(p));
                    space_before = false;
                }
                line.clear();
            };
            for (char c : r.text) {
                if (c == '\n') flush(true);
                else line.push_back(c);
            }
            flush(false);
            space_before = r.space_after_text;
            continue;
        }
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
            p.space_before = space_before;
            p.font_size = r.font_size;
            p.line_height = r.line_height;
            p.bold = r.bold;
            p.color = r.color;
            p.family = r.family;
            pieces.push_back(std::move(p));
        }
        space_before = r.space_after_text;
    }
}

// Emits one TextBox per same-style span of a finished line.
void emit_line(Box& box, const std::vector<Piece>& line, float x, float y, float& out_height) {
    const auto t0 = std::chrono::steady_clock::now();
    struct Add {
        std::chrono::steady_clock::time_point t;
        ~Add() {
            g_t_emit += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        }
    } add{t0};
    float max_lh = 0;
    for (const Piece& p : line) max_lh = std::max(max_lh, p.line_height);
    if (max_lh == 0) max_lh = 16 * 1.164f;

    float cursor = x;
    size_t i = 0;
    while (i < line.size()) {
        if (line[i].atom) {
            if (line[i].space_before && cursor > x)
                cursor += measure_text_width_family(" ", line[i].font_size, false, line[i].family);
            Box* a = const_cast<Box*>(line[i].atom);
            const float ah = line[i].atom_h;
            const float ay = y + std::max(0.0f, max_lh - ah);
            layout_block_public(a, cursor, ay, line[i].atom_w);
            cursor += line[i].atom_w;
            ++i;
            continue;
        }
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
        if (line[i].space_before && i > 0) {
            // A style change (e.g. text followed by a link) starts a new
            // text box; the collapsing space between them still has to be
            // advanced on the line, or "plugins." + "Learn more" butt up.
            cursor += measure_text_width_family(" ", line[i].font_size, line[i].bold, line[i].family);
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
        if (Font* face = load_font_for_text(family, fs, bold, text)) tb.glyphs = shape_text(*face, text);
        box.textboxes.push_back(std::move(tb));
        cursor += box.textboxes.back().advance;
        i = j;
    }
    out_height = max_lh;
}

}  // namespace

void clear_atom_layout_cache() { g_atom_cache.clear(); }

float layout_inline(Box& box, float x, float start_y, float width) {
    const auto t_inline0 = std::chrono::steady_clock::now();
    struct AddInline {
        std::chrono::steady_clock::time_point t;
        ~AddInline() {
            g_t_inline += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
        }
    } add_inline{t_inline0};
    // Layout runs more than once per box (an intrinsic pass to measure, then the
    // final pass). Text boxes are the painted output of one pass, so start from
    // empty: appending left stale glyphs from the measure pass on the page,
    // which is what made headings look doubled and "skewed".
    box.textboxes.clear();
    std::vector<Run> runs;
    const auto t_collect0 = std::chrono::steady_clock::now();
    collect_runs(box, runs);
    g_t_collect += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_collect0).count();
    std::vector<Piece> pieces;
    const auto t_split0 = std::chrono::steady_clock::now();
    split_pieces(runs, pieces);
    g_t_split += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_split0).count();

    const auto align_offset = [&](float line_w) {
        if (box.style.text_align == "center") return std::max(0.0f, (width - line_w) / 2.0f);
        if (box.style.text_align == "right") return std::max(0.0f, width - line_w);
        return 0.0f;
    };

    // Inline-level boxes are opaque: lay them out once at their intrinsic size
    // so line breaking can use their real width/height.
    const auto t_atom0 = std::chrono::steady_clock::now();
    for (Piece& p : pieces) {
        if (!p.atom) continue;
        Box* a = const_cast<Box*>(p.atom);
        const auto t_one = std::chrono::steady_clock::now();
        auto cached = g_atom_cache.find(a);
        if (cached != g_atom_cache.end() && cached->second.first == width) {
            p.atom_w = cached->second.second.first;
            p.atom_h = cached->second.second.second;
        } else {
            layout_block_public(a, x, start_y, width);
            p.atom_w = a->width;
            p.atom_h = a->height;
            g_atom_cache[a] = {width, {a->width, a->height}};
        }
        p.line_height = std::max(p.line_height, p.atom_h);
        if (std::getenv("NW_DEBUG_ATOMS")) {
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t_one).count();
            if (ms > 20.0)
                std::fprintf(stderr, "[atom] %.1fms tag=%s cls=%.50s children=%zu\n", ms,
                             a->node ? a->node->tag.c_str() : "-",
                             a->node ? a->node->get_attr("class").c_str() : "-",
                             a->children.size());
        }
    }
    g_t_atom += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_atom0).count();

    // `white-space: nowrap|pre` never wraps: every piece goes on one line and
    // the line box is allowed to exceed the content width (which is what
    // `text-overflow: ellipsis` then truncates).
    std::string ws = box.style.white_space;
    for (char& c : ws) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    std::string tw = box.style.text_wrap;
    for (char& c : tw) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    const bool nowrap = ws.find("nowrap") != std::string::npos || ws == "pre" ||
                        tw.find("nowrap") != std::string::npos;

    // `text-wrap: balance` lays the block out on the same number of lines, but
    // evens them out: per hard-break segment, choose the break points that
    // minimise the *widest* line (a small DP over piece ranges). Words are
    // measured once up front — shaping inside the DP made a single balanced
    // paragraph cost seconds on a 4000-rule page.
    std::vector<size_t> plan;   // exclusive end piece index per line
    // `balance` re-breaks the block; `pretty` only avoids a lone word on the
    // last line, which the greedy breaker usually already does (re-breaking
    // every paragraph is pure cost).
    if (!nowrap && width > 0 && tw.find("balance") != std::string::npos && !pieces.empty()) {
        const size_t P0 = pieces.size();
        std::vector<float> pw(P0, 0.0f), sp(P0, 0.0f);
        for (size_t i = 0; i < P0; ++i) {
            const Piece& p = pieces[i];
            pw[i] = p.atom ? p.atom_w
                           : measure_text_width_family(p.text, p.font_size, p.bold, p.family);
            sp[i] = p.space_before
                        ? measure_text_width_family(" ", p.font_size, p.bold, p.family)
                        : 0.0f;
        }
        auto span_w = [&](size_t i, size_t j) {
            float w = 0;
            for (size_t k = i; k < j; ++k) w += pw[k] + (k > i ? sp[k] : 0.0f);
            return w;
        };
        auto greedy_ends = [&](size_t i, size_t j, std::vector<size_t>& out) {
            float w = 0;
            for (size_t k = i; k < j; ++k) {
                const float add = pw[k] + (k > i ? sp[k] : 0.0f);
                if (k > i && w + add > width) {
                    out.push_back(k);
                    w = pw[k];
                    continue;
                }
                w += add;
            }
            out.push_back(j);
        };
        size_t seg_begin = 0;
        for (size_t k = 0; k <= P0; ++k) {
            if (k < P0 && !pieces[k].br) continue;
            const size_t seg_end = k;
            std::vector<size_t> greedy;
            if (seg_end > seg_begin) greedy_ends(seg_begin, seg_end, greedy);
            const int n = static_cast<int>(greedy.size());
            if (n < 2 || n > 6) {
                for (size_t e : greedy) plan.push_back(e);
            } else {
                // Minimax DP, incremental in the line width: for each start
                // piece walk the end forward and stop as soon as the line
                // exceeds the available width (only a single over-long word may
                // overflow). Pure arithmetic over the pre-measured widths.
                const float INF = 1e9f;
                const size_t P = seg_end, S = seg_begin;
                std::vector<std::vector<float>> f(static_cast<size_t>(n) + 1,
                                                  std::vector<float>(P + 1, INF));
                std::vector<std::vector<size_t>> nxt(static_cast<size_t>(n) + 1,
                                                     std::vector<size_t>(P + 1, P));
                f[0][P] = 0;
                for (int k2 = 1; k2 <= n; ++k2) {
                    for (size_t p2 = S; p2 < P; ++p2) {
                        float line_w = 0;
                        for (size_t q = p2 + 1; q <= P; ++q) {
                            line_w += pw[q - 1] + (q > p2 + 1 ? sp[q - 1] : 0.0f);
                            if (line_w > width && q > p2 + 1) break;
                            const float rest = f[static_cast<size_t>(k2) - 1][q];
                            if (rest >= INF) continue;
                            const float cand = std::max(line_w, rest);
                            if (cand < f[static_cast<size_t>(k2)][p2]) {
                                f[static_cast<size_t>(k2)][p2] = cand;
                                nxt[static_cast<size_t>(k2)][p2] = q;
                            }
                        }
                    }
                }
                if (f[static_cast<size_t>(n)][S] < INF) {
                    size_t p2 = S;
                    for (int k2 = n; k2 > 0; --k2) {
                        const size_t q = nxt[static_cast<size_t>(k2)][p2];
                        plan.push_back(q);
                        p2 = q;
                    }
                } else {
                    for (size_t e : greedy) plan.push_back(e);
                }
            }
            seg_begin = k + 1;
        }
    }

    float y = start_y;
    float total = 0;
    std::vector<Piece> line;
    float line_width = 0;
    size_t plan_idx = 0;
    auto forced_break_here = [&](size_t idx) {
        return plan_idx < plan.size() && plan[plan_idx] == idx && !line.empty();
    };
    auto emit_break = [&] {
        float h = 0;
        emit_line(box, line, x + align_offset(line_width), y, h);
        y += h;
        total += h;
        line.clear();
        line_width = 0;
        ++plan_idx;
    };

    for (size_t idx = 0; idx < pieces.size(); ++idx) {
        const Piece& p = pieces[idx];
        if (forced_break_here(idx)) emit_break();
        if (p.br) {
            // `<br>` ends the line box; on an empty line it still advances one
            // line (the hero's "Learn more on the blog." link starts a new one
            // instead of butting up against "…JavaScript plugins.").
            float h = 0;
            if (line.empty()) h = 16 * 1.164f;
            else emit_line(box, line, x + align_offset(line_width), y, h);
            y += h;
            total += h;
            line.clear();
            line_width = 0;
            continue;
        }
        if (p.atom) {
            const float space_w0 = (line.empty() || !p.space_before)
                                       ? 0.0f
                                       : measure_text_width_family(" ", p.font_size, p.bold, p.family);
            if (!nowrap && !line.empty() && line_width + space_w0 + p.atom_w > width) {
                float h = 0;
                emit_line(box, line, x + align_offset(line_width), y, h);
                y += h;
                total += h;
                line.clear();
                line_width = 0;
            }
            Piece q = p;
            q.space_before = !line.empty() && p.space_before;
            if (!line.empty() && q.space_before) line_width += space_w0;
            line_width += p.atom_w;
            line.push_back(std::move(q));
            continue;
        }
        const float word_w = measure_text_width_family(p.text, p.font_size, p.bold, p.family);
        const float space_w = (line.empty() || !p.space_before)
                                  ? 0.0f
                                  : measure_text_width_family(" ", p.font_size, p.bold, p.family);
        const bool overflows = !nowrap && !line.empty() && line_width + space_w + word_w > width;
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

    // text-overflow: ellipsis — only meaningful on a single line that is
    // clipped horizontally. Trim the last text run until "…" fits.
    const std::string to = [&] {
        std::string v = box.style.text_overflow;
        for (char& c : v) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return v;
    }();
    auto clips_h = [&](std::string v) {
        return v.find("hidden") != std::string::npos || v.find("clip") != std::string::npos;
    };
    if (nowrap && to == "ellipsis" && (clips_h(box.style.overflow_x) || clips_h(box.style.overflow_y)) &&
        width > 0) {
        // Work on the run that crosses the right edge.
        for (auto it = box.textboxes.rbegin(); it != box.textboxes.rend(); ++it) {
            TextBox& tb = *it;
            const float avail = width - (tb.x - x);
            if (avail <= 0) {
                tb.text.clear();
                tb.advance = 0;
                continue;
            }
            if (tb.advance <= avail) break;
            std::string text = tb.text;
            const std::string ell = "\xe2\x80\xa6";
            while (!text.empty() &&
                   measure_text_width_family(text + ell, tb.font_size, tb.bold, tb.family) > avail)
                text.pop_back();
            while (!text.empty() && text.back() == ' ') text.pop_back();
            tb.text = text + ell;
            tb.advance = measure_text_width_family(tb.text, tb.font_size, tb.bold, tb.family);
            break;
        }
    }
    return total;
}

}  // namespace nordwind
