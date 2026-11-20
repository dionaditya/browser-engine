#include "css.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <functional>
#include <sstream>

namespace nordwind {
namespace {

bool is_color_keyword(const std::string& v) {
    static const char* keys[] = {"black",  "white", "red",   "green", "blue",   "gray",
                                 "grey",   "silver", "navy", "teal",  "maroon", "olive",
                                 "purple", "orange", "yellow", "transparent", "currentcolor"};
    for (const char* k : keys) {
        if (v == k) return true;
    }
    return false;
}

// HTML user-agent display defaults.
const char* ua_display(const std::string& tag) {
    static const char* none_tags[] = {"head", "script",  "style", "meta",   "link", "title",
                                      "base", "template", "datalist", "param", "source", "track"};
    for (const char* t : none_tags) {
        if (tag == t) return "none";
    }
    static const char* inline_tags[] = {"a",      "span",  "b",     "i",     "em",    "strong",
                                        "code",   "small", "label", "abbr",  "cite",  "q",
                                        "sub",    "sup",   "u",     "s",     "mark",  "time",
                                        "bdi",    "bdo",   "kbd",   "samp",  "var",   "dfn",
                                        "ins",    "del",   "big",   "tt",    "br",    "wbr"};
    for (const char* t : inline_tags) {
        if (tag == t) return "inline";
    }
    static const char* inline_block_tags[] = {"img",     "input", "button", "select", "textarea",
                                              "svg",     "video", "audio",  "canvas", "iframe",
                                              "object",  "embed", "meter",  "progress"};
    for (const char* t : inline_block_tags) {
        if (tag == t) return "inline-block";
    }
    return "block";
}

struct Compound {
    std::string tag = "*";
    std::string id;
    std::vector<std::string> classes;
    std::vector<std::pair<std::string, std::string>> attrs;
    bool empty() const {
        return tag == "*" && id.empty() && classes.empty() && attrs.empty();
    }
};

struct Part {
    Compound compound;
    char combinator = 0;  // 0 = none, ' ' = descendant, '>' = child
};

std::vector<std::string> split_ws(const std::string& s) {
    std::vector<std::string> out;
    std::istringstream in(s);
    std::string w;
    while (in >> w) out.push_back(w);
    return out;
}

std::vector<Part> parse_selector(const std::string& text) {
    std::vector<Part> parts;
    size_t i = 0;
    const size_t n = text.size();
    char pending_combinator = 0;  // combinator that precedes the next compound
    bool first = true;

    while (i < n) {
        // separator
        bool saw_space = false;
        while (i < n && std::isspace(static_cast<unsigned char>(text[i]))) {
            ++i;
            saw_space = true;
        }
        if (i >= n) break;
        if (text[i] == '>') {
            pending_combinator = '>';
            ++i;
            continue;
        }
        if (text[i] == '+' || text[i] == '~') {
            // not supported: bail out with an unmatched selector
            return {};
        }
        if (!first && saw_space && pending_combinator == 0) pending_combinator = ' ';

        Compound comp;
        bool any = false;
        while (i < n && !std::isspace(static_cast<unsigned char>(text[i])) && text[i] != '>' &&
               text[i] != '+' && text[i] != '~') {
            const char c = text[i];
            if (c == '.' || c == '#') {
                ++i;
                size_t b = i;
                while (i < n && (std::isalnum(static_cast<unsigned char>(text[i])) ||
                                 text[i] == '-' || text[i] == '_')) {
                    ++i;
                }
                std::string name = text.substr(b, i - b);
                if (c == '.') comp.classes.push_back(name);
                else comp.id = name;
                any = true;
            } else if (c == '[') {
                size_t close = text.find(']', i);
                if (close == std::string::npos) {
                    i = n;
                    break;
                }
                std::string body = text.substr(i + 1, close - i - 1);
                size_t eq = body.find('=');
                if (eq == std::string::npos) {
                    comp.attrs.emplace_back(body, std::string());
                } else {
                    std::string v = body.substr(eq + 1);
                    if (v.size() >= 2 && (v.front() == '"' || v.front() == '\'')) {
                        v = v.substr(1, v.size() - 2);
                    }
                    comp.attrs.emplace_back(body.substr(0, eq), v);
                }
                i = close + 1;
                any = true;
            } else if (c == ':') {
                // pseudo-classes (:first-child, ::before) are not matched
                while (i < n && (std::isalnum(static_cast<unsigned char>(text[i])) ||
                                 text[i] == '-' || text[i] == ':')) {
                    ++i;
                }
                if (i < n && text[i] == '(') {
                    size_t close = text.find(')', i);
                    i = (close == std::string::npos) ? n : close + 1;
                }
                any = true;
                comp.tag = comp.tag;  // ignore
                return {};            // unsupported pseudo: never matches
            } else if (c == '*') {
                ++i;
                any = true;
            } else {
                size_t b = i;
                while (i < n && (std::isalnum(static_cast<unsigned char>(text[i])) ||
                                 text[i] == '-' || text[i] == '_')) {
                    ++i;
                }
                if (i == b) {  // unknown character, give up
                    ++i;
                    any = true;
                    continue;
                }
                comp.tag = text.substr(b, i - b);
                std::transform(comp.tag.begin(), comp.tag.end(), comp.tag.begin(),
                               [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                any = true;
            }
        }
        if (any) {
            Part p;
            p.compound = comp;
            p.combinator = first ? 0 : pending_combinator;
            if (!p.combinator && !first) p.combinator = ' ';
            parts.push_back(std::move(p));
        }
        pending_combinator = 0;
        first = false;
    }
    return parts;
}

bool compound_matches(const Compound& c, const Node* n) {
    if (!n || n->type != NodeType::Element) return false;
    if (c.tag != "*" && c.tag != n->tag) return false;
    if (!c.id.empty() && n->get_attr("id") != c.id) return false;
    if (!c.classes.empty()) {
        std::vector<std::string> have = split_ws(n->get_attr("class"));
        for (const std::string& want : c.classes) {
            if (std::find(have.begin(), have.end(), want) == have.end()) return false;
        }
    }
    for (const auto& a : c.attrs) {
        if (n->get_attr(a.first).empty()) return false;
        if (!a.second.empty() && n->get_attr(a.first) != a.second) return false;
    }
    return true;
}

bool match_from(const Node* n, const std::vector<Part>& parts, size_t idx) {
    if (!n) return false;
    if (!compound_matches(parts[idx].compound, n)) return false;
    if (idx == 0) return true;
    const char comb = parts[idx].combinator;
    if (comb == '>') {
        return n->parent && match_from(n->parent, parts, idx - 1);
    }
    for (const Node* p = n->parent; p; p = p->parent) {
        if (p->type != NodeType::Element && p->type != NodeType::Document) continue;
        if (match_from(p, parts, idx - 1)) return true;
    }
    return false;
}

const char* const kInherited[] = {"color", "font-size", "font-weight", "text-align",
                                  "line-height", "font-family", "font-style"};

// The HTML user-agent stylesheet, trimmed to what a static document needs. It
// is applied as the lowest-priority author sheet, so page CSS overrides it and
// unstyled documents look like they do in a browser.
const char* const kUaCss = R"CSS(
html, body { display: block; }
html { margin: 0; padding: 0; }
body { margin: 8px; }
p { margin: 1em 0; }
h1 { display: block; font-size: 2em; margin: 0.67em 0; font-weight: bold; }
h2 { display: block; font-size: 1.5em; margin: 0.83em 0; font-weight: bold; }
h3 { display: block; font-size: 1.17em; margin: 1em 0; font-weight: bold; }
h4 { display: block; font-size: 1em; margin: 1.33em 0; font-weight: bold; }
h5 { display: block; font-size: 0.83em; margin: 1.67em 0; font-weight: bold; }
h6 { display: block; font-size: 0.67em; margin: 2.33em 0; font-weight: bold; }
ul, ol { display: block; margin: 1em 0; padding-left: 40px; }
li { display: list-item; }
dl { display: block; margin: 1em 0; }
dd { display: block; margin-left: 40px; }
blockquote { display: block; margin: 1em 40px; }
figure { display: block; margin: 1em 40px; }
hr { display: block; margin: 0.5em auto; border: 1px solid #808080; height: 0; }
pre { display: block; font-family: monospace; white-space: pre; margin: 1em 0; }
address { display: block; font-style: italic; }
header, footer, nav, section, article, aside, main, div, form, fieldset, details,
summary, table, thead, tbody, tfoot, tr, center { display: block; }
table { border-collapse: separate; }
strong, b { font-weight: bold; }
em, i, cite, dfn, var { font-style: italic; }
small { font-size: 0.83em; }
big { font-size: 1.17em; }
sub, sup { font-size: 0.83em; }
code, kbd, samp, tt { font-family: monospace; }
a { color: #0000ee; text-decoration: underline; }
mark { background: #ffff00; color: black; }
head, title, meta, link, style, script, base, template, noscript { display: none; }
)CSS";

float to_number(const std::string& s, bool* ok) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    *ok = end && end != s.c_str();
    return static_cast<float>(v);
}

// Resolves one CSS length to px. `percent_base` is the containing block width
// for percentages; `root_px` backs `rem`.
float resolve_length(const std::string& raw, float font_px, float percent_base, float root_px,
                     float fallback) {
    std::string v = raw;
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.front()))) v.erase(v.begin());
    while (!v.empty() && std::isspace(static_cast<unsigned char>(v.back()))) v.pop_back();
    if (v.empty()) return fallback;
    bool ok = false;
    const float n = to_number(v, &ok);
    if (!ok) return fallback;
    if (v.size() >= 2 && v.compare(v.size() - 2, 2, "px") == 0) return n;
    if (v.size() >= 3 && v.compare(v.size() - 3, 3, "rem") == 0) return n * root_px;
    if (v.size() >= 2 && v.compare(v.size() - 2, 2, "em") == 0) return n * font_px;
    if (v.size() >= 2 && v.compare(v.size() - 2, 2, "pt") == 0) return n * 96.0f / 72.0f;
    if (!v.empty() && v.back() == '%') return n * percent_base / 100.0f;
    return n;  // unitless: px for lengths, a multiplier where handled below
}

const char* const kFontKeywords[] = {"xx-small", "x-small", "small",   "medium",
                                     "large",    "x-large", "xx-large"};
const float kFontKeywordPx[] = {9, 10, 13, 16, 18, 24, 32};

}  // namespace

bool ComplexSelector::matches(const Node* n) const {
    std::vector<Part> parts = parse_selector(text);
    if (parts.empty()) return false;
    return match_from(n, parts, parts.size() - 1);
}

void apply_cascade(Node* doc, const StyleSheet& sheet) {
    std::vector<Node*> elements;
    std::vector<Node*> todo{doc};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->type == NodeType::Element) elements.push_back(n);
        for (auto& c : n->children) todo.push_back(c.get());
    }

    // 1. style="..." attributes become author-level inline declarations, stored
    //    in the override map that style_of() consults last.
    for (Node* el : elements) {
        const std::string inline_style = el->get_attr("style");
        if (inline_style.empty()) continue;
        std::string cur;
        int depth = 0;
        std::vector<std::string> decls;
        for (size_t i = 0; i <= inline_style.size(); ++i) {
            const char c = i < inline_style.size() ? inline_style[i] : ';';
            if (c == '(') ++depth;
            if (c == ')') --depth;
            if (c == ';' && depth == 0) {
                decls.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        for (const std::string& d : decls) {
            const size_t colon = d.find(':');
            if (colon == std::string::npos) continue;
            std::string name = d.substr(0, colon);
            std::string value = d.substr(colon + 1);
            while (!name.empty() && std::isspace(static_cast<unsigned char>(name.back()))) {
                name.pop_back();
            }
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.front()))) {
                value.erase(value.begin());
            }
            while (!value.empty() && std::isspace(static_cast<unsigned char>(value.back()))) {
                value.pop_back();
            }
            if (!name.empty() && !value.empty()) el->style_override[name] = value;
        }
    }

    // 2. Apply sheets in priority order: user agent first, then the page.
    auto apply_sheet = [&](const StyleSheet& s) {
        for (Node* el : elements) {
            struct Applied {
                int spec;
                size_t order;
                const Rule* rule;
            };
            std::vector<Applied> applied;
            for (size_t ri = 0; ri < s.rules.size(); ++ri) {
                const Rule& rule = s.rules[ri];
                for (const ComplexSelector& sel : rule.selectors) {
                    if (sel.matches(el)) applied.push_back({sel.specificity, ri, &rule});
                }
            }
            std::stable_sort(applied.begin(), applied.end(),
                             [](const Applied& a, const Applied& b) {
                                 if (a.spec != b.spec) return a.spec < b.spec;
                                 return a.order < b.order;
                             });
            for (const Applied& a : applied) {
                for (const Declaration& d : a.rule->decls) el->computed_style[d.name] = d.value;
            }
        }
    };

    static const StyleSheet ua = StyleSheet::parse(kUaCss);
    if (std::getenv("NW_CSS_DEBUG")) {
        std::fprintf(stderr, "nordwind: UA rules=%zu, author rules=%zu\n", ua.rules.size(),
                     sheet.rules.size());
    }
    apply_sheet(ua);
    apply_sheet(sheet);

    // 3. Inheritance for inherited properties.
    std::function<void(Node*, const std::map<std::string, std::string>*)> inherit =
        [&](Node* n, const std::map<std::string, std::string>* from) {
            for (const char* prop : kInherited) {
                auto it = n->computed_style.find(prop);
                if (it == n->computed_style.end() && from) {
                    auto pit = from->find(prop);
                    if (pit != from->end()) n->computed_style[prop] = pit->second;
                }
            }
            for (auto& c : n->children) inherit(c.get(), &n->computed_style);
        };
    inherit(doc, nullptr);

    // 4. Resolve relative lengths to px once, so layout never has to know about
    //    em/%/keywords. Percentages use the parent's content width.
    std::function<void(Node*, float, float, float)> resolve = [&](Node* n, float parent_font,
                                                                  float parent_width, float root_px) {
        float font_px = parent_font;
        if (n->type != NodeType::Element) {
            // Text nodes copied their parent's *unresolved* font-size during the
            // inheritance pass; rewrite them with the resolved px value.
            auto it = n->computed_style.find("font-size");
            if (it != n->computed_style.end()) {
                it->second = std::to_string(static_cast<int>(parent_font + 0.5f)) + "px";
            }
        }
        if (n->type == NodeType::Element) {
            auto it = n->computed_style.find("font-size");
            if (it != n->computed_style.end()) {
                const std::string& raw = it->second;
                bool keyword = false;
                for (size_t k = 0; k < sizeof(kFontKeywords) / sizeof(kFontKeywords[0]); ++k) {
                    if (raw == kFontKeywords[k]) {
                        font_px = kFontKeywordPx[k];
                        keyword = true;
                        break;
                    }
                }
                if (!keyword) {
                    font_px = resolve_length(raw, parent_font, parent_font * 100.0f / 100.0f,
                                             root_px, parent_font);
                    if (!raw.empty() && raw.back() == '%') {
                        bool ok = false;
                        const float pct = to_number(raw, &ok);
                        if (ok) font_px = parent_font * pct / 100.0f;
                    }
                }
                if (font_px < 1.0f) font_px = 1.0f;
                it->second = std::to_string(static_cast<int>(font_px + 0.5f)) + "px";
                if (std::getenv("NW_CSS_DEBUG")) {
                    std::fprintf(stderr, "nordwind: <%s> font-size -> %s\n", n->tag.c_str(),
                                 it->second.c_str());
                }
            }
            auto lh = n->computed_style.find("line-height");
            if (lh != n->computed_style.end() && lh->second != "normal") {
                lh->second = std::to_string(resolve_length(lh->second, font_px, font_px, root_px,
                                                           font_px * 1.164f)) +
                             "px";
            }
            // Box shorthands (`margin: 1em 0`) are expanded to px here so the
            // layout never sees `em`, and percentages resolve against the
            // containing block width, as CSS requires.
            for (const char* shorthand : {"margin", "padding"}) {
                auto sh = n->computed_style.find(shorthand);
                if (sh == n->computed_style.end()) continue;
                std::vector<std::string> parts;
                std::string cur;
                for (char c : sh->second) {
                    if (std::isspace(static_cast<unsigned char>(c))) {
                        if (!cur.empty()) {
                            parts.push_back(cur);
                            cur.clear();
                        }
                    } else {
                        cur.push_back(c);
                    }
                }
                if (!cur.empty()) parts.push_back(cur);
                if (parts.empty() || parts.size() > 4) continue;
                // 1..4 values clockwise from the top.
                std::string t = parts[0];
                std::string r = parts.size() > 1 ? parts[1] : t;
                std::string b = parts.size() > 2 ? parts[2] : t;
                std::string l = parts.size() > 3 ? parts[3] : r;
                auto px = [&](const std::string& v) {
                    if (v == "auto") return std::string("auto");
                    return std::to_string(resolve_length(v, font_px, parent_width, root_px, 0)) + "px";
                };
                sh->second = px(t) + " " + px(r) + " " + px(b) + " " + px(l);
            }
            for (const char* prop : {"margin-top", "margin-bottom", "margin-left", "margin-right",
                                     "padding-top", "padding-bottom", "padding-left",
                                     "padding-right"}) {
                auto p = n->computed_style.find(prop);
                if (p == n->computed_style.end()) continue;
                const bool horizontal = std::string(prop).find("left") != std::string::npos ||
                                        std::string(prop).find("right") != std::string::npos;
                const float base = horizontal ? parent_width : parent_width;
                p->second = std::to_string(resolve_length(p->second, parent_font, base, root_px, 0)) +
                            "px";
            }
        }
        float width = parent_width;
        auto w = n->computed_style.find("width");
        if (w != n->computed_style.end()) {
            width = resolve_length(w->second, font_px, parent_width, root_px, parent_width);
        }
        for (auto& c : n->children) resolve(c.get(), font_px, width, root_px);
    };
    resolve(doc, 16.0f, 800.0f, 16.0f);
}

