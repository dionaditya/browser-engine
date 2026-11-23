#include "layout.h"

#include <chrono>

#include "image.h"
#include "page.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace nordwind {

float g_viewport_width = 1280.0f;
float g_viewport_height = 720.0f;

// Absolutely/fixed positioned boxes are taken out of flow and placed by
// place_absolutes() once the flow layout is known (bootstrap.com centres the
// docs search field that way).
// Inline elements that contain block-level boxes (the navbar brand <a> with a
// display:block logo) must not be wrapped in an anonymous block: they become
// ordinary block-level boxes so the parent can size them as a flow/flex item.
// Display-only lookup: `style_of()` builds a 60-field ComputedStyle (~20µs) and
// box construction asked for `display` a dozen times per node. One map find is
// enough for that question.
const std::string& display_of(const Node* n) {
    static const std::string kBlock = "block";
    if (!n || n->type != NodeType::Element) return kBlock;
    const auto it = n->computed_style.find("display");
    return it == n->computed_style.end() ? kBlock : it->second;
}

static bool has_block_child(const Node* n) {
    if (n->type != NodeType::Element) return false;
    for (auto& c : n->children) {
        if (c->type == NodeType::Comment || c->type == NodeType::Doctype) continue;
        // A text node is inline-level by definition; ComputedStyle's default
        // display is "block", so reading style_of() on text made every inline
        // element with text (<a>, <b>, <span>) look like it had a block child.
        // Those were then hoisted out of the anonymous line box, laid out as
        // blocks of height 0, and their text disappeared from the render.
        if (c->type != NodeType::Element) continue;
        const std::string& d = display_of(c.get());
        if (!d.empty() && d != "inline" && d != "none" && d != "contents") return true;
    }
    return false;
}

static bool is_abs_pos(const Box* b) {
    return b->style.position == "absolute" || b->style.position == "fixed";
}
static bool is_positioned(const Box* b) {
    return !b->style.position.empty() && b->style.position != "static";
}

// Minimal calc()/min()/max()/clamp() evaluator. Terms are lengths in px, so
// `calc(100vh - 4rem)` becomes a number the layout pass can use directly.
float calc_expr(const std::string& src, float basis, float fallback);

float calc_term(const std::string& raw, float basis, float fallback) {
    const std::string t = [&] {
        std::string s = raw;
        size_t a = s.find_first_not_of(" \t\n");
        size_t b = s.find_last_not_of(" \t\n");
        if (a == std::string::npos) return std::string();
        return s.substr(a, b - a + 1);
    }();
    if (t.empty()) return fallback;
    const std::string lt = [&] {
        std::string s = t;
        for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
        return s;
    }();
    if (lt.rfind("calc(", 0) == 0 || lt.rfind("min(", 0) == 0 || lt.rfind("max(", 0) == 0 ||
        lt.rfind("clamp(", 0) == 0) {
        const size_t open = lt.find('(');
        return calc_expr(t.substr(open + 1, t.size() - open - (t.back() == ')' ? 2 : 1)), basis, fallback);
    }
    if (!t.empty() && t.back() == '%') {
        char* end = nullptr;
        const double v = std::strtod(t.c_str(), &end);
        if (end != t.c_str()) return static_cast<float>(v * basis / 100.0);
        return fallback;
    }
    return css_px(t, fallback);
}

float calc_expr(const std::string& src, float basis, float fallback) {
    // Delegate to the shared CSS length evaluator (css_value.cpp) so calc(),
    // min/max/clamp and * / products behave exactly as they do during the
    // cascade. Percentages carry a basis here, so resolve them afterwards.
    if (src.find('%') == std::string::npos) {
        const Length l = parse_length("calc(" + src + ")", 16.0f, 16.0f);
        if (l.valid) return l.px;
        return fallback;
    }
    // Split on the outermost min()/max()/clamp() first.
    {
        std::string head;
        for (char c : src) {
            if (std::isspace(static_cast<unsigned char>(c))) break;
            head.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        }
        const bool is_fn = head == "min(" || head == "max(" || head == "clamp(";
        if (is_fn && !src.empty() && src.back() == ')') {
            const size_t open = src.find('(');
            std::vector<std::string> args;
            std::string cur;
            int depth = 0;
            for (size_t i = open + 1; i < src.size(); ++i) {
                const char c = src[i];
                if (c == '(') ++depth;
                if (c == ')') {
                    if (depth == 0 && i == src.size() - 1) { args.push_back(cur); break; }
                    --depth;
                }
                if (c == ',' && depth == 0) { args.push_back(cur); cur.clear(); continue; }
                cur.push_back(c);
            }
            std::vector<float> vals;
            for (auto& a : args) vals.push_back(calc_term(a, basis, fallback));
            if (vals.empty()) return fallback;
            if (head == "min(") { float m = vals[0]; for (float v : vals) m = std::min(m, v); return m; }
            if (head == "max(") { float m = vals[0]; for (float v : vals) m = std::max(m, v); return m; }
            if (vals.size() < 3) return fallback;
            return std::min(std::max(vals[1], vals[0]), vals[2]);
        }
    }

    // Otherwise: + - * / with * and / binding tighter.
    std::vector<float> nums;
    std::vector<char> ops;
    std::string cur;
    int depth = 0;
    auto flush = [&](char op) {
        nums.push_back(calc_term(cur, basis, fallback));
        ops.push_back(op);
        cur.clear();
    };
    char pending = 0;
    for (size_t i = 0; i < src.size(); ++i) {
        const char c = src[i];
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (depth == 0 && (c == '+' || c == '-' || c == '*' || c == '/')) {
            // A leading sign belongs to the number.
            if (cur.empty() && (c == '-' || c == '+') && nums.empty()) { cur.push_back(c); continue; }
            flush(c);
            continue;
        }
        cur.push_back(c);
    }
    flush(0);
    if (nums.empty()) return fallback;
    // Pass 1: * and /
    std::vector<float> n2{nums[0]};
    std::vector<char> o2;
    for (size_t i = 0; i < ops.size(); ++i) {
        const char op = ops[i];
        if (op == '*' || op == '/') {
            const float rhs = nums[i + 1];
            n2.back() = (op == '*') ? n2.back() * rhs : (rhs != 0 ? n2.back() / rhs : n2.back());
        } else {
            n2.push_back(nums[i + 1]);
            o2.push_back(op);
        }
    }
    float acc = n2[0];
    for (size_t i = 0; i < o2.size(); ++i) {
        if (o2[i] == '+') acc += n2[i + 1];
        else if (o2[i] == '-') acc -= n2[i + 1];
    }
    (void)pending;
    return acc;
}

// Absolute lengths in px. Font-relative units use the 16px initial font size
// (Bootstrap's `rem` spacing scale would otherwise collapse to 3px, not 48px).
float css_px(const std::string& value, float fallback) {
    if (value.empty()) return fallback;
    std::string head;
    for (char c : value) {
        if (std::isspace(static_cast<unsigned char>(c))) continue;
        head.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
        if (head.size() >= 6) break;
    }
    if (head.rfind("calc(", 0) == 0) {
        // Pass the *inner* expression: keeping the trailing ')' made the
        // second term of `calc(100vh - 92px)` disappear.
        const size_t open = value.find('(');
        const size_t close = value.rfind(')');
        if (open == std::string::npos || close == std::string::npos || close < open) return fallback;
        return calc_expr(value.substr(open + 1, close - open - 1), g_viewport_width, fallback);
    }
    char* end = nullptr;
    const double v = std::strtod(value.c_str(), &end);
    if (end == value.c_str()) return fallback;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    std::string unit(end);
    for (char& c : unit) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    if (unit.empty() || unit == "px") return static_cast<float>(v);
    if (unit == "%") return fallback;
    if (unit == "rem" || unit == "em") return static_cast<float>(v * 16.0);
    if (unit == "pt") return static_cast<float>(v * 4.0 / 3.0);
    if (unit == "pc") return static_cast<float>(v * 16.0);
    if (unit == "in") return static_cast<float>(v * 96.0);
    if (unit == "cm") return static_cast<float>(v * 96.0 / 2.54);
    if (unit == "mm") return static_cast<float>(v * 96.0 / 25.4);
    if (unit == "vw") return static_cast<float>(v * g_viewport_width / 100.0);
    if (unit == "vh") return static_cast<float>(v * g_viewport_height / 100.0);
    if (unit == "vmin") return static_cast<float>(v * std::min(g_viewport_width, g_viewport_height) / 100.0);
    if (unit == "vmax") return static_cast<float>(v * std::max(g_viewport_width, g_viewport_height) / 100.0);
    return static_cast<float>(v);
}

// Length with percentage support: `basis` is the reference size for % values.
float css_len(const std::string& value, float basis, float fallback) {
    if (value.empty()) return fallback;
    {
        // calc()/min()/max()/clamp() never start with a digit, so the strtod
        // below would reject the whole value and return the fallback — which is
        // how `height:calc(100vh - 5.75rem)` silently became `auto`.
        std::string head;
        for (char c : value) {
            if (std::isspace(static_cast<unsigned char>(c))) continue;
            head.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
            if (head.size() >= 6) break;
        }
        if (head.rfind("calc(", 0) == 0 || head.rfind("min(", 0) == 0 ||
            head.rfind("max(", 0) == 0 || head.rfind("clamp(", 0) == 0) {
            return css_px(value, fallback);
        }
    }
    char* end = nullptr;
    const double v = std::strtod(value.c_str(), &end);
    if (end == value.c_str()) return fallback;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end == '%') return static_cast<float>(v * basis / 100.0);
    return css_px(value, fallback);
}

namespace {

std::string ltrim_all(const std::string& s) {
    size_t a = s.find_first_not_of(" \t\n\r");
    return a == std::string::npos ? std::string() : s.substr(a);
}

std::string rtrim_all(const std::string& s) {
    size_t b = s.find_last_not_of(" \t\n\r");
    return b == std::string::npos ? std::string() : s.substr(0, b + 1);
}

std::string strip_ws(const std::string& s) { return rtrim_all(ltrim_all(s)); }

// ---- srcset --------------------------------------------------------------
// Picks the smallest candidate that still covers the viewport (dpr 1). Width
// descriptors (`400w`) compare against the viewport; density descriptors (`2x`)
// against 1x. A srcset that cannot be parsed falls back to `src`.
std::string pick_srcset(const std::string& src, const std::string& srcset, float viewport) {
    if (srcset.empty()) return src;
    struct Cand {
        std::string url;
        float w = -1;
        float x = -1;
    };
    std::vector<Cand> cands;
    size_t i = 0;
    while (i < srcset.size()) {
        size_t comma = srcset.find(',', i);
        std::string item = strip_ws(srcset.substr(i, comma == std::string::npos ? std::string::npos : comma - i));
        i = comma == std::string::npos ? srcset.size() : comma + 1;
        if (item.empty()) continue;
        std::string url, desc;
        const size_t sp = item.find_first_of(" \t");
        if (sp == std::string::npos) {
            url = item;
        } else {
            url = item.substr(0, sp);
            desc = strip_ws(item.substr(sp));
        }
        if (url.empty()) continue;
        Cand c;
        c.url = url;
        if (!desc.empty() && desc.back() == 'w') c.w = std::atof(desc.c_str());
        else if (!desc.empty() && desc.back() == 'x') c.x = std::atof(desc.c_str());
        cands.push_back(std::move(c));
    }
    if (cands.empty()) return src;
    const Cand* best = nullptr;
    for (const Cand& c : cands) {
        if (c.w > 0 && c.w >= viewport) {
            if (!best || best->w < 0 || c.w < best->w) best = &c;
        }
    }
    if (best) return best->url;
    for (const Cand& c : cands) {
        if (c.x > 0 && c.x >= 1.0f) {
            if (!best || (best->x < 0) || c.x < best->x) best = &c;
        }
    }
    if (best) return best->url;
    for (const Cand& c : cands) {
        if (c.w > 0 && (!best || best->w < c.w)) best = &c;
    }
    if (!best) best = &cands.back();
    return best->url;
}

// ---- aspect-ratio --------------------------------------------------------
// "16 / 9", "1.5", "auto 16/9". Returns w/h, 0 when not usable.
float parse_aspect_ratio(const std::string& v) {
    std::string s = strip_ws(v);
    if (s.empty() || s == "auto") return 0;
    const size_t auto_at = s.find("auto");
    if (auto_at != std::string::npos) s = strip_ws(s.substr(auto_at + 4));
    if (s.empty()) return 0;
    const size_t slash = s.find('/');
    if (slash == std::string::npos) {
        const float r = static_cast<float>(std::atof(s.c_str()));
        return r > 0 ? r : 0;
    }
    const float w = static_cast<float>(std::atof(strip_ws(s.substr(0, slash)).c_str()));
    const float h = static_cast<float>(std::atof(strip_ws(s.substr(slash + 1)).c_str()));
    return (w > 0 && h > 0) ? w / h : 0;
}

// ---- ::before/::after content --------------------------------------------
// Resolves a `content` value into text: quoted strings, attr(), counter(),
// counters(), open-quote/close-quote and "\A" line breaks.
std::string resolve_generated_content(const std::string& raw, const Node* node,
                                      const std::map<std::string, int>& counters) {
    std::string out;
    size_t i = 0;
    // CSS string escapes: hex code points (\A is a newline, \a0 a no-break
    // space, \201C a quote) plus the backslash-escaped punctuation forms.
    // Treating \a0 as a newline put Wikipedia's "·" separators on their own
    // lines.
    auto unquote = [](const std::string& q) {
        std::string s = q;
        if (s.size() >= 2 && (s.front() == '"' || s.front() == '\'') && s.back() == s.front())
            s = s.substr(1, s.size() - 2);
        std::string r;
        for (size_t k = 0; k < s.size(); ++k) {
            if (s[k] != '\\' || k + 1 >= s.size()) {
                r.push_back(s[k]);
                continue;
            }
            size_t j = k + 1;
            std::string hex;
            while (j < s.size() && hex.size() < 6 &&
                   std::isxdigit(static_cast<unsigned char>(s[j])))
                hex.push_back(s[j++]);
            if (!hex.empty()) {
                const unsigned long cp = std::strtoul(hex.c_str(), nullptr, 16);
                if (cp == 0x0A) {
                    r.push_back('\n');
                } else if (cp < 0x80) {
                    r.push_back(static_cast<char>(cp));
                } else if (cp < 0x800) {
                    r.push_back(static_cast<char>(0xC0 | (cp >> 6)));
                    r.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                } else {
                    r.push_back(static_cast<char>(0xE0 | (cp >> 12)));
                    r.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
                    r.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
                }
                // A single space terminates the escape.
                if (j < s.size() && s[j] == ' ') ++j;
                k = j - 1;
                continue;
            }
            r.push_back(s[j]);
            k = j;
        }
        return r;
    };
    while (i < raw.size()) {
        const char c = raw[i];
        if (std::isspace(static_cast<unsigned char>(c))) { ++i; continue; }
        if (c == '"' || c == '\'') {
            const size_t close = raw.find(c, i + 1);
            out += unquote(raw.substr(i, close == std::string::npos ? std::string::npos : close - i + 1));
            i = close == std::string::npos ? raw.size() : close + 1;
            continue;
        }
        if (c == '/') {  // a stray separator
            ++i;
            continue;
        }
        std::string word;
        while (i < raw.size() && !std::isspace(static_cast<unsigned char>(raw[i]))) word.push_back(raw[i++]);
        const size_t open = word.find('(');
        if (open != std::string::npos) {
            std::string fn = word.substr(0, open);
            for (char& ch : fn) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
            // The argument may contain spaces, and `word` already stopped at
            // one — rescan from the '(' with balanced parens, or the rest of
            // the content is silently dropped.
            const size_t paren = i - word.size() + open;
            int depth = 0;
            size_t close = paren;
            for (; close < raw.size(); ++close) {
                if (raw[close] == '(') ++depth;
                else if (raw[close] == ')') {
                    if (--depth == 0) break;
                }
            }
            std::string arg = raw.substr(paren + 1,
                                         close == std::string::npos ? std::string::npos : close - paren - 1);
            i = close >= raw.size() ? raw.size() : close + 1;
            arg = strip_ws(arg);
            if (fn == "attr" && node) {
                out += node->get_attr(strip_ws(arg));
            } else if (fn == "counter" || fn == "counters") {
                std::string name = arg;
                const size_t comma = arg.find(',');
                if (comma != std::string::npos) name = strip_ws(arg.substr(0, comma));
                name = strip_ws(name);
                auto it = counters.find(name);
                out += std::to_string(it == counters.end() ? 0 : it->second);
            } else if (fn == "var") {
                // unresolvable here (custom properties are on the element)
                out += node && node->custom_props.count(strip_ws(arg)) ? node->custom_props.at(strip_ws(arg)) : "";
            }
            continue;
        }
        std::string lt = word;
        for (char& ch : lt) ch = static_cast<char>(std::tolower(static_cast<unsigned char>(ch)));
        if (lt == "open-quote") out += "\xe2\x80\x9c";
        else if (lt == "close-quote") out += "\xe2\x80\x9d";
        else if (lt == "none" || lt == "normal") return std::string();
        // bare identifiers are ignored (content: none / normal / etc.)
    }
    return out;
}

bool is_inline_level(const Node* n) {
    if (n->type == NodeType::Text) return true;
    if (n->type != NodeType::Element) return false;
    const std::string& d = display_of(n);
    return d == "inline" || d == "inline-block";
}

bool is_blank_text(const Node* n) {
    if (n->type != NodeType::Text) return false;
    for (char c : n->text) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f') return false;
    }
    return true;
}

