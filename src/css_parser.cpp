#include "css.h"

#include <atomic>
#include <cctype>
#include <string>
#include <vector>

namespace nordwind {
namespace {

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
}

std::string lower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string collapse_ws(const std::string& s) {
    std::string out;
    bool pending_space = false;
    for (char c : s) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            pending_space = !out.empty();
            continue;
        }
        if (pending_space) out.push_back(' ');
        pending_space = false;
        out.push_back(c);
    }
    return out;
}

std::vector<std::string> split_selector_list(const std::string& text) {
    std::vector<std::string> out;
    int depth = 0;
    char quote = 0;
    std::string cur;
    for (char c : text) {
        if (quote) {
            cur.push_back(c);
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') quote = c;
        if (c == '(' || c == '[') ++depth;
        if (c == ')' || c == ']') --depth;
        if (c == ',' && depth == 0) {
            out.push_back(trim(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

// Splits a declaration block on top-level semicolons.
std::vector<std::string> split_decls(const std::string& body) {
    std::vector<std::string> out;
    int depth = 0;
    char quote = 0;
    std::string cur;
    for (char c : body) {
        if (quote) {
            cur.push_back(c);
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') quote = c;
        if (c == '(' || c == '[') ++depth;
        if (c == ')' || c == ']') --depth;
        if (c == ';' && depth == 0) {
            if (!trim(cur).empty()) out.push_back(trim(cur));
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back(trim(cur));
    return out;
}

// Strips /* ... */ comments.
std::string strip_comments(const std::string& s) {
    if (s.find("/*") == std::string::npos) return s;
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size();) {
        if (s[i] == '/' && i + 1 < s.size() && s[i + 1] == '*') {
            const size_t end = s.find("*/", i + 2);
            i = end == std::string::npos ? s.size() : end + 2;
            out.push_back(' ');
            continue;
        }
        out.push_back(s[i]);
        ++i;
    }
    return out;
}

size_t skip_ws(const std::string& s, size_t i) {
    while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
    return i;
}

// Finds the next `stop` char at paren/bracket depth 0, honouring quotes.
size_t find_top(const std::string& s, size_t i, char stop) {
    int depth = 0;
    char quote = 0;
    for (; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (c == '(' || c == '[') ++depth;
        if (c == ')' || c == ']') --depth;
        if (depth == 0 && c == stop) return i;
    }
    return std::string::npos;
}

// Finds the '}' matching the '{' at `open`.
size_t find_block_end(const std::string& s, size_t open) {
    int depth = 0;
    char quote = 0;
    for (size_t i = open; i < s.size(); ++i) {
        const char c = s[i];
        if (quote) {
            if (c == quote) quote = 0;
            continue;
        }
        if (c == '"' || c == '\'') {
            quote = c;
            continue;
        }
        if (c == '{') ++depth;
        if (c == '}') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

void parse_declarations(const std::string& body, Rule& rule) {
    for (const std::string& piece : split_decls(body)) {
        const size_t colon = find_top(piece, 0, ':');
        if (colon == std::string::npos) continue;
        std::string name = lower(trim(piece.substr(0, colon)));
        std::string value = trim(piece.substr(colon + 1));
        if (name.empty() || value.empty()) continue;
        // vendor prefixes we cannot honour
        if (name[0] == '-' && name.rfind("--", 0) != 0) continue;
        bool important = false;
        const size_t bang = lower(value).rfind("!important");
        if (bang != std::string::npos) {
            value = trim(value.substr(0, bang));
            important = true;
        } else {
            const size_t ib = lower(value).rfind("! important");
            if (ib != std::string::npos) {
                value = trim(value.substr(0, ib));
                important = true;
            }
        }
        // Drop !important that a minifier glued to the last token.
        if (!value.empty() && value.back() == '!') value.pop_back();
        if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                                  (value.front() == '\'' && value.back() == '\''))) {
            const bool is_content = name == "content" || name == "font-family";
            if (!is_content) value = value.substr(1, value.size() - 2);
        }
        if (value.empty()) continue;
        Declaration d;
        d.name = name;
        d.value = collapse_ws(value);
        d.important = important;
        rule.decls.push_back(std::move(d));
    }
}

struct Ctx {
    const std::string& css;
    StyleSheet& sheet;
    size_t order = 0;
};

std::string join_media(const std::string& outer, const std::string& inner) {
    if (outer.empty()) return inner;
    if (inner.empty()) return outer;
    return outer + " and " + inner;
}

std::string join_supports(const std::string& outer, const std::string& inner) {
    if (outer.empty()) return inner;
    if (inner.empty()) return outer;
    return "(" + outer + ") and (" + inner + ")";
}

// Enclosing conditional/structural context of a rule: @media and @supports are
// folded into strings (they are cheap to re-evaluate), @container keeps its own
// prelude because it is evaluated per element, and @layer becomes an index.
struct Pre {
    std::string media;
    std::string supports;
    std::string container;
    int layer = -1;
};

std::string unquote(const std::string& v) {
    std::string s = trim(v);
    if (s.size() >= 2 && ((s.front() == '"' && s.back() == '"') || (s.front() == '\'' && s.back() == '\'')))
        s = s.substr(1, s.size() - 2);
    return s;
}

void parse_rules(Ctx& ctx, size_t begin, size_t end, Pre pre);

// `@keyframes name { 0% { ... } to { ... } }`: steps are plain blocks whose
// selector is an offset. Parsed, not animated — the paint pass freezes them.
void parse_keyframes(Ctx& ctx, const std::string& prelude, size_t begin, size_t end) {
    KeyframeBlock block;
    block.name = unquote(prelude);
    if (block.name.empty()) return;
    const std::string& css = ctx.css;
    size_t i = begin;
    while (true) {
        i = skip_ws(css, i);
        if (i >= end) break;
        if (css[i] == '}') { ++i; continue; }
        const size_t brace = find_top(css, i, '{');
        if (brace == std::string::npos || brace >= end) break;
        const size_t close = find_block_end(css, brace);
        const size_t body_end = close == std::string::npos ? end : close;
        KeyframeStep step;
        step.selector = collapse_ws(trim(css.substr(i, brace - i)));
        Rule tmp;
        parse_declarations(css.substr(brace + 1, body_end - brace - 1), tmp);
        step.decls = std::move(tmp.decls);
        if (!step.selector.empty() && !step.decls.empty()) block.steps.push_back(std::move(step));
        i = close == std::string::npos ? end : close + 1;
    }
    if (!block.steps.empty()) ctx.sheet.keyframes.push_back(std::move(block));
}

void parse_rules(Ctx& ctx, size_t begin, size_t end, Pre pre) {
    const std::string& css = ctx.css;
    size_t i = begin;
    while (true) {
        i = skip_ws(css, i);
        if (i >= end) break;
        if (css[i] == '}') {
            ++i;
            continue;
        }
        if (css[i] == '@') {
            // at-rule: name up to whitespace / '{' / ';'
            size_t j = i + 1;
            while (j < end && (std::isalpha(static_cast<unsigned char>(css[j])) || css[j] == '-')) ++j;
            const std::string name = lower(css.substr(i + 1, j - i - 1));
            const size_t stop = find_top(css, j, ';');
            const size_t brace = find_top(css, j, '{');
            const std::string prelude = brace == std::string::npos ? std::string()
                                        : trim(css.substr(j, brace - j));

            if (name == "layer") {
                if (brace == std::string::npos || (stop != std::string::npos && stop < brace)) {
                    // `@layer a, b;` only fixes the order; no rules to descend into.
                    for (const std::string& lay : split_selector_list(prelude)) {
                        const std::string lname = trim(lay);
                        if (!lname.empty()) ctx.sheet.layer_index(lname);
                    }
                    i = stop == std::string::npos ? end : stop + 1;
                    continue;
                }
                const size_t close = find_block_end(css, brace);
                const size_t body_end = close == std::string::npos ? end : close;
                Pre inner = pre;
                const std::string lname = trim(prelude);
                if (!lname.empty()) inner.layer = ctx.sheet.layer_index(lname);
                parse_rules(ctx, brace + 1, body_end, inner);
                i = close == std::string::npos ? end : close + 1;
                continue;
            }

            if (brace == std::string::npos || (stop != std::string::npos && stop < brace)) {
                i = stop == std::string::npos ? end : stop + 1;
                continue;
            }
            const size_t close = find_block_end(css, brace);
            const size_t body_end = close == std::string::npos ? end : close;
            if (name == "media") {
                Pre inner = pre;
                inner.media = join_media(pre.media, prelude);
                parse_rules(ctx, brace + 1, body_end, inner);
            } else if (name == "supports") {
                Pre inner = pre;
                inner.supports = join_supports(pre.supports, prelude);
                parse_rules(ctx, brace + 1, body_end, inner);
            } else if (name == "container") {
                Pre inner = pre;
                inner.container = pre.container.empty() ? prelude : pre.container + " and " + prelude;
                parse_rules(ctx, brace + 1, body_end, inner);
            } else if (name == "starting-style") {
                // `@starting-style` describes the state *before* a transition
                // starts; a still frame is the end state, so its declarations must
                // not enter the cascade. Bootstrap 6 hides its dialog backdrop with
                // `@starting-style{.dialog::backdrop{background-color:#0000}}`, and
                // treating that as a normal rule blanked the modal's overlay.
                i = (close == std::string::npos ? end : close) + 1;
                continue;
            } else if (name == "scope") {
                parse_rules(ctx, brace + 1, body_end, pre);
            } else if (name == "font-face") {
                Rule tmp;
                parse_declarations(css.substr(brace + 1, body_end - brace - 1), tmp);
                FontFace face;
                for (const Declaration& d : tmp.decls) {
                    if (d.name == "font-family") face.family = unquote(d.value);
                    else if (d.name == "src") face.src = d.value;
                    else if (d.name == "font-weight") face.weight = d.value;
                    else if (d.name == "font-style") face.style = d.value;
                }
                if (!face.family.empty() && !face.src.empty()) ctx.sheet.font_faces.push_back(std::move(face));
            } else if (name == "keyframes" || name == "-webkit-keyframes") {
                parse_keyframes(ctx, prelude, brace + 1, body_end);
            }
            // @property, @page, @namespace, @import: not supported.
            i = close == std::string::npos ? end : close + 1;
            continue;
        }

        const size_t brace = find_top(css, i, '{');
        if (brace == std::string::npos || brace >= end) break;
        const std::string selector_text = collapse_ws(trim(css.substr(i, brace - i)));
        const size_t close = find_block_end(css, brace);
        const size_t body_end = close == std::string::npos ? end : close;
        const std::string body = css.substr(brace + 1, body_end - brace - 1);

        Rule rule;
        rule.media = pre.media;
        rule.supports = pre.supports;
        rule.container = pre.container;
        rule.layer = pre.layer;
        rule.order = ctx.order++;
        parse_declarations(body, rule);
        if (!rule.decls.empty() && !selector_text.empty()) {
            for (const std::string& sel : split_selector_list(selector_text)) {
                if (sel.empty()) continue;
                ComplexSelector cs;
                cs.text = sel;
                cs.specificity = selector_specificity(sel);
                rule.selectors.push_back(std::move(cs));
            }
            if (!rule.selectors.empty()) ctx.sheet.rules.push_back(std::move(rule));
        }
        i = close == std::string::npos ? end : close + 1;
    }
}

}  // namespace

int StyleSheet::layer_index(const std::string& name) {
    for (size_t i = 0; i < layers.size(); ++i)
        if (layers[i] == name) return static_cast<int>(i);
    layers.push_back(name);
    return static_cast<int>(layers.size() - 1);
}

StyleSheet StyleSheet::parse(const std::string& raw_css) {
    static std::atomic<unsigned long long> next_generation{0};
    StyleSheet sheet;
    sheet.generation = ++next_generation;
    const std::string css = strip_comments(raw_css);
    Ctx ctx{css, sheet};
    parse_rules(ctx, 0, css.size(), Pre{});
    return sheet;
}

}  // namespace nordwind