ComputedStyle style_of(const Node* n) {
    // CSS box shorthands: 1..4 values, applied clockwise from the top.
    auto apply_box_shorthand = [](const Node* node, const char* prop, std::string& top,
                                  std::string& right, std::string& bottom, std::string& left) {
        std::map<std::string, std::string>::const_iterator it;
        auto ov = node->style_override.find(prop);
        if (ov != node->style_override.end()) {
            it = ov;
        } else {
            it = node->computed_style.find(prop);
            if (it == node->computed_style.end()) return;
        }
        std::vector<std::string> parts;
        std::string cur;
        for (char c : it->second) {
            if (c == ' ' || c == '\t') {
                if (!cur.empty()) {
                    parts.push_back(cur);
                    cur.clear();
                }
            } else {
                cur.push_back(c);
            }
        }
        if (!cur.empty()) parts.push_back(cur);
        if (parts.empty()) return;
        top = parts[0];
        right = parts.size() > 1 ? parts[1] : parts[0];
        bottom = parts.size() > 2 ? parts[2] : top;
        left = parts.size() > 3 ? parts[3] : right;
    };
    ComputedStyle cs;
    if (!n) return cs;
    auto get = [&](const char* key, std::string& dst) {
        auto ov = n->style_override.find(key);
        if (ov != n->style_override.end()) {
            dst = ov->second;
            return;
        }
        auto it = n->computed_style.find(key);
        if (it != n->computed_style.end()) dst = it->second;
    };
    get("color", cs.color);
    get("background", cs.background);
    get("background-color", cs.background);
    get("font-size", cs.font_size);
    get("font-weight", cs.font_weight);
    get("margin-top", cs.margin_top);
    get("margin-right", cs.margin_right);
    get("margin-bottom", cs.margin_bottom);
    get("margin-left", cs.margin_left);
    get("padding-top", cs.padding_top);
    get("padding-right", cs.padding_right);
    get("padding-bottom", cs.padding_bottom);
    get("padding-left", cs.padding_left);
    apply_box_shorthand(n, "margin", cs.margin_top, cs.margin_right, cs.margin_bottom,
                        cs.margin_left);
    apply_box_shorthand(n, "padding", cs.padding_top, cs.padding_right, cs.padding_bottom,
                        cs.padding_left);

    get("text-align", cs.text_align);
    get("border-width", cs.border_width);
    get("border-color", cs.border_color);
    get("flex-direction", cs.flex_direction);
    get("width", cs.width);
    get("height", cs.height);
    get("font-family", cs.font_family);
    get("line-height", cs.line_height);
    get("font-style", cs.font_style);

    // `border: 1px solid #ddd` shorthand.
    std::string border;
    get("border", border);
    if (!border.empty()) {
        std::string cur;
        std::vector<std::string> parts;
        for (size_t i = 0; i <= border.size(); ++i) {
            const char c = i < border.size() ? border[i] : ' ';
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) parts.push_back(cur);
                cur.clear();
            } else {
                cur.push_back(c);
            }
        }
        for (const std::string& p : parts) {
            if (std::isdigit(static_cast<unsigned char>(p[0]))) cs.border_width = p;
            else if (p[0] == '#' || is_color_keyword(p)) cs.border_color = p;
        }
    }

    // User-agent display defaults per element, so unstyled <span>/<a>/<div>
    // behave like a browser instead of everything being a block.
    if (n->type == NodeType::Element) {
        cs.display = ua_display(n->tag);
    }
    get("display", cs.display);
    return cs;
}

}  // namespace nordwind