// counter-reset / counter-increment, applied in document order. Only integer
// counters: `counter(x, upper-roman)` renders as a number, which is honest
// about the scope.
void apply_counters_from(Layout& layout, const StyleMap& decls) {
    auto get = [&](const char* key) {
        auto it = decls.find(key);
        return it == decls.end() ? std::string() : it->second;
    };
    auto tokens = [](const std::string& s) {
        std::vector<std::string> out;
        std::string cur;
        for (char c : s) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) out.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) out.push_back(cur);
        return out;
    };
    const std::string reset = get("counter-reset");
    if (!reset.empty() && reset != "none") {
        const std::vector<std::string> t = tokens(reset);
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == "none") continue;
            int value = 0;
            if (i + 1 < t.size() && (std::isdigit(static_cast<unsigned char>(t[i + 1][0])) || t[i + 1][0] == '-')) {
                value = std::atoi(t[i + 1].c_str());
                ++i;
            }
            layout.counters[t[i]] = value;
        }
    }
    const std::string inc = get("counter-increment");
    if (!inc.empty() && inc != "none") {
        const std::vector<std::string> t = tokens(inc);
        for (size_t i = 0; i < t.size(); ++i) {
            if (t[i] == "none") continue;
            int value = 1;
            if (i + 1 < t.size() && (std::isdigit(static_cast<unsigned char>(t[i + 1][0])) || t[i + 1][0] == '-')) {
                value = std::atoi(t[i + 1].c_str());
                ++i;
            }
            layout.counters[t[i]] += value;
        }
    }
}

void apply_counters(Layout& layout, const Node* node) {
    apply_counters_from(layout, node->computed_style);
}

// Builds the `::before`/`::after` generated box. Only elements whose content is
// inline (the anonymous wrapper, or an inline element itself) get one — a
// generated inline box in a block container of mixed children would need a new
// wrapper, and those cases are markers, not content.
void add_generated_content(Layout& layout, Box* box, const Node* node, const std::string& which) {
    auto it = node->pseudo_styles.find(which);
    if (it == node->pseudo_styles.end()) return;
    auto cit = it->second.find("content");
    if (cit == it->second.end()) return;
    // `counter-increment` lives on the pseudo rule, so it has to run here.
    apply_counters_from(layout, it->second);
    const std::string text = resolve_generated_content(cit->second, node, layout.counters);
    if (text.empty()) return;
    Box* target = nullptr;
    if (box->kind == BoxKind::Inline) target = box;
    else if (box->children.size() == 1 && box->children[0]->kind == BoxKind::Anonymous)
        target = box->children[0];
    else if (box->children.empty()) {
        Box* anon = layout.alloc();
        anon->kind = BoxKind::Anonymous;
        anon->style = box->style;
        anon->style.background = "transparent";
        anon->style.background_image.clear();
        anon->style.display = "block";
        anon->style.width = anon->style.height = "auto";
        anon->style.margin_top = anon->style.margin_bottom = "0";
        anon->style.margin_left = anon->style.margin_right = "0";
        anon->style.padding_top = anon->style.padding_bottom = "0";
        anon->style.padding_left = anon->style.padding_right = "0";
        anon->style.border_width = "0";
        anon->style.position = "static";
        box->children.push_back(anon);
        target = anon;
    } else {
        return;
    }
    Node* sn = layout.alloc_node();
    sn->type = NodeType::Text;
    sn->text = text;
    sn->parent = const_cast<Node*>(node);
    Box* tb = layout.alloc();
    tb->kind = BoxKind::Text;
    tb->node = sn;
    tb->style = box->style;
    // Visual properties from the pseudo rule; the box keeps the element's
    // inherited text properties otherwise.
    for (const auto& kv : it->second) {
        const std::string& k = kv.first;
        const std::string& v = kv.second;
        if (k == "color") tb->style.color = v;
        else if (k == "font-size") tb->style.font_size = v;
        else if (k == "font-family") tb->style.font_family = v;
        else if (k == "font-weight") tb->style.font_weight = v;
        else if (k == "font-style") tb->style.font_style = v;
        else if (k == "letter-spacing") tb->style.letter_spacing = v;
        else if (k == "text-transform") tb->style.text_transform = v;
        else if (k == "line-height") tb->style.line_height = v;
    }
    if (which == "before") target->children.insert(target->children.begin(), tb);
    else target->children.push_back(tb);
}

// `content: ""` is a real generated box in CSS: it is how overlays are written.
// When such a pseudo carries a background or a backdrop filter, the layer is
// recorded on the element so paint can draw it (position: absolute; inset: 0).
void take_pseudo_overlay(Box* box, const Node* node) {
    if (!node || node->type != NodeType::Element) return;
    for (const char* which : {"before", "after"}) {
        auto it = node->pseudo_styles.find(which);
        if (it == node->pseudo_styles.end()) continue;
        const auto& st = it->second;
        if (!st.count("content")) continue;
        const auto bg = st.find("background-color");
        const auto img = st.find("background-image");
        const auto blur = st.find("backdrop-filter");
        const auto bgimg = st.find("background");
        const bool has_paint = (bg != st.end() && bg->second != "transparent") ||
                               (img != st.end() && img->second != "none") || blur != st.end() ||
                               (bgimg != st.end() && bgimg->second != "none");
        if (!has_paint) continue;
        // `opacity:0` pseudo layers are invisible: Google's app-grid button draws
        // its hover disc as `.gb_C:before{background:#444746;opacity:0}`, and
        // painting it opaque turned the 24px icon into a 40px black circle.
        float pseudo_opacity = 1.0f;
        if (const auto op = st.find("opacity"); op != st.end())
            pseudo_opacity = css_px(op->second, 1.0f);
        if (pseudo_opacity <= 0.001f) continue;
        box->overlay_opacity = pseudo_opacity;
        if (bg != st.end()) box->overlay_bg = bg->second;
        else if (bgimg != st.end() && bgimg->second != "none") box->overlay_image = bgimg->second;
        if (img != st.end() && img->second != "none") box->overlay_image = img->second;
        // Generated-layer geometry: `inset:0` / `bottom:0;height:1px` and friends.
        auto px_of = [](const std::string& v) { return css_px(v, -1.0f); };
        if (const auto h = st.find("height"); h != st.end()) {
            const float hv = px_of(h->second);
            if (hv >= 0) box->overlay_h = hv;
        }
        if (const auto b = st.find("bottom"); b != st.end() && b->second == "0")
            box->overlay_bottom = true;
        if (const auto l = st.find("left"); l != st.end()) {
            const float lv = px_of(l->second);
            if (lv >= 0) box->overlay_dx = lv;
        }
        if (const auto t = st.find("top"); t != st.end()) {
            const float tv = px_of(t->second);
            if (tv >= 0) box->overlay_dy = tv;
        }
        if (const auto ins = st.find("inset"); ins != st.end() && ins->second == "0") {
            box->overlay_dx = 0;
            box->overlay_dy = 0;
        }
        if (blur != st.end()) {
            const size_t open = blur->second.find('(');
            const size_t close = blur->second.find(')');
            if (open != std::string::npos && close != std::string::npos)
                box->overlay_blur = css_px(blur->second.substr(open + 1, close - open - 1), 0);
        }
        return;
    }
}

// A control's text is inline content of a *block* control, so it needs an
// anonymous line box: pushing the Text box straight into a block container left
// block-level `<input>`/`<select>` at padding-only height (a Bootstrap 6 search
// field came out 0px tall, so its placeholder never showed). The wrapper makes
// layout_block flow it with layout_inline, which is where the line height comes
// from — 24px for `line-height:24px`, matching Chromium.
Box* control_line_box(Layout& layout, Box* control, Box* text) {
    Box* anon = layout.alloc();
    anon->kind = BoxKind::Anonymous;
    anon->node = nullptr;
    anon->style = control->style;
    anon->style.background = "transparent";
    anon->style.background_image.clear();
    anon->style.display = "block";
    anon->style.width = anon->style.height = "auto";
    anon->style.margin_top = anon->style.margin_bottom = "0";
    anon->style.margin_left = anon->style.margin_right = "0";
    anon->style.padding_top = anon->style.padding_bottom = "0";
    anon->style.padding_left = anon->style.padding_right = "0";
    anon->style.border_width = "0";
    anon->style.position = "static";
    anon->children.push_back(text);
    return anon;
}

Box* make_box(Layout& layout, const Node* node) {
    Box* box = layout.alloc();
    box->node = node;
    box->style = style_of(node);
    take_pseudo_overlay(box, node);
    if (!box->style.z_index.empty() && box->style.z_index != "auto")
        box->z_index = std::atoi(box->style.z_index.c_str());
    // Text nodes have no computed style of their own, so they take the
    // inherited text properties from the parent element (font-size above all —
    // otherwise every h1 renders at 16px).
    if (node->type == NodeType::Text && node->parent) {
        const ComputedStyle ps = style_of(node->parent);
        box->style.font_size = ps.font_size;
        box->style.font_family = ps.font_family;
        box->style.font_weight = ps.font_weight;
        box->style.font_style = ps.font_style;
        box->style.line_height = ps.line_height;
        box->style.color = ps.color;
        box->style.letter_spacing = ps.letter_spacing;
        box->style.white_space = ps.white_space;
        box->style.text_transform = ps.text_transform;
        box->style.text_decoration = ps.text_decoration;
        box->style.text_align = ps.text_align;
    }

    // Form controls carry their text in an attribute, not in a child node. A
    // synthetic Text child puts `value`/`placeholder` into the inline layout so
    // it paints inside the field; widget types (checkbox, range, ...) have no
    // text at all and are painted by the control painter.
    if (node->type == NodeType::Element) {
        const std::string& tag = node->tag;
        if (tag == "input") {
            std::string type = node->get_attr("type");
            for (char& c : type) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
            const bool widget = tag == "input" && (type == "checkbox" || type == "radio" ||
                                                   type == "range" || type == "color" ||
                                                   type == "file" || type == "hidden");
            std::string text = node->get_attr("value");
            bool placeholder = false;
            if (text.empty() && !widget) {
                text = node->get_attr("placeholder");
                placeholder = !text.empty();
            }
            if (text.empty() && !widget && tag == "input") {
                // Date/time fields show the format hint when empty.
                if (type == "date") text = "mm/dd/yyyy";
                else if (type == "month") text = "mm/yyyy";
                else if (type == "time") text = "hh:mm";
                else if (type == "datetime-local") text = "mm/dd/yyyy hh:mm";
                else if (type == "email") text = "";
                placeholder = !text.empty();
            }
            if (!widget && !text.empty()) {
                Node* tn = layout.alloc_node();
                tn->type = NodeType::Text;
                tn->text = text;
                tn->parent = const_cast<Node*>(node);
                Box* tb = layout.alloc();
                tb->kind = BoxKind::Text;
                tb->node = tn;
                tb->style = box->style;
                tb->style.background = "transparent";
                tb->style.border_width = "0";
                if (placeholder) tb->style.color = "#757575";
                box->children.push_back(control_line_box(layout, box, tb));
            }
        } else if (tag == "select") {
            std::string label;
            for (const auto& c : node->children) {
                if (c->type != NodeType::Element || c->tag != "option") continue;
                for (const auto& t : c->children)
                    if (t->type == NodeType::Text) label += t->text;
                break;
            }
            if (!label.empty()) {
                Node* tn = layout.alloc_node();
                tn->type = NodeType::Text;
                tn->text = label;
                tn->parent = const_cast<Node*>(node);
                Box* tb = layout.alloc();
                tb->kind = BoxKind::Text;
                tb->node = tn;
                tb->style = box->style;
                tb->style.background = "transparent";
                tb->style.border_width = "0";
                box->children.push_back(control_line_box(layout, box, tb));
            }
        }
    }

    // <img> is replaced content: always a block-level box of its own so the
    // layout pass can give it a real width/height from the bitmap.
    if (node->type == NodeType::Element && node->tag == "img") {
        std::string src = node->get_attr("src");
        // srcset: choose the smallest variant that still covers the viewport;
        // `src` remains the fallback when the list is unparseable.
        const std::string srcset = node->get_attr("srcset");
        if (!srcset.empty()) src = pick_srcset(src, srcset, g_viewport_width);
        if (!src.empty()) {
            box->kind = BoxKind::Block;
            box->image_url = url_join(layout.base_url, src);
            return box;
        }
    }
    // CSS counters advance in document order; run before the children so a
    // ::before on this element sees its own increment.
    if (node->type == NodeType::Element) apply_counters(layout, node);
    box->margin_top = css_px(box->style.margin_top, 0);
    box->margin_bottom = css_px(box->style.margin_bottom, 0);
    box->margin_left = css_px(box->style.margin_left, 0);
    box->margin_right = css_px(box->style.margin_right, 0);
    box->padding_top = css_px(box->style.padding_top, 0);
    box->padding_bottom = css_px(box->style.padding_bottom, 0);
    box->padding_left = css_px(box->style.padding_left, 0);
    box->padding_right = css_px(box->style.padding_right, 0);
    if (!box->style.background.empty() && box->style.background != "transparent") {
        box->background = box->style.background;
    }
    if (!box->style.background_image.empty() && box->style.background_image != "none") {
        // url() layers are fetched, so they must be absolute before paint. A
        // background photo is how Carbon's wider ad formats draw their image
        // behind the text.
        std::string bg = box->style.background_image;
        size_t at = 0;
        while ((at = bg.find("url(", at)) != std::string::npos) {
            size_t open = at + 4, close = bg.find(')', open);
            if (close == std::string::npos) break;
            std::string ref = bg.substr(open, close - open);
            while (!ref.empty() && (ref.front() == ' ' || ref.front() == '"' || ref.front() == '\'')) ref.erase(ref.begin());
            while (!ref.empty() && (ref.back() == ' ' || ref.back() == '"' || ref.back() == '\'')) ref.pop_back();
            const std::string abs = url_join(layout.base_url, ref);
            bg.replace(at, close - at + 1, "url(\"" + abs + "\")");
            at += abs.size() + 6;
        }
        box->background_image = bg;
    }
    // `backdrop-filter: blur()` on a ::before/::after layer is how Carbon's
    // photo-backed ad card stays readable; we have no pseudo boxes, so the blur
    // radius rides on the element that owns the photo.
    if (!box->style.backdrop_filter.empty()) {
        const std::string& bf = box->style.backdrop_filter;
        const size_t at = bf.find("blur(");
        if (at != std::string::npos) box->backdrop_blur = css_px(bf.substr(at + 5, bf.find(')', at) - at - 5), 0);
    }
    box->border_width = css_px(box->style.border_width, 0);
    if (box->border_width > 0 && !box->style.border_color.empty()) {
        box->border_color = box->style.border_color;
    }

    if (is_inline_level(node)) {
        box->kind = (node->type == NodeType::Text) ? BoxKind::Text : BoxKind::Inline;
        // An inline element with a block-level child (the navbar brand <a>
        // wrapping a display:block <svg>) generates block wrappers in CSS, so
        // it must not report a zero-size box: the links after it were laid out
        // on top of the logo.
        if (node->type == NodeType::Element) {
            for (auto& c : node->children) {
                if (c->type != NodeType::Element) continue;
                const std::string& d = display_of(c.get());
                if (!d.empty() && d != "inline" && d != "none" && d != "contents") {
                    box->kind = BoxKind::Block;
                    break;
                }
            }
        }
        if (node->type == NodeType::Element) {
            for (auto& c : node->children) {
                if (c->type == NodeType::Comment || c->type == NodeType::Doctype) continue;
                if (display_of(c.get()) == "none") continue;
                if (c->type == NodeType::Element && c->tag == "dialog") {
                    // `open` is a boolean attribute: presence counts, and its
                    // value is the empty string — testing `get_attr().empty()`
                    // treated an opened dialog as closed.
                    bool open = false;
                    for (const auto& kv : c->attrs)
                        if (kv.first == "open") open = true;
                    if (!open) continue;
                }
                box->children.push_back(make_box(layout, c.get()));
            }
            if (node->type == NodeType::Element) {
                add_generated_content(layout, box, node, "before");
                add_generated_content(layout, box, node, "after");
            }
        }
        return box;
    }

    box->kind = BoxKind::Block;
    // Every child of a flex/grid container is a flex item / grid item, inline
    // elements included: wrapping them in an anonymous block loses the
    // container's `gap` and lays them out on one line with no spacing
    // ("v6.0.0-alpha.1·Bootstrap 5 docs·All releases").
    const std::string& disp = box->style.display;
    const bool itemized = disp == "flex" || disp == "inline-flex" || disp == "grid" || disp == "inline-grid";
    Box* anonymous = nullptr;
    // `display:contents` generates no box: its children are laid out as if they
    // were children of the parent. Google wraps the search box's left icon
    // buttons in `div{display:contents}`, and treating it as a zero-width block
    // put the two 40px buttons at x=257/x=297 on top of each other.
    std::function<void(const Node*)> append_contents = [&](const Node* contents) {
        for (auto& gc : contents->children) {
            const Node* g = gc.get();
            if (g->type == NodeType::Comment || g->type == NodeType::Doctype) continue;
            const std::string& gs_display = display_of(g);
            if (gs_display == "none") continue;
            if (g->type == NodeType::Element && gs_display == "contents") {
                append_contents(g);
                continue;
            }
            box->children.push_back(make_box(layout, g));
        }
    };
    for (auto& c : node->children) {
        const Node* child = c.get();
        if (child->type == NodeType::Comment || child->type == NodeType::Doctype) continue;
        // Bare text stays in an anonymous block (it is one flex item, like a
        // browser's anonymous item); inline *elements* become items themselves.
        const bool item_child = itemized && child->type == NodeType::Element;
        if (!item_child && is_inline_level(child) && !has_block_child(child)) {
            // Keep a whitespace-only text node when inline content is already
            // open: it is the gap between two inline elements, and dropping it
            // glued "·" to "Bootstrap 5 docs".
            if (is_blank_text(child) && !anonymous) continue;
            if (!anonymous) {
                anonymous = layout.alloc();
                anonymous->kind = BoxKind::Anonymous;
                anonymous->node = nullptr;
                // Anonymous blocks inherit the parent's text properties but no
                // box decoration (background, border, padding).
                anonymous->style = box->style;
                anonymous->style.background = "transparent";
                anonymous->style.background_image.clear();
                anonymous->style.display = "block";
                anonymous->style.width = "auto";
                anonymous->style.height = "auto";
                anonymous->style.max_width = "none";
                anonymous->style.min_width = "0";
                anonymous->style.margin_top = anonymous->style.margin_bottom = "0";
                anonymous->style.margin_left = anonymous->style.margin_right = "0";
                anonymous->style.padding_top = anonymous->style.padding_bottom = "0";
                anonymous->style.padding_left = anonymous->style.padding_right = "0";
                anonymous->style.border_width = "0";
                anonymous->style.position = "static";
                box->children.push_back(anonymous);
            }
            anonymous->children.push_back(make_box(layout, child));
        } else {
            if (display_of(child) == "none") continue;
            if (child->type == NodeType::Element && child->tag == "dialog") {
                // Boolean attribute: presence, not value (an opened dialog has
                // `open=""`).
                bool dlg_open = false;
                for (const auto& kv : child->attrs)
                    if (kv.first == "open") dlg_open = true;
                if (!dlg_open) continue;
            }
            anonymous = nullptr;
            if (child->type == NodeType::Element && display_of(child) == "contents") {
                append_contents(child);
                continue;
            }
            box->children.push_back(make_box(layout, child));
        }
    }
    add_generated_content(layout, box, node, "before");
    add_generated_content(layout, box, node, "after");
    return box;
}

// Max-content width: what the box would take on a single line.
// `width_final` means the caller already resolved the box's outer width (a flex
// item's main size): percentages inside the box must not be re-applied to it.
void layout_block(Box* box, float x, float y, float width, bool width_final = false);

// <iframe>: parse the framed document and lay it out at the frame's size;
// painting clips it to the frame. Scripts inside the frame are not run.
void build_frame(Box* box) {
    if (!box->node || box->frame) return;
    const Node* n = box->node;
    std::string html = n->get_attr("srcdoc");
    const std::string src = n->get_attr("src");
    std::string base = box->frame_base;
    if (html.empty()) {
        if (src.empty()) return;
        std::string url = src;
        if (url.rfind("http", 0) != 0 && url.rfind("file://", 0) != 0 && !base.empty())
            url = base + "/" + url;
        std::string body, err;
        if (!fetch_url(url, body, err)) return;
        html = body;
        base = url;
    }
    auto doc = parse_html(html);
    if (!doc) return;
    auto inner = compute_layout(doc.get(), std::max(1.0f, box->width), base);
    if (inner && inner->root) box->frame = std::move(inner);
}


bool is_flex_row(const Box* b);
bool is_flex(const Box* b);
float gap_of(const Box* b, bool horizontal);
float to_border_box(const Box* b, float declared);

// Intrinsic size of replaced content (an <svg> or an <img>): the CSS width/
// height, then the element's own attributes, then the viewBox aspect ratio.
// Without this the box's max-content width was "sum of children", and an svg's
// children are <path> elements with no size — so a flex item wrapping a logo
// measured 0 and the nav links were laid out on top of it.
bool replaced_intrinsic_size(const Box& b, float* out_w, float* out_h) {
    bool is_svg = b.node && b.node->type == NodeType::Element && b.node->tag == "svg";
    if (!is_svg && b.image_url.empty()) return false;
    float w = css_px(b.style.width, 0);
    float h = css_px(b.style.height, 0);
    if (b.node) {
        if (w <= 0) w = css_px(b.node->get_attr("width"), 0);
        if (h <= 0) h = css_px(b.node->get_attr("height"), 0);
    }
    float vw = 0, vh = 0;
    if (is_svg && b.node) {
        std::string vb = b.node->get_attr("viewBox");
        if (vb.empty()) vb = b.node->get_attr("viewbox");
        if (!vb.empty()) {
            float v[4] = {0, 0, 0, 0};
            int n = std::sscanf(vb.c_str(), "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &v[0], &v[1], &v[2], &v[3]);
            if (n == 4 && v[2] > 0 && v[3] > 0) { vw = v[2]; vh = v[3]; }
        }
    }
    if (w <= 0 && h > 0 && vh > 0) w = h * vw / vh;
    if (h <= 0 && w > 0 && vw > 0) h = w * vh / vw;
    if (!is_svg && w <= 0) {
        const Image* img = load_image(b.image_url);
        if (img && img->width > 0) w = static_cast<float>(img->width);
        if (img && h <= 0 && w > 0) h = w * static_cast<float>(img->height) / img->width;
    }
    if (w <= 0 && h <= 0) return false;
    if (w <= 0) w = h;
    *out_w = w;
    *out_h = h > 0 ? h : w;
    return true;
}

float intrinsic_width(const Box& b) {
    ++g_intrinsic_calls;
    if (b.kind == BoxKind::Text) {
        if (!b.node) return 0;
        const float fs = css_px(b.style.font_size, 16);
        const bool bold = b.style.font_weight == "bold" || b.style.font_weight == "700";
        return measure_text_width_family(b.node->text, fs, bold, b.style.font_family);
    }
    {
        float rw = 0, rh = 0;
        if (replaced_intrinsic_size(b, &rw, &rh)) return to_border_box(&b, rw);
    }
    // max-content width. Inline and anonymous boxes plus *row* flex containers
    // put their children side by side, so their max-content width is the sum;
    // plain blocks stack them, so it is the widest child. Getting this wrong for
    // a row flex container made every nav bar collapse to its narrowest item and
    // wrap into a vertical column.
    const bool row = is_flex_row(&b) || b.style.display == "inline-flex";
    const bool sum_children = b.kind == BoxKind::Inline || b.kind == BoxKind::Anonymous || row;
    const float gap = row ? gap_of(&b, true) : 0;
    float inner = 0;
    bool first = true;
    for (const Box* c : b.children) {
        // Absolutely/fixed positioned children are out of flow: they must not
        // contribute to an ancestor's intrinsic width. Bootstrap's navbar
        // search is `position:absolute; left:50%; margin-left:-140px` inside a
        // right-aligned flex row, and counting it pushed every icon 140px left
        // of the container edge.
        if (is_abs_pos(c)) continue;
        float cw = intrinsic_width(*c);
        const std::string& w = c->style.width;
        if (!w.empty() && w != "auto" && w.find('%') == std::string::npos) {
            const float dw = css_len(w, 0, -1);
            // A fixed width is the box's width, not a cap on its text: using
            // min() here shrank a 280px search button to the size of its label.
            if (dw > 0) cw = to_border_box(c, dw);
        }
        // Negative margins (bootstrap.com centres the navbar search with
        // `margin-left:-140px`) must not drag a sibling's contribution below 0.
        cw = std::max(0.0f, cw + css_px(c->style.margin_left, 0) + css_px(c->style.margin_right, 0));
        if (getenv("NW_DEBUG_INTR") && b.node && (b.node->tag == "ul" || b.node->tag == getenv("NW_DEBUG_INTR"))) {
            std::string ct = (c->node && c->node->type == NodeType::Element) ? c->node->tag : std::string("anon");
            const std::string cc = (c->node && c->node->type == NodeType::Element) ? c->node->get_attr("class") : "";
            std::fprintf(stderr, "   [kid] %s.%s cw=%.1f kind=%d ml=%.1f mr=%.1f w=%s\n", ct.c_str(), cc.substr(0, 24).c_str(), cw, (int)c->kind, css_px(c->style.margin_left, 0), css_px(c->style.margin_right, 0), c->style.width.c_str());
        }
        if (sum_children) {
            inner += cw + (first ? 0.0f : gap);
            first = false;
        } else {
            inner = std::max(inner, cw);
        }
    }
    if (getenv("NW_DEBUG_INTR")) {
        std::string t = (b.node && b.node->type == NodeType::Element) ? b.node->tag : std::string("anon");
        const std::string cls = (b.node && b.node->type == NodeType::Element) ? b.node->get_attr("class") : "";
        if (t == getenv("NW_DEBUG_INTR"))
            std::fprintf(stderr, "[intr] %s.%s sum=%d row=%d children=%zu inner=%.1f -> %.1f\n", t.c_str(),
                         cls.substr(0, 22).c_str(), (int)sum_children, (int)row, b.children.size(), inner,
                         inner + b.padding_left + b.padding_right + 2 * b.border_width);
    }
    return inner + b.padding_left + b.padding_right + 2 * b.border_width;
}

// Adjacent vertical margins collapse: the gap is the larger of the two rather
// than their sum. Negative margins just add, which matches browsers closely
// enough for the cases we render.
float collapse_margin(float prev_bottom, float next_top) {
    if (prev_bottom <= 0 || next_top <= 0) return prev_bottom + next_top;
    return std::max(prev_bottom, next_top);
}

// Margins that collapse through their parent: when a block has no top padding
// or border, its first child's top margin merges with its own and the merged
// value applies above the parent (CSS 2.1 §8.3.1). Same for the bottom edge.
// Applied bottom-up so a chain like body > header > h1 collapses in one go.
void collapse_through(Box* box) {
    for (Box* c : box->children) collapse_through(c);
    if (box->kind != BoxKind::Block) return;

    // A box that establishes its own formatting context does not collapse
    // margins with its children (CSS 2.1 §8.3.1): grid and flex containers, a
    // non-visible overflow, a float or out-of-flow positioning. Collapsing
    // through a grid container lifted Vector's first grid item's 24px margin out
    // into `.mw-page-container-inner`, which pushed the whole page 24px down and
    // every text band out of alignment.
    const std::string& disp = box->style.display;
    const std::string& pos = box->style.position;
    const std::string& ovf = box->style.overflow;
    if (disp.find("grid") != std::string::npos || disp.find("flex") != std::string::npos ||
        (!ovf.empty() && ovf != "visible") || pos == "absolute" || pos == "fixed")
        return;

    if (box->padding_top == 0 && box->border_width == 0) {
        float merged = box->margin_top;
        Box* first = nullptr;
        for (Box* c : box->children) {
            if (c->kind == BoxKind::Block) {
                first = c;
                break;
            }
        }
        if (first) {
            merged = collapse_margin(box->margin_top, first->margin_top);
            box->margin_top = merged;
            first->margin_top = 0;
        }
    }
    if (box->padding_bottom == 0 && box->border_width == 0) {
        float merged = box->margin_bottom;
        Box* last = nullptr;
        for (auto it = box->children.rbegin(); it != box->children.rend(); ++it) {
            if ((*it)->kind == BoxKind::Block) {
                last = *it;
                break;
            }
        }
        if (last) {
            merged = collapse_margin(box->margin_bottom, last->margin_bottom);
            box->margin_bottom = merged;
            last->margin_bottom = 0;
        }
    }
}

// ---- sizing helpers -------------------------------------------------------

// `width: 200px` under box-sizing: content-box means 200px of content plus
// padding and border on top; under border-box (Bootstrap and Tailwind set it
// globally) it already includes them. layout_block() works in border-box
// widths, so content-box declarations get their padding added here.
float to_border_box(const Box* b, float declared) {
    if (b->style.box_sizing == "border-box") return declared;
    return declared + b->padding_left + b->padding_right + 2 * b->border_width;
}

// Declared outer width, or -1 for auto/none. `basis` resolves percentages.
float declared_width(const Box* b, float basis) {
    const std::string& w = b->style.width;
    if (w.empty() || w == "auto") return -1;
    const float v = css_len(w, basis, -1);
    return v < 0 ? -1 : to_border_box(b, v);
}

float declared_height(const Box* b, float pct_base = -1.0f) {
    const std::string& h = b->style.height;
    if (h.empty() || h == "auto") return -1;
    // A percentage height resolves against the containing block, never the
    // viewport: `height:100%` under an auto-height parent is simply auto in
    // CSS, and resolving it against the viewport inflates whole pages.
    float v;
    if (h.find('%') != std::string::npos) {
        if (pct_base < 0) {
            // The initial containing block is the viewport, so `html{height:100%}`
            // and `body{height:100%}` resolve against it. Without this the whole
            // rule was dropped (percentage height under an auto parent is auto),
            // and Google's body stayed 490px instead of 900: no vertical
            // centring and the footer floated mid-page.
            const bool rootish = b->node && (b->node->tag == "html" || b->node->tag == "body" ||
                                             (b->node->parent &&
                                              (b->node->parent->tag == "body" || b->node->parent->tag == "html")));
            if (!rootish) return -1;
            pct_base = g_viewport_height;
        }
        v = pct_base * static_cast<float>(std::atof(h.c_str())) / 100.0f;
    } else {
        v = css_len(h, g_viewport_height, -1);
    }
    if (v < 0) return -1;
    if (b->style.box_sizing == "border-box") return v;
    return v + b->padding_top + b->padding_bottom + 2 * b->border_width;
}

float clamp_width(const Box* b, float w, float basis) {
    const std::string& mx = b->style.max_width;
    if (!mx.empty() && mx != "none") {
        const float m = css_len(mx, basis, -1);
        if (m >= 0) w = std::min(w, to_border_box(b, m));
    }
    const std::string& mn = b->style.min_width;
    if (!mn.empty()) {
        const float m = css_len(mn, basis, -1);
        if (m >= 0) w = std::max(w, to_border_box(b, m));
    }
    return w;
}

bool is_flex(const Box* b) {
    return b->style.display == "flex" || b->style.display == "inline-flex";
}

bool is_flex_row(const Box* b) {
    return is_flex(b) && b->style.flex_direction != "column" &&
           b->style.flex_direction != "column-reverse";
}

bool is_grid(const Box* b) { return b->style.display == "grid" || b->style.display == "inline-grid"; }

float gap_of(const Box* b, bool horizontal) {
    const std::string& g = horizontal ? b->style.column_gap : b->style.row_gap;
    if (g.empty() || g == "normal") return 0;
    return css_px(g, 0);
}

// ---- grid ----------------------------------------------------------------
// Track lists are expanded here ("repeat(3, 1fr)" -> three "1fr"), then sized
// against the container's content box. Supported track sizes are the ones real
// pages use: px, %, fr and auto; minmax(a, b) falls back to `b`.
std::vector<std::string> grid_track_list(const std::string& spec) {
    std::vector<std::string> tokens;
    std::string cur;
    int depth = 0;
    for (const char ch : spec) {
        if (ch == '(') ++depth;
        if (ch == ')') --depth;
        if (depth == 0 && std::isspace(static_cast<unsigned char>(ch))) {
            if (!cur.empty()) tokens.push_back(cur);
            cur.clear();
            continue;
        }
        cur.push_back(ch);
    }
    if (!cur.empty()) tokens.push_back(cur);

    std::vector<std::string> out;
    for (const std::string& t : tokens) {
        if (t.rfind("repeat(", 0) == 0 && t.back() == ')') {
            const size_t comma = t.find(',');
            if (comma == std::string::npos) continue;
            std::string count = t.substr(7, comma - 7);
            std::string body = t.substr(comma + 1);
            while (!body.empty() && (body.back() == ')' || body.back() == ' ')) body.pop_back();
            if (count.find("auto") != std::string::npos) {
                out.push_back(body);  // auto-fill/fit: fill later passes; one track for now
                continue;
            }
            const int n = std::max(1, std::atoi(count.c_str()));
            for (int k = 0; k < n; ++k) out.push_back(body);
            continue;
        }
        out.push_back(t);
    }
    return out;
}

struct GridTrack {
    float px = -1;    // fixed size, -1 when not fixed
    float fr = 0;     // flex factor
    bool auto_size = false;
    bool capped = false;  // minmax(min, <definite max>): px is a cap, not a demand
    float used = 0;   // resolved width
};

// "1 / -1" and "span 2" both mean "take this many columns".
int grid_span(const std::string& spec, int ncols) {
    if (spec.empty() || spec == "auto") return 1;
    if (spec.rfind("span ", 0) == 0) return std::max(1, std::atoi(spec.c_str() + 5));
    const size_t slash = spec.find('/');
    if (slash == std::string::npos) {
        const int n = std::atoi(spec.c_str());
        return n > 0 ? 1 : 1;  // a bare line number: keep one track
    }
    const int a = std::max(1, std::atoi(spec.c_str()));
    std::string rhs = spec.substr(slash + 1);
    const int b = std::atoi(rhs.c_str());
    if (b < 0) return std::max(1, ncols - a + 1);
    if (b > a) return b - a;
    return 1;
}

// Lays a grid container out and returns its height. Items are placed in DOM
// order across the columns (auto-flow: row), each row is as tall as its tallest
// item, and `align-items` / `justify-items` position an item inside its area.
float layout_grid(Box* box, float x, float y, float width) {
    box->x = x;
    box->y = y;
    box->width = width;

    const float inset_l = box->padding_left + box->border_width;
    const float inset_r = box->padding_right + box->border_width;
    const float content_x = x + inset_l;
    const float content_w = std::max(0.0f, width - inset_l - inset_r);
    const float col_gap = gap_of(box, true);
    const float row_gap = gap_of(box, false);

    std::vector<std::string> spec = grid_track_list(box->style.grid_template_columns);
    if (spec.empty() || box->style.grid_template_columns == "none") spec.push_back("1fr");
    const int ncols = static_cast<int>(spec.size());

    std::vector<GridTrack> tracks(static_cast<size_t>(ncols));
    float fixed_sum = 0, fr_total = 0, capped_sum = 0;
    for (int i = 0; i < ncols; ++i) {
        std::string t = spec[static_cast<size_t>(i)];
        bool from_minmax = false;
        if (t.rfind("minmax(", 0) == 0 && t.back() == ')') {
            const size_t comma = t.find(',');
            if (comma != std::string::npos) t = t.substr(comma + 1);
            while (!t.empty() && (t.back() == ')' || t.back() == ' ')) t.pop_back();
            from_minmax = true;
        }
        if (t.find("fr") != std::string::npos) {
            tracks[static_cast<size_t>(i)].fr = std::max(0.0f, static_cast<float>(std::atof(t.c_str())));
            fr_total += tracks[static_cast<size_t>(i)].fr;
        } else if (t == "auto" || t == "min-content" || t == "max-content") {
            tracks[static_cast<size_t>(i)].auto_size = true;
        } else {
            const float v = css_len(t, content_w, -1);
            tracks[static_cast<size_t>(i)].px = v >= 0 ? v : content_w;
            tracks[static_cast<size_t>(i)].capped = from_minmax && v >= 0;
            fixed_sum += tracks[static_cast<size_t>(i)].px;
            if (tracks[static_cast<size_t>(i)].capped) capped_sum += tracks[static_cast<size_t>(i)].px;
        }
    }

    // `grid-template-areas` names cells; an item with `grid-area: name` goes into
    // that cell, spanning the run of identical names in its row. Vector 2022
    // places its whole article column this way, so without it the page flowed
    // siteNotice/columnStart/content/footer into arbitrary cells.
    std::vector<std::vector<std::string>> area_cells;
    std::vector<std::vector<char>> area_used;
    if (!box->style.grid_template_areas.empty()) {
        std::string cur;
        std::vector<std::string> row;
        for (char ch : box->style.grid_template_areas) {
            if (ch == '"' || ch == '\'') {
                if (!row.empty() || !cur.empty()) {
                    if (!cur.empty()) row.push_back(cur);
                    cur.clear();
                    area_cells.push_back(row);
                    row.clear();
                }
                continue;
            }
            if (std::isspace(static_cast<unsigned char>(ch))) {
                if (!cur.empty()) { row.push_back(cur); cur.clear(); }
                continue;
            }
            cur.push_back(ch);
        }
        if (!cur.empty()) { row.push_back(cur); area_cells.push_back(row); }
        area_used.assign(area_cells.size(), std::vector<char>(ncols, 0));
    }

    // Items, their spans, and the widest content in each auto track.
    struct Item { Box* b; int col; int span; int row; int row_span = 1; };
    std::vector<Item> items;
    std::vector<float> auto_w(static_cast<size_t>(ncols), 0.0f);
    int col_cursor = 0, row_cursor = 0;
    for (Box* c : box->children) {
        if (is_abs_pos(c)) continue;
        int span = std::min(ncols, grid_span(c->style.grid_column, ncols));
        int col = col_cursor, row = row_cursor;
        int row_span = 1;
        bool placed = false;
        const std::string& name = c->style.grid_area;
        if (!name.empty() && name != "auto" && !area_cells.empty()) {
            for (size_t r = 0; r < area_cells.size() && !placed; ++r) {
                for (int k = 0; k < ncols; ++k) {
                    if (k >= static_cast<int>(area_cells[r].size())) break;
                    if (area_cells[r][static_cast<size_t>(k)] != name) continue;
                    int sp = 1;
                    while (k + sp < ncols && k + sp < static_cast<int>(area_cells[r].size()) &&
                           area_cells[r][static_cast<size_t>(k + sp)] == name)
                        ++sp;
                    // An area is a rectangle: the same columns can be named in
                    // consecutive rows, and the item spans all of them. Vector
                    // 2022's mw-body names `columnEnd` in both the toolbar and
                    // the content row; without the row span the sidebar was
                    // squeezed into one min-content row, which pushed the
                    // toolbar 112px down the page.
                    int rs = 1;
                    bool grew = true;
                    while (grew && r + rs < area_cells.size()) {
                        grew = false;
                        const std::vector<std::string>& next = area_cells[r + rs];
                        if (static_cast<int>(next.size()) < k + sp) break;
                        bool all = true;
                        for (int q = 0; q < sp; ++q)
                            if (next[static_cast<size_t>(k + q)] != name) { all = false; break; }
                        if (all) { ++rs; grew = true; }
                    }
                    col = k;
                    row = static_cast<int>(r);
                    span = sp;
                    row_span = rs;
                    placed = true;
                    break;
                }
            }
        }
        if (!placed) {
            if (col_cursor + span > ncols) {
                col_cursor = 0;
                ++row_cursor;
            }
            col = col_cursor;
            row = row_cursor;
        }
        items.push_back({c, col, span, row, row_span});
        if (span == 1 && tracks[static_cast<size_t>(col)].auto_size)
            auto_w[static_cast<size_t>(col)] =
                std::max(auto_w[static_cast<size_t>(col)],
                         intrinsic_width(*c) + c->margin_left + c->margin_right);
        col_cursor = col + span;
        if (col_cursor >= ncols) {
            col_cursor = 0;
            row_cursor = row + 1;
        } else {
            row_cursor = row;
        }
    }

    float auto_sum = 0;
    for (int i = 0; i < ncols; ++i)
        if (tracks[static_cast<size_t>(i)].auto_size) auto_sum += auto_w[static_cast<size_t>(i)];

    const float gap_total = col_gap * static_cast<float>(ncols - 1);
    float free_space = content_w - gap_total - fixed_sum - auto_sum;
    // A definite max inside minmax() is a cap, not a demand. Vector's article
    // column is `minmax(0, 59.25rem) min-content`: taking 59.25rem literally
    // (948px) overflowed a 972px row, so the end column — the Appearance panel
    // and the TOC — was placed at x=1236, outside the 1280 viewport. Chromium
    // resolves the capped track to whatever the row leaves: 752px here.
    float capped_scale = 1.0f;
    if (free_space < 0 && capped_sum > 0) {
        const float room = std::max(0.0f, content_w - gap_total - auto_sum);
        capped_scale = room / capped_sum;
        free_space = 0;
    }
    if (free_space < 0) free_space = 0;

    if (std::getenv("NW_DEBUG_GRID")) {
        std::fprintf(stderr, "grid %s cols='%s' n=%d content_w=%.0f gap=%.0f fixed=%.0f auto=%.0f free=%.0f",
                     box->node ? (box->node->tag + "." + box->node->get_attr("class")).substr(0, 40).c_str() : "anon",
                     box->style.grid_template_columns.c_str(), ncols, content_w, col_gap, fixed_sum,
                     auto_sum, free_space);
        for (int i = 0; i < ncols; ++i) {
            const GridTrack& t = tracks[static_cast<size_t>(i)];
            std::fprintf(stderr, " [%d px=%.0f fr=%.2f auto=%d]", i, t.px, t.fr, (int)t.auto_size);
        }
        std::fprintf(stderr, "\n");
    }
    float col_x = content_x;
    for (int i = 0; i < ncols; ++i) {
        GridTrack& t = tracks[static_cast<size_t>(i)];
        if (t.fr > 0 && fr_total > 0) t.used = free_space * t.fr / fr_total;
        else if (t.px >= 0) t.used = t.capped ? t.px * capped_scale : t.px;
        else t.used = auto_w[static_cast<size_t>(i)];
        t.used = std::max(0.0f, t.used);
    }

    // Row heights come from a measuring pass at each item's track width.
    int rows = 0;
    for (const Item& it : items) rows = std::max(rows, it.row + it.row_span);
    std::vector<float> row_h(static_cast<size_t>(rows), 0.0f);
    float cursor_y = y + box->padding_top + box->border_width;
    for (const Item& it : items) {
        float span_w = 0;
        for (int k = 0; k < it.span; ++k)
            span_w += tracks[static_cast<size_t>(std::min(ncols - 1, it.col + k))].used + col_gap;
        span_w = std::max(0.0f, span_w - col_gap);
        layout_block(it.b, content_x, cursor_y,
                     std::max(0.0f, span_w - it.b->margin_left - it.b->margin_right));
        // A spanning item does not grow any single row: its box is laid out over
        // the whole span (the rows it crosses are sized by their own content, and
        // the spanning item may overflow them, which is what a browser does when
        // the span's fixed rows are smaller than the item).
        if (it.row_span <= 1) {
            float& rh = row_h[static_cast<size_t>(it.row)];
            rh = std::max(rh, it.b->height + it.b->margin_top + it.b->margin_bottom);
        }
    }

    // Placement pass: position each item inside its cell.
    const std::string& ai = box->style.align_items;
    const std::string& ji = box->style.justify_items;
    const std::string& ac = box->style.align_content;

    // Resolve the container height first: `align-content: normal` on a grid is
    // `stretch`, so a single auto row grows to fill a definite container height
    // and `align-items: center` then centres the item inside it. Without this
    // a `min-height:100vh; place-items:center` hero pins its content to the top.
    float rows_h = 0;
    for (int r = 0; r < rows; ++r) rows_h += row_h[static_cast<size_t>(r)];
    if (rows > 1) rows_h += row_gap * static_cast<float>(rows - 1);
    float height = rows_h + box->padding_top + box->padding_bottom + box->border_width;
    const float dh = declared_height(box);
    if (dh >= 0) height = dh;
    if (!box->style.min_height.empty() && box->style.min_height != "auto") {
        const float mh = css_len(box->style.min_height, g_viewport_height, -1);
        if (mh > 0) height = std::max(height, mh);
    }
    const bool explicit_rows =
        !box->style.grid_template_rows.empty() && box->style.grid_template_rows != "none";
    float slack = height - box->padding_top - box->padding_bottom - box->border_width - rows_h;
    if (!explicit_rows && rows > 0 && slack > 0.5f &&
        (ac.empty() || ac == "normal" || ac == "stretch")) {
        const float share = slack / static_cast<float>(rows);
        for (int r = 0; r < rows; ++r) row_h[static_cast<size_t>(r)] += share;
        slack = 0;
    }
    float start_y = y + box->padding_top + box->border_width;
    if (slack > 0.5f) {
        if (ac == "center") start_y += slack / 2.0f;
        else if (ac == "end" || ac == "flex-end") start_y += slack;
    }

    if (const char* dbg = std::getenv("NW_DEBUG_GRID_ROWS")) {
        const std::string cls = box->node ? box->node->get_attr("class") : std::string();
        if (cls.find(dbg) != std::string::npos) {
            std::fprintf(stderr, "grid .%s y=%.2f start_y=%.2f pad_t=%.2f rg=%.2f rows=%d", cls.substr(0, 40).c_str(), y, start_y,
                         box->padding_top, row_gap, rows);
            for (int r = 0; r < rows; ++r)
                std::fprintf(stderr, " [%d h=%.2f]", r, row_h[static_cast<size_t>(r)]);
            for (const Item& it : items)
                std::fprintf(stderr, " {item row=%d span=%d rows_span=%d h=%.1f mt=%.1f mb=%.1f}", it.row, it.span,
                             it.row_span, it.b->height, it.b->margin_top, it.b->margin_bottom);
            std::fprintf(stderr, "\n");
        }
    }
    std::vector<float> row_y(static_cast<size_t>(rows), 0.0f);
    float acc = start_y;
    for (int r = 0; r < rows; ++r) {
        row_y[static_cast<size_t>(r)] = acc;
        acc += row_h[static_cast<size_t>(r)] + row_gap;
    }
    for (const Item& it : items) {
        float cell_x = content_x;
        for (int k = 0; k < it.col; ++k) cell_x += tracks[static_cast<size_t>(k)].used + col_gap;
        float span_w = 0;
        for (int k = 0; k < it.span; ++k)
            span_w += tracks[static_cast<size_t>(std::min(ncols - 1, it.col + k))].used + col_gap;
        span_w = std::max(0.0f, span_w - col_gap);

        Box* c = it.b;
        const std::string self = (c->style.align_self.empty() || c->style.align_self == "auto")
                                     ? ai : c->style.align_self;
        const float rh = row_h[static_cast<size_t>(it.row)];
        float iy = row_y[static_cast<size_t>(it.row)] + c->margin_top;
        if (self == "center") iy += std::max(0.0f, rh - c->height - c->margin_top - c->margin_bottom) / 2.0f;
        else if (self == "flex-end" || self == "end")
            iy += std::max(0.0f, rh - c->height - c->margin_top - c->margin_bottom);

        // `justify-items` is the item's default `justify-self`: anything other
        // than stretch makes the item fit-content instead of filling the track.
        // Laying it out at the full track width first left Google's logo
        // wrapper 1088px wide, so centring it inside the track did nothing and
        // the logo sat at the left edge.
        float place_w = span_w - c->margin_left - c->margin_right;
        if (!ji.empty() && ji != "normal" && ji != "stretch") {
            const float iw = intrinsic_width(*c);
            if (iw > 0) place_w = std::min(place_w, iw);
        }
        float ix = cell_x + c->margin_left;
        if (ji == "center")
            ix += std::max(0.0f, (span_w - place_w - c->margin_left - c->margin_right) / 2.0f);
        else if (ji == "end" || ji == "flex-end")
            ix += std::max(0.0f, span_w - place_w - c->margin_left - c->margin_right);
        layout_block(c, ix, iy, std::max(0.0f, place_w));
        c->x = ix;
        c->y = iy;
    }

    box->height = height;
    return box->height;
}

// Flex base size in border-box pixels: flex-basis wins over width, which wins
// over max-width, which wins over the content's intrinsic width.
float flex_base_width(const Box* c, float avail) {
    const std::string& fb = c->style.flex_basis;
    if (!fb.empty() && fb != "auto" && fb != "content") {
        const float v = css_len(fb, avail, -1);
        if (v >= 0) return to_border_box(c, v);
    }
    const float dw = declared_width(c, avail);
    if (dw >= 0) return dw;
    const std::string& mx = c->style.max_width;
    if (!mx.empty() && mx != "none") {
        const float m = css_len(mx, avail, -1);
        if (m > 0) return std::min(intrinsic_width(*c), to_border_box(c, m));
    }
    const float iw = intrinsic_width(*c);
    if (getenv("NW_DEBUG_BASE") && c->node && c->node->get_attr("class").find(getenv("NW_DEBUG_BASE")) != std::string::npos)
        std::fprintf(stderr, "[base] '%s' w='%s' fb='%s' maxw='%s' avail=%.1f -> %.1f\n",
                     c->node->get_attr("class").substr(0, 40).c_str(), c->style.width.c_str(),
                     fb.c_str(), c->style.max_width.c_str(), avail, iw);
    return iw;
}

float flex_base_height(const Box* c) {
    const float dh = declared_height(c);
    if (dh >= 0) return dh;
    // No declared height: the item is as tall as its content at the width it
    // will get. Laid out once by the caller, so its height is already known.
    return c->height + c->margin_top + c->margin_bottom;
}

// Offsets a finished subtree in place. Used by flex cross-axis alignment and by
// the relative-positioning pass: shifting only a root box leaves its children
// and text runs behind, which put the copy icon 1px above its own button.
static void shift_subtree(Box* b, float dx, float dy) {
    if (dx == 0 && dy == 0) return;
    b->x += dx;
    b->y += dy;
    for (TextBox& tb : b->textboxes) {
        tb.x += dx;
        tb.y += dy;
        tb.max_x += dx;
    }
    for (Box* c : b->children) shift_subtree(c, dx, dy);
}

// Row flex: bases come from flex-basis/width/intrinsic size, slack goes to
// flex-grow, deficits are taken from flex-shrink (never below min-content),
// and justify-content positions what is left. Handles wrapping.
void layout_flex_row(Box* box, float x, float y, float width) {
    box->x = x;
    box->y = y;
    box->width = width;

    const float inset_l = box->padding_left + box->border_width;
    const float inset_r = box->padding_right + box->border_width;
    const float inset_t = box->padding_top + box->border_width;
    const float content_x = x + inset_l;
    const float content_w = std::max(0.0f, width - inset_l - inset_r);
    const float col_gap = gap_of(box, true);

    struct Item {
        Box* box;
        float base = 0;      // border-box main size
        float min_main = 0;  // min-content floor when shrinking
        float grow = 0, shrink = 1;
        float ml = 0, mr = 0, mt = 0, mb = 0;
        bool auto_l = false, auto_r = false;   // `margin-*: auto`
        float main = 0;      // resolved main size
    };
    std::vector<Item> items;
    for (Box* c : box->children) {
        if (is_abs_pos(c)) continue;   // out of flow: placed by place_absolutes()
        Item it;
        it.box = c;
        it.base = std::max(0.0f, flex_base_width(c, content_w));
        it.min_main = std::min(it.base, intrinsic_width(*c));
        it.grow = css_px(c->style.flex_grow, 0);
        it.shrink = css_px(c->style.flex_shrink, 1);
        it.ml = css_px(c->style.margin_left, 0);
        it.mr = css_px(c->style.margin_right, 0);
        it.auto_l = c->style.margin_left == "auto";
        it.auto_r = c->style.margin_right == "auto";
        it.mt = css_px(c->style.margin_top, 0);
        it.mb = css_px(c->style.margin_bottom, 0);
        it.main = it.base;
        items.push_back(it);
    }

    // Wrap into lines: greedy fill up to the content width.
    const bool wrap = box->style.flex_wrap == "wrap" || box->style.flex_wrap == "wrap-reverse";
    std::vector<std::vector<size_t>> lines;
    {
        std::vector<size_t> line;
        float used = 0;
        for (size_t i = 0; i < items.size(); ++i) {
            const float outer = items[i].base + items[i].ml + items[i].mr;
            const float extra = (line.empty() ? 0.0f : col_gap) + outer;
            if (wrap && !line.empty() && used + extra > content_w + 0.5f) {
                lines.push_back(line);
                line.clear();
                used = 0;
            }
            used += (line.empty() ? 0.0f : col_gap) + outer;
            line.push_back(i);
        }
        if (!line.empty()) lines.push_back(line);
    }

    float cursor_y = y + inset_t;
    float total_h = 0;
    const std::string justify = box->style.justify_content;
    for (auto& line : lines) {
        float used = 0;
        for (size_t k = 0; k < line.size(); ++k) {
            const Item& it = items[line[k]];
            used += it.base + it.ml + it.mr + (k ? col_gap : 0.0f);
        }
        const float slack = content_w - used;
        float grow_sum = 0, shrink_scaled = 0;
        for (size_t i : line) {
            grow_sum += items[i].grow;
            shrink_scaled += items[i].shrink * items[i].base;
        }
        if (slack > 0 && grow_sum > 0) {
            for (size_t i : line) {
                float add = slack * items[i].grow / grow_sum;
                items[i].main = clamp_width(items[i].box, items[i].base + add, content_w);
            }
        } else if (slack < 0 && shrink_scaled > 0) {
            // Weight the deficit by flex-shrink * base size, and stop an item at
            // its min-content width instead of letting text be crushed to zero.
            float deficit = -slack;
            for (size_t i : line) {
                float want = deficit * (items[i].shrink * items[i].base) / shrink_scaled;
                float got = std::min(want, std::max(0.0f, items[i].main - items[i].min_main));
                items[i].main -= got;
            }
        }

        float x_off = 0, extra_gap = 0;
        const float after = content_w - used;  // recomputed below for grown lines
        (void)after;
        float line_used = 0;
        for (size_t k = 0; k < line.size(); ++k)
            line_used += items[line[k]].main + items[line[k]].ml + items[line[k]].mr + (k ? col_gap : 0.0f);
        const float rest = content_w - line_used;
        // `margin-left/right: auto` eats the positive free space before
        // justify-content ever sees it — that is how `ms-auto` / `mx-auto`
        // push a nav group to the far edge.
        int auto_count = 0;
        for (size_t i : line) {
            if (items[i].auto_l) ++auto_count;
            if (items[i].auto_r) ++auto_count;
        }
        float auto_share = 0;
        if (auto_count > 0 && rest > 0.5f) auto_share = rest / static_cast<float>(auto_count);
        if (auto_count == 0 && grow_sum == 0 && rest > 0 && !line.empty()) {
            const float n = static_cast<float>(line.size());
            if (justify == "center") x_off = rest / 2.0f;
            else if (justify == "flex-end" || justify == "end" || justify == "right") x_off = rest;
            else if (justify == "space-between" && line.size() > 1) extra_gap = rest / (n - 1);
            else if (justify == "space-around") { extra_gap = rest / n; x_off = extra_gap / 2.0f; }
            else if (justify == "space-evenly") { extra_gap = rest / (n + 1); x_off = extra_gap; }
        }

        float cx = content_x + x_off;
        float line_h = 0;
        for (size_t k = 0; k < line.size(); ++k) {
            Item& it = items[line[k]];
            cx += (k ? col_gap + extra_gap : 0.0f) + it.ml;
            if (it.auto_l) cx += auto_share;
            layout_block(it.box, cx, cursor_y + it.mt, std::max(0.0f, it.main), true);
            cx += it.main + it.mr;
            if (it.auto_r) cx += auto_share;
            line_h = std::max(line_h, it.box->height + it.mt + it.mb);
        }

        // A single-line nowrap flex container aligns its items inside the
        // container's *inner* height, not inside the content height. That is
        // what centres a 16px icon in a 24px button whose height comes from
        // `aspect-ratio: 1` — without it the icon sits on the top edge.
        const float dh_line = declared_height(box);
        float def_h = dh_line;
        if (def_h < 0) {
            const float ar_h = parse_aspect_ratio(box->style.aspect_ratio);
            if (ar_h > 0)
                def_h = content_w / ar_h + box->padding_top + box->padding_bottom +
                        2 * box->border_width;
        }
        if (!wrap && def_h >= 0) {
            const float inner_h = def_h - box->padding_top - box->padding_bottom -
                                  2 * box->border_width;
            if (inner_h > line_h) line_h = inner_h;
        }

        if (std::getenv("NW_DEBUG_FLEX")) {
            std::string tag = "(anon)";
            if (box->node && box->node->type == NodeType::Element) {
                tag = box->node->tag;
                const std::string cls = box->node->get_attr("class");
                if (!cls.empty()) tag += "." + cls.substr(0, 26);
            }
            std::fprintf(stderr, "[flexrow '%.34s' w=%.0f items=%zu line_h=%.1f]\n", tag.c_str(), width,
                         line.size(), line_h);
            for (size_t k = 0; k < line.size(); ++k) {
                const Item& q = items[line[k]];
                std::string t = "(anon)";
                if (q.box->node && q.box->node->type == NodeType::Element) {
                    t = q.box->node->tag;
                    const std::string cls = q.box->node->get_attr("class");
                    if (!cls.empty()) t += "." + cls.substr(0, 20);
                }
                std::fprintf(stderr, "   item '%.30s' base=%.1f main=%.1f h=%.1f mt=%.1f mb=%.1f\n", t.c_str(),
                             q.base, q.main, q.box->height, q.mt, q.mb);
            }
        }
        // Cross-axis alignment inside the line. `stretch` (the default) gives
        // auto-height items the full line height, which is what makes cards and
        // buttons in a nav row line up.
        const std::string ai = box->style.align_items;
        for (size_t k = 0; k < line.size(); ++k) {
            Item& it = items[line[k]];
            Box* c = it.box;
            const std::string self = (c->style.align_self.empty() || c->style.align_self == "auto")
                                         ? ai : c->style.align_self;
            const float free = line_h - (c->height + it.mt + it.mb);
            // Move the whole subtree: shifting only the box leaves its children
            // and text runs at the pre-alignment y, which put the copy icon one
            // pixel above its own button.
            if (self == "center") shift_subtree(c, 0, std::max(0.0f, free) / 2.0f);
            else if (self == "flex-end" || self == "end") shift_subtree(c, 0, std::max(0.0f, free));
            else if (self == "stretch" && declared_height(c) < 0) c->height = std::max(c->height, line_h - it.mt - it.mb);
        }
        cursor_y += line_h;
        total_h += line_h;
        if (&line != &lines.back()) total_h += gap_of(box, false);
    }
    total_h += gap_of(box, false) * static_cast<float>(lines.empty() ? 0 : lines.size() - 1);
    box->height = total_h + box->padding_top + box->padding_bottom + 2 * box->border_width;
    const float dh = declared_height(box);
    if (dh >= 0) box->height = dh;
    else {
        // `aspect-ratio` sizes the axis left auto, the same way the block path
        // does; a flex box (`btn-icon`) relies on it for its height.
        const float ar = parse_aspect_ratio(box->style.aspect_ratio);
        const float inner_w = width - box->padding_left - box->padding_right - 2 * box->border_width;
        if (ar > 0 && inner_w > 0)
            box->height = inner_w / ar + box->padding_top + box->padding_bottom +
                          2 * box->border_width;
    }
}

// Column flex: main axis is vertical. Children are measured first (with an
// auto height), then flex-grow hands out the leftover main size and
// justify-content positions the stack inside the container.
void layout_flex_column(Box* box, float x, float y, float width) {
    box->x = x;
    box->y = y;
    box->width = width;

    const float inset_l = box->padding_left + box->border_width;
    const float inset_r = box->padding_right + box->border_width;
    const float inset_t = box->padding_top + box->border_width;
    const float inset_b = box->padding_bottom + box->border_width;
    const float content_x = x + inset_l;
    const float content_w = std::max(0.0f, width - inset_l - inset_r);
    const float row_gap = gap_of(box, false);

    const std::string ai = box->style.align_items;

    // Absolutely positioned children are out of flow: they are placed once by
    // place_absolutes(). Treating them as column items pushed every label down a
    // row (Codex's `.cdx-radio` is a column flex whose input and icon are both
    // absolute, so each option was 62px tall with its text on a second line).
    std::vector<Box*> flow;
    for (Box* c : box->children)
        if (!is_abs_pos(c)) flow.push_back(c);

    // Measure pass: lay every child out at its cross-axis width so we know its
    // natural height, then place them properly in the second pass.
    std::vector<float> ml, mr, mt, mb, grow, main_h;
    float total = 0;
    for (Box* c : flow) {
        float cw = content_w;
        const std::string self = (c->style.align_self.empty() || c->style.align_self == "auto") ? ai : c->style.align_self;
        const float dw = declared_width(c, content_w);
        if (dw >= 0) cw = dw;
        else if (self != "stretch") cw = content_w;  // measured below at intrinsic width
        const float m_l = css_px(c->style.margin_left, 0), m_r = css_px(c->style.margin_right, 0);
        layout_block(c, content_x + m_l, y, std::max(0.0f, cw - m_l - m_r));
        if (dw < 0 && self != "stretch") {
            // Cross-axis alignment on an auto-width item shrink-wraps it.
            const float iw = std::min(content_w, intrinsic_width(*c) + m_l + m_r);
            if (iw < cw - 0.5f) {
                cw = iw;
                layout_block(c, content_x + m_l, y, std::max(0.0f, cw - m_l - m_r));
            }
        }
        const float h = declared_height(c) >= 0 ? declared_height(c) : c->height;
        ml.push_back(m_l);
        mr.push_back(m_r);
        mt.push_back(css_px(c->style.margin_top, 0));
        mb.push_back(css_px(c->style.margin_bottom, 0));
        grow.push_back(css_px(c->style.flex_grow, 0));
        main_h.push_back(h);
        total += mt.back() + h + mb.back();
    }
    if (!flow.empty()) total += row_gap * static_cast<float>(flow.size() - 1);

    const float declared_h = declared_height(box);
    const bool fixed_main = declared_h >= 0;
    float content_h = fixed_main ? std::max(0.0f, declared_h - inset_t - inset_b) : total;

    // flex-grow only has meaning when the container has a definite main size.
    float grow_sum = 0;
    for (float g : grow) grow_sum += g;
    if (fixed_main && total < content_h && grow_sum > 0) {
        const float slack = content_h - total;
        for (size_t i = 0; i < main_h.size(); ++i) main_h[i] += slack * grow[i] / grow_sum;
    }

    float cursor = y + inset_t;
    if (fixed_main && total < content_h) {
        float used = 0;
        for (size_t i = 0; i < main_h.size(); ++i) used += mt[i] + main_h[i] + mb[i];
        used += row_gap * static_cast<float>(flow.empty() ? 0 : flow.size() - 1);
        const float rest = content_h - used;
        const std::string j = box->style.justify_content;
        if (j == "center") cursor += rest / 2.0f;
        else if (j == "flex-end" || j == "end") cursor += rest;
        else if (j == "space-between" && flow.size() > 1) {
            /* distributed as extra gap below */
        }
    }
    const float extra_gap = [&] {
        if (!fixed_main || flow.size() < 2) return 0.0f;
        float used = 0;
        for (size_t i = 0; i < main_h.size(); ++i) used += mt[i] + main_h[i] + mb[i];
        used += row_gap * static_cast<float>(flow.size() - 1);
        const float rest = content_h - used;
        if (rest <= 0) return 0.0f;
        const std::string j = box->style.justify_content;
        const float n = static_cast<float>(flow.size());
        if (j == "space-between") return rest / (n - 1);
        if (j == "space-around") return rest / n;
        if (j == "space-evenly") return rest / (n + 1);
        return 0.0f;
    }();
    if (box->style.justify_content == "space-around" && extra_gap > 0) cursor += extra_gap / 2.0f;

    for (size_t i = 0; i < flow.size(); ++i) {
        Box* c = flow[i];
        const std::string self = (c->style.align_self.empty() || c->style.align_self == "auto") ? ai : c->style.align_self;
        float cw = content_w;
        float dw = declared_width(c, content_w);
        if (dw >= 0) cw = dw;
        else if (self != "stretch")
            cw = std::min(content_w, intrinsic_width(*c) + ml[i] + mr[i]);  // shrink-wrap
        // max-width clamps a declared width too, and the clamped width is what
        // crossorigin alignment must centre. Bootstrap's ad slot is
        // width:100%; max-width:400px inside a column flex container: laying it
        // out 1411-wide-then-clamped left it flush against the container edge.
        const std::string& mx = c->style.max_width;
        if (!mx.empty() && mx != "none") {
            const float m = css_len(mx, content_w, -1);
            if (m > 0) cw = std::min(cw, to_border_box(c, m));
        }
        cursor += mt[i];
        float cx = content_x + ml[i];
        if (self != "stretch") {
            if (self == "center") cx = content_x + (content_w - cw) / 2.0f + ml[i];
            else if (self == "flex-end" || self == "end") cx = content_x + content_w - cw + ml[i];
        }
        layout_block(c, cx, cursor, std::max(0.0f, cw - ml[i] - mr[i]), dw >= 0);
        if (main_h[i] > 0 && std::abs(main_h[i] - c->height) > 0.5f) c->height = main_h[i];
        cursor += c->height + mb[i] + row_gap + extra_gap;
    }

    box->height = fixed_main ? declared_h : (cursor - row_gap - extra_gap - y - inset_b + inset_t);
    if (!fixed_main) box->height = (cursor - row_gap - extra_gap) - y + box->padding_bottom + box->border_width;
}

// Minimal table layout: rows laid out horizontally, columns split evenly across
// the table's content width, row height = tallest cell. Enough for infoboxes and
// simple data tables; colspan/rowspan and border-collapse are not modelled.
void layout_table(Box* box, float x, float y, float width) {
    box->x = x;
    box->y = y;
    box->width = width;
    const float inset_l = box->padding_left + box->border_width;
    const float inset_r = box->padding_right + box->border_width;
    const float content_x = x + inset_l;
    const float content_w = std::max(0.0f, width - inset_l - inset_r);

    std::vector<Box*> rows;
    for (Box* c : box->children) {
        if (c->style.display == "table-row") {
            rows.push_back(c);
        } else if (c->style.display == "table-row-group") {
            for (Box* r : c->children)
                if (r->style.display == "table-row") rows.push_back(r);
        }
    }
    if (rows.empty()) {
        // No rows: stack the children (block flow) instead of calling
        // layout_block(), which would dispatch back into layout_table forever.
        float cy = y + box->padding_top + box->border_width;
        for (Box* c : box->children) {
            layout_block(c, content_x, cy, content_w, true);
            cy += c->height + c->margin_top + c->margin_bottom;
        }
        box->height = cy - y + box->padding_bottom;
        return;
    }

    size_t ncols = 1;
    for (Box* r : rows) {
        size_t cells = 0;
        for (Box* c : r->children)
            if (c->style.display == "table-cell") ++cells;
        ncols = std::max(ncols, cells);
    }
    const float col_w = content_w / static_cast<float>(ncols);
    float cursor_y = y + box->padding_top + box->border_width;
    for (Box* r : rows) {
        r->x = content_x;
        r->y = cursor_y;
        r->width = content_w;
        float cx = content_x;
        float row_h = 0;
        size_t col = 0;
        for (Box* c : r->children) {
            if (c->style.display != "table-cell") continue;
            layout_block(c, cx, cursor_y, col_w, true);
            row_h = std::max(row_h, c->height + c->margin_top + c->margin_bottom);
            cx += col_w;
            ++col;
        }
        r->height = row_h;
        cursor_y += row_h;
    }
    box->height = cursor_y - y + box->padding_bottom;
}

void layout_block(Box* box, float x, float y, float width, bool width_final) {
    ++g_layout_calls;
    if (box->style.display == "table") {
        layout_table(box, x, y, width);
        return;
    }
    // Anonymous boxes only ever hold inline content: flow it, never stack it.
    if (box->kind == BoxKind::Anonymous) {
        box->x = x;
        box->y = y;
        box->width = width;
        box->height = layout_inline(*box, x, y, width);
        return;
    }

    // An inline-level box can still reach layout_block as a *flex item*: every
    // child of a flex container is an item, `<span>` and `<a>` included. Flow
    // its inline content instead of stacking the children as blocks, which
    // returns height 0 and drops the text.
    // Inline-level boxes flow their content as one line, but `inline-block`
    // still honours its own width/height/padding — a 180x60 button with
    // `height:60px` was laid out 21px tall and could not be hit-tested because
    // the declared sizes were dropped here.
    if (box->kind == BoxKind::Inline) {
        const float pad_l = box->padding_left + box->border_width;
        const float pad_r = box->padding_right + box->border_width;
        const float pad_t = box->padding_top + box->border_width;
        const float pad_b = box->padding_bottom + box->border_width;
        float w = width;
        const float declared_w = css_len(box->style.width, width, -1);
        if (declared_w >= 0) w = std::min(width, to_border_box(box, declared_w));
        else {
            const float iw = to_border_box(box, intrinsic_width(*box));
            if (iw > 0) w = std::min(width, iw);
        }
        box->x = x;
        box->y = y;
        box->width = w;
        box->height = layout_inline(*box, x + pad_l, y + pad_t, std::max(0.0f, w - pad_l - pad_r)) +
                      pad_t + pad_b;
        const float dh = declared_height(box);
        if (dh >= 0) box->height = dh;
        else {
            const float ar = parse_aspect_ratio(box->style.aspect_ratio);
            if (ar > 0 && w > 0) box->height = w / ar;
        }
        return;
    }

    // <svg> is replaced content too: its width/height attributes (or the
    // viewBox aspect ratio) define the box. Without this the Bootstrap
    // navbar logo collapsed to zero height and the whole brand vanished.
    if (box->node && box->node->type == NodeType::Element && box->node->tag == "svg") {
        // `width:100%` on an inline <svg> resolves against the containing block,
        // not against zero. Parsing the percentage with css_px() returned 0 and
        // every Google icon fell back to the replaced-element default 300x300,
        // painting a 20px magnifier as a 300px black glyph over the search box.
        float w = css_len(box->style.width, width, -1);
        if (w < 0) w = 0;
        if (w <= 0) w = css_px(box->node->get_attr("width"), 0);
        // A percentage height in an auto-height parent is `auto`: let the
        // viewBox aspect ratio derive it instead of treating it as 0.
        float h = 0;
        if (!box->style.height.empty() && box->style.height != "auto" &&
            box->style.height.find('%') == std::string::npos)
            h = css_px(box->style.height, 0);
        if (h <= 0) h = css_px(box->node->get_attr("height"), 0);
        float vw = 0, vh = 0;
        {
            std::string vb = box->node->get_attr("viewBox");
            if (vb.empty()) vb = box->node->get_attr("viewbox");
            if (!vb.empty()) {
                float v[4] = {0, 0, 0, 0};
                int n = std::sscanf(vb.c_str(), "%f%*[ ,]%f%*[ ,]%f%*[ ,]%f", &v[0], &v[1], &v[2], &v[3]);
                if (n == 4 && v[2] > 0 && v[3] > 0) { vw = v[2]; vh = v[3]; }
            }
        }
        if (w <= 0 && h > 0 && vh > 0) w = h * vw / vh;
        if (h <= 0 && w > 0 && vw > 0) h = w * vh / vw;
        // SVG2: an outermost <svg> with `auto` width/height is 100% of its
        // containing block, not the 300x300 replaced default. Chromium measures
        // a 24px icon slot's unspecified svg at 24x24 and a body-level one at
        // the body width; the 300 default painted Google's app-grid icon at
        // 300px over the page.
        if (w <= 0) w = width;
        if (h <= 0) h = vw > 0 ? w * vh / vw : w;
        box->x = x;
        box->y = y;
        box->width = w;
        box->height = h;
        return;
    }

    if (!box->image_url.empty()) {
        const auto t_img0 = std::chrono::steady_clock::now();
        const Image* img = load_image(box->image_url);
        if (std::getenv("NW_DEBUG_IMG")) {
            const double ms = std::chrono::duration<double, std::milli>(
                                  std::chrono::steady_clock::now() - t_img0).count();
            if (ms > 20.0)
                std::fprintf(stderr, "[img] %.1fms %s\n", ms, box->image_url.substr(0, 100).c_str());
        }
        // An explicit `width:0;height:0` is a zero-size box, not "auto": Google
        // hides a UI icon with `.UKU4Cf{visibility:hidden;height:0;width:0}` and
        // falling back to the bitmap's natural size pushed the real icon 24px
        // down, painting two keyboards.
        auto spec_is_zero = [](const std::string& v) {
            size_t a = 0, b = v.size();
            while (a < b && std::isspace(static_cast<unsigned char>(v[a]))) ++a;
            while (b > a && std::isspace(static_cast<unsigned char>(v[b - 1]))) --b;
            const std::string s = v.substr(a, b - a);
            return s == "0" || s == "0px";
        };
        const bool zero_w = spec_is_zero(box->style.width);
        const bool zero_h = spec_is_zero(box->style.height);
        if (zero_w || zero_h) {
            box->x = x;
            box->y = y;
            box->width = zero_w ? 0.0f : css_len(box->style.width, width, 0);
            box->height = zero_h ? 0.0f : css_px(box->style.height, 0);
            return;
        }
        // Percentage widths resolve against the available inline size, which is
        // how `img { width: 100% }` fills a card.
        float w = css_len(box->style.width, width, 0);
        if (w <= 0) w = css_px(box->node->get_attr("width"), 0);
        float h = css_px(box->style.height, 0);
        if (h <= 0) h = css_px(box->node->get_attr("height"), 0);
        // One specified dimension keeps the intrinsic aspect ratio. Sizing the
        // free axis from the natural size instead squashed logos: a 250x100 mark
        // in a `height:30px; width:auto` slot painted 250x30.
        const float ar_css = parse_aspect_ratio(box->style.aspect_ratio);
        if (img && img->width > 0 && img->height > 0) {
            // `aspect-ratio` overrides the bitmap's own ratio for the free axis
            // (object-fit still decides how the pixels fill that box).
            const float ar = ar_css > 0 ? ar_css
                                        : static_cast<float>(img->width) / static_cast<float>(img->height);
            if (w > 0 && h <= 0) h = w / ar;
            else if (h > 0 && w <= 0) w = h * ar;
        }
        if (w <= 0 && img) w = static_cast<float>(img->width);
        if (h <= 0 && img && w > 0) h = w * static_cast<float>(img->height) / img->width;
        if (width > 0 && w > width) {
            const float s = width / w;
            w *= s;
            h *= s;
        }
        box->x = x;
        box->y = y;
        box->width = w;
        box->height = h;
        return;
    }

    if (is_grid(box)) {
        // A grid container resolves its own outer width first, like a flex one
        // (`.container`, `mx-auto` columns, `width:100%; max-width:...`).
        float gx = x, gw = width;
        if (!width_final) {
            const float dw = declared_width(box, width);
            if (dw >= 0) gw = std::min(gw, dw);
        }
        gw = clamp_width(box, gw, width);
        if (!width_final) {
            const bool al = box->style.margin_left == "auto";
            const bool ar = box->style.margin_right == "auto";
            const float extra = width - gw;
            if (extra > 0 && (al || ar)) {
                if (al && ar) gx += extra / 2.0f;
                else if (al) gx += extra;
            }
        }
        layout_grid(box, gx, y, gw);
        return;
    }

    if (is_flex(box)) {
        // A flex container still honours its own `width` / `max-width` and
        // `margin: auto` (Bootstrap's `lg:col-10 mx-auto` hero column); only
        // the *contents* are flex items.
        float fx = x, fw = width;
        if (!width_final) {
            const float dw = declared_width(box, width);
            if (dw >= 0) fw = std::min(fw, dw);
        }
        fw = clamp_width(box, fw, width);
        if (!width_final) {
            const bool al = box->style.margin_left == "auto";
            const bool ar = box->style.margin_right == "auto";
            const float extra = width - fw;
            if (extra > 0 && (al || ar)) {
                if (al && ar) fx += extra / 2.0f;
                else if (al) fx += extra;
            }
        }
        x = fx;
        width = fw;
        if (box->style.display == "inline-flex") {
            // An inline-flex box is inline-level: it shrink-wraps to its
            // content instead of filling the parent, then re-lays out at the
            // intrinsic width (Chromium does the same for .badge pills).
            if (is_flex_row(box)) layout_flex_row(box, x, y, width);
            else layout_flex_column(box, x, y, width);
            // Only when the width is auto: `width:100%` on an inline-flex
            // (the navbar search trigger) is a real size, and shrink-wrapping it
            // to the label's intrinsic width cut the field to half its width.
            const bool width_auto = box->style.width.empty() || box->style.width == "auto";
            const float iw = width_auto ? std::min(width, intrinsic_width(*box)) : 0.0f;
            if (iw > 0 && iw < box->width - 0.5f) {
                if (is_flex_row(box)) layout_flex_row(box, x, y, iw);
                else layout_flex_column(box, x, y, iw);
            }
            return;
        }
        if (is_flex_row(box)) layout_flex_row(box, x, y, width);
        else layout_flex_column(box, x, y, width);
        return;
    }

    // `width` / `max-width` + `margin: auto` is how every Bootstrap container
    // and docs column gets centred, so resolve those before flowing children.
    float bx = x;
    float bw = width;
    // declared_width() already folds in box-sizing and max/min-width, so a
    // border-box `width: 100%` with padding no longer overflows its parent.
    const float dw = width_final ? -1.0f : declared_width(box, width);
    if (dw >= 0) bw = std::min(bw, dw);
    bw = clamp_width(box, bw, width);
    if (!width_final) {
        const bool auto_l = box->style.margin_left == "auto";
        const bool auto_r = box->style.margin_right == "auto";
        const float extra = width - bw;
        if (extra > 0 && (auto_l || auto_r)) {
            if (auto_l && auto_r) bx += extra / 2.0f;
            else if (auto_l) bx += extra;
        }
    }

    box->x = bx;
    box->y = y;
    box->width = bw;
    box->height = 0;

    // Children live in the content box, so horizontal padding/border insets them.
    const float content_x = bx + box->padding_left + box->border_width;
    float content_w = std::max(0.0f, bw - box->padding_left - box->padding_right -
                                            2 * box->border_width);

    const float inner_top = y + box->padding_top + box->border_width;

    // Flowing the children is a repeatable step: a grid container centres its
    // content only after its natural height is known, and the second pass has to
    // lay the inline runs out again at the new offset — moving finished boxes
    // left the glyphs behind at the old position (the hero was painted twice).
    auto flow_children = [&](float start_y, float dx) -> float {
        float cy = start_y;
        // Vertical margins between siblings collapse to the larger of the two
        // (CSS 2.1 §8.3.1); without this, unstyled documents come out too tall.
        float pending_margin = 0;
        bool first_child = true;
        const float cx = content_x + dx;
        for (Box* child : box->children) {
            if (is_abs_pos(child)) continue;   // out of flow: placed by place_absolutes()
            if (child->kind == BoxKind::Anonymous) {
                cy += collapse_margin(first_child ? 0.0f : pending_margin, 0);
                pending_margin = 0;
                first_child = false;
                const float h = layout_inline(*child, cx, cy, content_w);
                child->x = cx;
                child->y = cy;
                child->width = content_w;
                child->height = h;
                cy += h;
                continue;
            }
            float inset = collapse_margin(first_child ? 0.0f : pending_margin, child->margin_top);
            // Parent/first-child collapsing: a child's top margin escapes its parent
            // when the parent has no top padding/border, so it overlaps the margin
            // the parent already contributed instead of stacking on top of it.
            if (first_child && box->padding_top == 0 && box->border_width == 0) {
                inset = std::max(0.0f, child->margin_top - box->margin_top);
            }
            if (const char* dbg = std::getenv("NW_DEBUG_PLACE")) {
                const std::string pcls = box->node ? box->node->get_attr("class") : std::string();
                const std::string ccls = child->node ? child->node->get_attr("class") : std::string();
                if (pcls.find(dbg) != std::string::npos)
                    std::fprintf(stderr, "place .%s > .%s cy=%.2f mt=%.2f mb=%.2f inset=%.2f\n",
                                 pcls.substr(0, 32).c_str(), ccls.substr(0, 32).c_str(), cy,
                                 child->margin_top, child->margin_bottom, inset);
            }
            cy += inset;
            first_child = false;
            pending_margin = child->margin_bottom;
            child->x = cx + child->margin_left;
            layout_block(child, cx + child->margin_left, cy,
                         std::max(0.0f, content_w - child->margin_left - child->margin_right));
            cy += child->height;
        }
        return cy + pending_margin;
    };

    // Height rules in one place: content height, then the declared `height`
    // (the hero uses calc(100vh - offset) to fill the viewport), `aspect-ratio`
    // for an auto axis, then max/min. A scroll port runs it twice — once to learn
    // whether it overflows, once after reserving the scrollbar's width.
    auto apply_height = [&](float flow_bottom) {
        box->height = (flow_bottom - y) + box->padding_bottom + box->border_width;
        const float dh_inner = declared_height(box);
        if (dh_inner >= 0) {
            box->height = dh_inner;
        } else {
            const float ar = parse_aspect_ratio(box->style.aspect_ratio);
            const float inner_w =
                bw - box->padding_left - box->padding_right - 2 * box->border_width;
            if (ar > 0 && inner_w > 0) {
                box->height = inner_w / ar + box->padding_top + box->padding_bottom +
                              2 * box->border_width;
            }
        }
        if (!box->style.max_height.empty() && box->style.max_height != "none") {
            const float h = css_len(box->style.max_height, g_viewport_height, -1);
            if (h > 0) box->height = std::min(box->height, h);
        }
        if (!box->style.min_height.empty() && box->style.min_height != "auto") {
            const float h = css_len(box->style.min_height, g_viewport_height, -1);
            if (h > 0) box->height = std::max(box->height, h);
        }
    };

    float cy = flow_children(inner_top, 0);
    apply_height(cy);
    const float dh = declared_height(box);

    // ---- scroll ports -------------------------------------------------------
    // `overflow-y: scroll|auto` on a box with a definite height is a scroll port,
    // not a clipper: the content keeps its full extent, the box keeps its used
    // height, and the classic 15px scrollbar takes width from the content box
    // (Chromium on Linux lays a 1280-wide window out at 1265 for the same
    // reason). Reserving it means one extra flow pass at the narrower width.
    {
        const std::string& ovy = box->style.overflow_y;
        const bool wants_scroll = (ovy == "scroll" || ovy == "auto");
        const bool definite = dh >= 0 ||
                              (!box->style.max_height.empty() && box->style.max_height != "none");
        if (wants_scroll && definite && bw > 40) {
            const float pad_border = box->padding_top + box->padding_bottom + 2 * box->border_width;
            float client_h = std::max(0.0f, box->height - pad_border);
            float extent = (cy - inner_top) + box->padding_bottom;
            const bool overflows = extent > client_h + 0.5f;
            if (ovy == "scroll" || overflows) {
                content_w = std::max(0.0f, content_w - 15.0f);
                cy = flow_children(inner_top, 0);
                apply_height(cy);
                client_h = std::max(0.0f, box->height - pad_border);
                extent = (cy - inner_top) + box->padding_bottom;
                box->scroll_port = true;
                box->client_h = client_h;
                box->content_h = extent;
                float max_scroll = std::max(0.0f, extent - client_h);
                if (box->node) {
                    Node* n = const_cast<Node*>(box->node);
                    n->is_scroll_port = true;
                    n->scroll_h = extent;
                    n->client_h = client_h;
                    n->client_w = std::max(0.0f, box->width - 2 * box->border_width);
                    n->scroll_y = std::min(std::max(0.0f, n->scroll_y), max_scroll);
                    box->scroll_y = n->scroll_y;
                }
            }
        }
    }
    if (box->node && box->node->type == NodeType::Element && box->node->tag == "iframe" &&
        box->width > 0 && box->height > 0) {
        box->frame_base = g_frame_base;
        build_frame(box);
    }

}

const Node* find_first(const Node* n, const char* tag) {
    if (n->type == NodeType::Element && n->tag == tag) return n;
    for (auto& c : n->children) {
        if (const Node* hit = find_first(c.get(), tag)) return hit;
    }
    return nullptr;
}

}  // namespace

// Resolve `left`/`top`/`width` against the containing block; percentages are
// relative to its width, `auto` keeps the natural value.
static float cb_len(const std::string& v, float ref, float fallback) {
    if (v.empty() || v == "auto") return fallback;
    if (v.back() == '%') return ref * std::atof(v.c_str()) / 100.0f;
    return css_px(v, fallback);
}

// Place one out-of-flow box inside its containing block and lay it out there.
// `left`/`top` win when both sides are given; otherwise the box is anchored to
// `right`/`bottom`, which is how fixed footers and side drawers are written.
static void place_absolute(Box* c, float cbx, float cby, float cbw, float cbh) {
    float w = cb_len(c->style.width, cbw, 0);
    if (w <= 0) w = intrinsic_width(*c);
    float x = cbx;
    const bool has_left = !c->style.left.empty() && c->style.left != "auto";
    const bool has_right = !c->style.right.empty() && c->style.right != "auto";
    // `left:0; right:0; margin:auto` with a definite width centres the box in the
    // containing block — that is how a modal <dialog> is centred in Chromium's UA
    // sheet (`inset:0; margin:auto`), and how `mx-auto` overlays are written.
    const bool auto_mx = c->style.margin_left == "auto" || c->style.margin_right == "auto";
    // `left:0; right:0` with `width:auto` fills the containing block — that is
    // how fixed bars and stretched overlays are written.
    const bool width_auto = c->style.width.empty() || c->style.width == "auto";
    if (width_auto && has_left && has_right && !auto_mx) {
        w = std::max(0.0f, cbw - cb_len(c->style.left, cbw, 0) - cb_len(c->style.right, cbw, 0) -
                               css_px(c->style.margin_left, 0) - css_px(c->style.margin_right, 0));
    }
    if (has_left && has_right && auto_mx) {
        x = cbx + (cbw - w) / 2.0f;
    } else if (has_left) {
        x = cbx + cb_len(c->style.left, cbw, 0) + css_px(c->style.margin_left, 0);
    } else if (has_right) {
        x = cbx + cbw - cb_len(c->style.right, cbw, 0) - w - css_px(c->style.margin_right, 0);
    }

    const bool has_top = !c->style.top.empty() && c->style.top != "auto";
    const bool has_bottom = !c->style.bottom.empty() && c->style.bottom != "auto";
    const bool auto_my = c->style.margin_top == "auto" || c->style.margin_bottom == "auto";
    float y = cby + (has_top ? cb_len(c->style.top, cbh, 0) : 0) + css_px(c->style.margin_top, 0);
    layout_block(c, x, y, std::max(0.0f, w), true);
    if (has_top && has_bottom && auto_my && c->height < cbh) {
        // Vertical centring needs the height, which only exists after layout.
        shift_subtree(c, 0, (cby + (cbh - c->height) / 2.0f) - c->y);
    } else if (!has_top && has_bottom) {
        // The height was only known after layout, so anchor now.
        const float target = cby + cbh - cb_len(c->style.bottom, cbh, 0) - c->height -
                             css_px(c->style.margin_bottom, 0);
        shift_subtree(c, 0, target - c->y);
    }
}

// `position: relative`: the box keeps its flow slot and its painted subtree is
// offset by left/top (or the negation of right/bottom).
static void apply_relative_offset(Box* c) {
    float dx = 0, dy = 0;
    const ComputedStyle& s = c->style;
    if (!s.left.empty() && s.left != "auto") dx = css_len(s.left, c->width, 0);
    else if (!s.right.empty() && s.right != "auto") dx = -css_len(s.right, c->width, 0);
    if (!s.top.empty() && s.top != "auto") dy = css_len(s.top, g_viewport_height, 0);
    else if (!s.bottom.empty() && s.bottom != "auto") dy = -css_len(s.bottom, g_viewport_height, 0);
    shift_subtree(c, dx, dy);
}

// Walk the finished tree: every abs child is positioned against the nearest
// positioned ancestor's *content* box; `fixed` is positioned against the
// viewport itself. `sticky` stays in flow (a static render is scroll 0, where a
// sticky box has not been pushed yet) and is only noted, never displaced.
static void place_absolutes(Box* b, float cbx, float cby, float cbw, float cbh) {
    for (Box* c : b->children) {
        if (c->style.position == "fixed") {
            place_absolute(c, 0, 0, g_viewport_width,
                           g_viewport_height > 0 ? g_viewport_height : b->height);
        } else if (is_abs_pos(c)) {
            place_absolute(c, cbx, cby, cbw, cbh);
        }
        if (c->style.position == "relative") apply_relative_offset(c);
        if (is_positioned(c)) {
            place_absolutes(c, c->x + c->border_left, c->y + c->border_top,
                            c->width - 2 * c->border_width, c->height - 2 * c->border_width);
        } else {
            place_absolutes(c, cbx, cby, cbw, cbh);
        }
    }
}

namespace {
const Box* find_modal_box(const Box* b) {
    if (!b) return nullptr;
    if (b->node && b->node->type == NodeType::Element &&
        b->node->get_attr("data-nw-modal") == "1")
        return b;
    for (const Box* c : b->children)
        if (const Box* m = find_modal_box(c)) return m;
    return nullptr;
}

bool node_is_inside(const Node* n, const Node* ancestor) {
    for (const Node* p = n; p; p = p->parent)
        if (p == ancestor) return true;
    return false;
}
}  // namespace

const Box* box_at_modal(const Box* root, float x, float y, float scroll_y) {
    const Box* hit = box_at(root, x, y, scroll_y);
    const Box* modal = find_modal_box(root);
    if (std::getenv("NW_DEBUG_MODAL"))
        std::fprintf(stderr, "[modal] hit=%s modal=%s\n",
                     hit && hit->node ? hit->node->tag.c_str() : "-",
                     modal && modal->node ? modal->node->tag.c_str() : "-");
    if (!modal || !modal->node) return hit;
    // Inside the dialog: normal hit testing. Outside it (the ::backdrop): the
    // click belongs to the dialog so a "click outside to close" handler fires.
    if (hit && hit->node && node_is_inside(hit->node, modal->node)) return hit;
    if (x >= modal->x && x <= modal->x + modal->width && y >= modal->y - scroll_y &&
        y <= modal->y + modal->height - scroll_y)
        return hit;
    return modal;
}

const Box* box_at(const Box* root, float x, float y, float scroll_y) {
    if (!root) return nullptr;
    const float py = y + scroll_y;   // the page is laid out unscrolled
    // Reverse paint order, and descend even when the parent's own rect does not
    // contain the point: children of a zero-height container (position:absolute
    // content, an empty body) are still hit-testable, as in a browser.
    for (auto it = root->children.rbegin(); it != root->children.rend(); ++it) {
        if (const Box* hit = box_at(*it, x, py, 0)) return hit;
    }
    if (root->node && root->width > 0 && root->height > 0 && x >= root->x &&
        x <= root->x + root->width && py >= root->y && py <= root->y + root->height)
        return root;
    return nullptr;
}

void publish_geometry(const Box* b) {
    if (!b) return;
    if (b->node && b->node->type == NodeType::Element) {
        Node* n = const_cast<Node*>(b->node);
        if (!n->has_rect) {
            n->box_x = b->x;
            n->box_y = b->y;
            n->box_w = b->width;
            n->box_h = b->height;
            n->has_rect = true;
        } else {
            // Inline elements produce one box per line (and wrappers around
            // their text): the element's rect is the union of them.
            const float x0 = std::min(n->box_x, b->x);
            const float y0 = std::min(n->box_y, b->y);
            const float x1 = std::max(n->box_x + n->box_w, b->x + b->width);
            const float y1 = std::max(n->box_y + n->box_h, b->y + b->height);
            n->box_x = x0;
            n->box_y = y0;
            n->box_w = x1 - x0;
            n->box_h = y1 - y0;
        }
    }
    for (const Box* c : b->children) publish_geometry(c);
}

std::string g_frame_base;   // file scope: the header declares it extern

namespace {
// Where a sticky descendant is being scrolled: the port's content top (where the
// sticky offset is measured from), its visible bottom (how far the box may
// travel), and the port's current scroll offset.
struct StickyPort {
    float content_top = 0;
    float bottom = 0;
    float scroll = 0;
};

// `position: sticky` = relative until the scroll offset would carry the box past
// its inset, then pinned inside the port until the port's edge catches up. The
// layout is built unscrolled, so this pass shifts the subtree by the offset the
// current scroll implies — paint then draws it where a browser would.
void place_sticky(Box* b, const StickyPort& ctx) {
    for (Box* c : b->children) {
        StickyPort child = ctx;
        if (c->scroll_port) {
            child.content_top = c->y + c->border_top + c->padding_top;
            child.bottom = c->y + c->height - c->border_bottom;
            child.scroll = c->scroll_y;
        }
        if (c->style.position == "sticky" && child.scroll > 0 &&
            c->style.top != "auto" && !c->style.top.empty()) {
            const float top_off = css_len(c->style.top, c->height, 0);
            const float base_y = c->y - c->sticky_dy;   // where flow put it
            const float rel = base_y - child.content_top;
            float dy = child.scroll + child.content_top + top_off - base_y;
            const float limit = child.bottom - rel - c->height - child.content_top;
            dy = std::min(dy, limit);
            if (dy < 0) dy = 0;
            if (dy != c->sticky_dy) {
                shift_subtree(c, 0, dy - c->sticky_dy);
                c->sticky_dy = dy;
            }
        }
        place_sticky(c, child);
    }
}
}  // namespace

void update_scroll(Box* root, float doc_scroll) {
    if (!root) return;
    StickyPort root_port;
    root_port.content_top = 0;
    root_port.bottom = root->height;
    root_port.scroll = doc_scroll;
    root->scroll_y = doc_scroll;
    place_sticky(root, root_port);
}

std::unique_ptr<Layout> compute_layout(Node* doc, float viewport_width,
                                       const std::string& base_url) {
    g_layout_calls = 0;
    g_measure_hits = 0;
    g_measure_misses = 0;
    g_intrinsic_calls = 0;
    g_t_emit = 0;
    g_t_inline = 0;
    g_t_collect = 0;
    g_t_font = 0;
    g_t_shape = 0;
    g_t_measure = 0;
    g_t_atom = 0;
    clear_atom_layout_cache();
    g_t_split = 0;
    struct StatsDump {
        ~StatsDump() {
            if (std::getenv("NW_DEBUG_LAYOUT_STATS"))
            {
                std::fprintf(stderr,
                             "layout-stats: blocks=%ld measure hits=%ld misses=%ld intrinsic=%ld "
                             "inline=%.0fms emit=%.0fms collect=%.0fms font=%.0fms shape=%.0fms measure=%.0fms split=%.0fms atoms=%.0fms\n",
                             g_layout_calls, g_measure_hits, g_measure_misses, g_intrinsic_calls,
                             g_t_inline, g_t_emit, g_t_collect, g_t_font, g_t_shape, g_t_measure,
                             g_t_split, g_t_atom);
            }
        }
    } stats_dump;
    g_frame_base = base_url;
    // Gather document styles (inline <style> content only; no network yet).
    std::string css;
    std::vector<Node*> todo{doc};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->tag == "style") {
            for (auto& c : n->children) {
                if (c->type == NodeType::Text) css += c->text;
            }
            css += "\n";
        }
        for (auto& c : n->children) todo.push_back(c.get());
    }
    // Run the cascade unless the caller already did (the CLI parses the page's
    // full stylesheet set, including linked sheets, and cascades once).
    bool already_cascaded = false;
    std::vector<Node*> probe{doc};
    while (!probe.empty() && !already_cascaded) {
        Node* n = probe.back();
        probe.pop_back();
        if (n->type == NodeType::Element && !n->computed_style.empty()) already_cascaded = true;
        for (auto& c : n->children) probe.push_back(c.get());
    }
    if (!already_cascaded) apply_cascade(doc, StyleSheet::parse(css), viewport_width);

    g_viewport_width = viewport_width;

    auto layout = std::make_unique<Layout>();
    layout->base_url = base_url;
    // Start at <html> so the body's 8px UA margin becomes a real offset; fall
    // back to <body> (or the document) for fragments without an <html> root.
    const Node* root_node = find_first(doc, "html");
    if (!root_node) root_node = find_first(doc, "body");
    if (!root_node) root_node = doc;

    layout->root = make_box(*layout, root_node);
    collapse_through(layout->root);
    layout_block(layout->root, 0, 0, viewport_width);
    layout->viewport_height = g_viewport_height;
    place_absolutes(layout->root, 0, 0, viewport_width, g_viewport_height);

    // The document's scrollable height is where the *content* ends, not the root
    // box's own height: `html,body{height:100%}` (which Vector sets) makes the
    // root exactly one viewport tall while the page is several thousand pixels
    // long, so every consumer that used root->height -- the window's scroll
    // range, the viewport scrollbar, JS scrollHeight -- thought the page ended at
    // the fold and the page could not be scrolled at all. Chromium keeps the
    // root box at one viewport and reports the larger scrollHeight separately.
    {
        float bottom = layout->root->height;
        for (const auto& b : layout->storage) {
            if (!b || b.get() == layout->root) continue;
            if (b->style.position == "absolute" || b->style.position == "fixed") continue;
            if (b->width <= 0 && b->height <= 0) continue;
            bottom = std::max(bottom, b->y + b->height);
        }
        // Raw content extent: view_document_height() takes the max with the root
        // box, so clamping to the viewport here would hide a page that is
        // *shorter* than the viewport (the host-events sample grew 64 -> 264).
        layout->content_height = bottom;
    }

    // A modal <dialog> is not in flow: the browser puts it in the top layer,
    // centred horizontally in the viewport and offset by its own top margin
    // (Chromium: x=(vw-w)/2, y=margin-top). Laying it out where it sits in the
    // DOM put Bootstrap's search dialog under the navbar at the wrong height.
    if (layout->root) {
        std::function<void(Box*)> place_dialogs = [&](Box* b) {
            for (Box* c : b->children) {
                const bool modal = c->node && c->node->type == NodeType::Element &&
                                   c->node->tag == "dialog" &&
                                   c->node->get_attr("data-nw-modal") == "1";
                if (modal) {
                    const float vw = static_cast<float>(viewport_width);
                    const float nx = std::max(0.0f, (vw - c->width) / 2.0f);
                    const float my = c->margin_top > 0 ? c->margin_top : 48.0f;
                    shift_subtree(c, nx - c->x, my - c->y);
                }
                place_dialogs(c);
            }
        };
        place_dialogs(layout->root);
    }

    // The document's own scroll is what sticky boxes move against: the CLI's
    // --scroll and window.scrollTo() both land on the document node. It clamps
    // to the scrollable extent, or --scroll 500 on a 1025px page in an 800px
    // window would paint 275px of nothing (Chromium stops at 225).
    const float max_doc_scroll =
        std::max(0.0f, std::max(layout->root->height, layout->content_height) - g_viewport_height);
    if (doc->scroll_y > max_doc_scroll) doc->scroll_y = max_doc_scroll;
    if (doc->scroll_y < 0) doc->scroll_y = 0;
    if (layout->root) layout->root->scroll_y = doc->scroll_y;
    layout->scroll_y = doc->scroll_y;
    if (layout->root) {
        layout->root->scroll_y = doc->scroll_y;
        StickyPort root_port;
        root_port.content_top = 0;
        root_port.bottom = layout->root->height;
        root_port.scroll = doc->scroll_y;
        place_sticky(layout->root, root_port);
    }

    // Clear the previous pass's rects before publishing: a node that produced no
    // box this time (display:none after a script mutation) must read as 0x0.
    std::vector<Node*> all{doc};
    while (!all.empty()) {
        Node* n = all.back();
        all.pop_back();
        n->has_rect = false;
        for (auto& c : n->children) all.push_back(c.get());
    }
    publish_geometry(layout->root);
    return layout;
}

// External entry point for the inline formatting pass: it must be able to lay
// out an inline-level box at its intrinsic size while breaking a line.
void layout_block_public(Box* box, float x, float y, float width) {
    layout_block(box, x, y, width);
}

}  // namespace nordwind
