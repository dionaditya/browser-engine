#include "css.h"
#include "layout.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdlib>
#include <functional>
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

// Splits on top-level commas (paren aware).
std::vector<std::string> split_commas(const std::string& s) {
    std::vector<std::string> out;
    int depth = 0;
    std::string cur;
    for (char c : s) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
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

// Splits a calc() body on + and - that sit at paren depth 0. Signs glued to an
// exponent (1e-3) or that follow an operator are not separators.
std::vector<std::pair<char, std::string>> split_terms(const std::string& body) {
    std::vector<std::pair<char, std::string>> out;
    int depth = 0;
    char op = '+';
    std::string cur;
    for (size_t i = 0; i < body.size(); ++i) {
        const char c = body[i];
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (depth == 0 && (c == '+' || c == '-') && !trim(cur).empty()) {
            out.push_back({op, trim(cur)});
            op = c;
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back({op, trim(cur)});
    return out;
}

float number(const std::string& s, float def) {
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) return def;
    return static_cast<float>(v);
}

// True when the whole string is a bare number (no unit), e.g. "-2" or ".5".
// calc() only allows * and / when one side is such a scalar.
bool unitless_number(const std::string& raw, float& out) {
    const std::string s = trim(raw);
    if (s.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(s.c_str(), &end);
    if (end == s.c_str()) return false;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end) return false;
    out = static_cast<float>(v);
    return true;
}

// Splits a calc() body on top-level * and / (the +/- split happens first, so a
// term reaching here has no depth-0 signs of its own).
std::vector<std::pair<char, std::string>> split_product(const std::string& body) {
    std::vector<std::pair<char, std::string>> out;
    int depth = 0;
    char op = '*';
    std::string cur;
    for (char c : body) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (depth == 0 && (c == '*' || c == '/')) {
            out.push_back({op, trim(cur)});
            op = c;
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!trim(cur).empty()) out.push_back({op, trim(cur)});
    return out;
}

Length scaled(const Length& l, float factor) {
    Length r = l;
    r.px = l.px * factor;
    if (l.has_percent) r.percent = l.percent * factor;
    r.fr_value = l.fr_value * factor;
    return r;
}

void accumulate(char op, const Length& l, Length& acc) {
    const float sign = op == '-' ? -1.0f : 1.0f;
    acc.px += sign * l.px;
    if (l.has_percent) {
        acc.percent += sign * l.percent;
        acc.has_percent = true;
    }
    if (l.fr) acc.fr = true;
    acc.valid = acc.valid || l.valid;
}

}  // namespace

Length parse_length(const std::string& raw, float font_size, float root_font) {
    Length out;
    const std::string v = trim(raw);
    if (v.empty()) return out;
    const std::string lv = lower(v);
    if (lv == "auto") {
        out.is_auto = true;
        out.valid = true;
        return out;
    }
    if (lv == "none" || lv == "normal" || lv == "inherit" || lv == "initial") return out;

    auto fn_arg = [&](const std::string& prefix) -> std::string {
        if (lv.rfind(prefix, 0) != 0) return std::string();
        size_t open = v.find('(');
        size_t close = v.rfind(')');
        if (open == std::string::npos || close == std::string::npos || close < open) return std::string();
        return v.substr(open + 1, close - open - 1);
    };

    if (!fn_arg("calc(").empty()) {
        // A product term: `1.5rem * 2`, `100% / 3`, `-.5 * var(--gutter)`
        // (var() is substituted upstream). CSS only permits a unitless
        // scalar on one side of * and /.
        auto eval_term = [&](const std::string& raw_term) -> Length {
            // A parenthesised sub-expression, e.g. `calc((12px + 40px) - (18px + 8px))`
            // — Vector's search box offsets itself with exactly that. Without
            // unwrapping, the inner term parsed as a plain length and every
            // nested calc() silently evaluated to 0.
            std::string term = trim(raw_term);
            if (term.size() >= 2 && term.front() == '(' && term.back() == ')') {
                int depth = 0;
                bool wraps = true;
                for (size_t i = 0; i < term.size(); ++i) {
                    if (term[i] == '(') ++depth;
                    else if (term[i] == ')') {
                        --depth;
                        if (depth == 0 && i + 1 != term.size()) { wraps = false; break; }
                    }
                }
                if (wraps) return parse_length("calc(" + trim(term.substr(1, term.size() - 2)) + ")",
                                               font_size, root_font);
            }
            const auto parts = split_product(term);
            if (parts.size() == 1) return parse_length(term, font_size, root_font);
            Length acc = parse_length(parts.front().second, font_size, root_font);
            for (size_t k = 1; k < parts.size(); ++k) {
                float rhs_scalar = 0.0f;
                if (unitless_number(parts[k].second, rhs_scalar)) {
                    acc = scaled(acc, parts[k].first == '/' ? 1.0f / rhs_scalar : rhs_scalar);
                } else {
                    const Length rhs = parse_length(parts[k].second, font_size, root_font);
                    float lhs_scalar = 0.0f;
                    if (!unitless_number(parts.front().second, lhs_scalar) || parts[k].first == '/') {
                        acc.valid = false;  // unit * unit, or unit in the divisor
                        return acc;
                    }
                    acc = scaled(rhs, lhs_scalar);
                }
                acc.valid = true;
                acc.is_auto = false;
            }
            return acc;
        };
        Length acc;
        for (auto& [op, term] : split_terms(fn_arg("calc("))) {
            accumulate(op, eval_term(term), acc);
        }
        return acc;
    }
    for (const char* fn : {"min(", "max(", "clamp("}) {
        std::string arg = fn_arg(fn);
        if (arg.empty()) continue;
        std::vector<std::string> args = split_commas(arg);
        if (args.empty()) return out;
        // Each argument may itself be a sum like `1.75rem + 2.5vw`; route it
        // through the calc() path so vw/rem terms add up instead of truncating.
        auto eval_arg = [&](const std::string& a) {
            return parse_length("calc(" + a + ")", font_size, root_font);
        };
        if (std::string(fn) == "clamp(") {
            if (args.size() < 3) return eval_arg(args[0]);
            const Length lo = eval_arg(args[0]);
            const Length mid = eval_arg(args[1]);
            const Length hi = eval_arg(args[2]);
            if (!lo.valid || !mid.valid || !hi.valid) return mid.valid ? mid : (lo.valid ? lo : hi);
            Length out_clamped = mid;
            out_clamped.px = std::min(std::max(mid.px, lo.px), hi.px);
            out_clamped.valid = true;
            out_clamped.is_auto = false;
            return out_clamped;
        }
        Length best = eval_arg(args[0]);
        for (size_t i = 1; i < args.size(); ++i) {
            const Length v = eval_arg(args[i]);
            if (!v.valid) continue;
            if (!best.valid) { best = v; continue; }
            if (std::string(fn) == "min(" ? v.px < best.px : v.px > best.px) best = v;
        }
        return best;
    }

    size_t i = 0;
    if (i < v.size() && (v[i] == '+' || v[i] == '-')) ++i;
    while (i < v.size() && (std::isdigit(static_cast<unsigned char>(v[i])) || v[i] == '.')) ++i;
    if (i == 0) return out;
    const float value = number(v.substr(0, i), 0.0f);
    const std::string unit = lower(trim(v.substr(i)));
    out.valid = true;

    if (unit.empty() || unit == "px") {
        out.px = value;
    } else if (unit == "em") {
        out.px = value * font_size;
    } else if (unit == "rem") {
        out.px = value * root_font;
    } else if (unit == "ex" || unit == "ch") {
        out.px = value * font_size * 0.5f;
    } else if (unit == "%") {
        out.percent = value;
        out.has_percent = true;
    } else if (unit == "pt") {
        out.px = value * 4.0f / 3.0f;
    } else if (unit == "pc") {
        out.px = value * 16.0f;
    } else if (unit == "in") {
        out.px = value * 96.0f;
    } else if (unit == "cm") {
        out.px = value * 96.0f / 2.54f;
    } else if (unit == "mm") {
        out.px = value * 96.0f / 25.4f;
    } else if (unit == "q") {
        out.px = value * 96.0f / 101.6f;
    } else if (unit == "fr") {
        out.fr = true;
        out.fr_value = value;
        out.px = value;
    } else if (unit == "vw" || unit == "svw" || unit == "lvw" || unit == "dvw") {
        // Resolve against the viewport width. Reporting it as a percentage made
        // `clamp(2rem, 1.5rem + 1.875vw, 2.5rem)` evaluate against the parent
        // font size, so fluid headings came out at the wrong size.
        out.px = value * g_viewport_width / 100.0f;
    } else if (unit == "vh" || unit == "svh" || unit == "lvh" || unit == "dvh") {
        // Use the real viewport height: a hardcoded 720px made every
        // `calc(100vh - offset)` hero come out short and un-centreable.
        out.px = value * g_viewport_height / 100.0f;
    } else if (unit == "vmin" || unit == "vmax") {
        out.px = value * g_viewport_height / 100.0f;
    } else {
        out.valid = false;
    }
    return out;
}

namespace {

struct MediaFeature {
    std::string name;
    std::string op;     // ":", ">=", "<=", ">", "<", "="
    std::string value;
};

float feature_px(const std::string& v) {
    Length l = parse_length(v, 16.0f, 16.0f);
    return length_px(l, 1280.0f, 0.0f);
}

bool eval_feature(const MediaFeature& f, const MediaEnv& env) {
    const std::string name = lower(f.name);
    const std::string value = lower(trim(f.value));
    float lhs = 0;
    if (name == "width" || name == "device-width") lhs = env.width;
    else if (name == "height" || name == "device-height") lhs = env.height;
    else if (name == "min-width") return env.width >= feature_px(value);
    else if (name == "max-width") return env.width <= feature_px(value);
    else if (name == "min-height") return env.height >= feature_px(value);
    else if (name == "max-height") return env.height <= feature_px(value);
    else if (name == "orientation") return value == "landscape" ? env.width >= env.height : env.width < env.height;
    else if (name == "prefers-color-scheme") return value == "light";
    // We emulate a normal-motion, fine-pointer desktop: `reduce` and `dark` must
    // NOT match, or a framework's reduced-motion block (which came later in the
    // sheet and therefore wins) overrides the animated one — that is what made
    // Bootstrap 6's `::backdrop` transparent, so the search modal had no overlay.
    else if (name == "prefers-reduced-motion") return value == "no-preference";
    else if (name == "prefers-contrast") return value == "no-preference";
    else if (name == "prefers-reduced-transparency") return value == "no-preference";
    else if (name == "prefers-reduced-data") return value == "no-preference";
    else if (name == "hover" || name == "any-hover") return value == "hover";
    else if (name == "pointer" || name == "any-pointer") return value == "fine";
    else if (name == "color") return true;
    else if (name == "monochrome") return false;
    else if (name == "scripting") return value == "enabled";
    else if (name == "display-mode") return value == "browser";
    else if (name == "min-resolution" || name == "resolution") return true;
    else if (name == "forced-colors") return false;
    else if (name == "color-gamut") return value == "srgb" || value == "p3";
    else return false;  // unknown feature: no match

    const float rhs = feature_px(value);
    if (f.op == ">=") return lhs >= rhs;
    if (f.op == "<=") return lhs <= rhs;
    if (f.op == ">") return lhs > rhs;
    if (f.op == "<") return lhs < rhs;
    return std::fabs(lhs - rhs) < 0.5f;
}

// One comma-separated media query.
bool eval_query(const std::string& raw, const MediaEnv& env) {
    std::string q = trim(raw);
    if (q.empty()) return true;
    const std::string lq = lower(q);
    bool negate = false;
    if (lq.rfind("not ", 0) == 0) {
        negate = true;
        q = trim(q.substr(4));
    } else if (lq.rfind("only ", 0) == 0) {
        q = trim(q.substr(5));
    }
    if (lower(q) == "all" || lower(q) == "screen") return !negate;

    bool result = true;
    size_t i = 0;
    bool saw_feature = false;
    while (i < q.size()) {
        // media type token
        size_t j = i;
        while (j < q.size() && std::isalpha(static_cast<unsigned char>(q[j]))) ++j;
        if (j > i && q[j - 1] != ')' && q.find('(', i) != i) {
            const std::string type = lower(q.substr(i, j - i));
            if (type == "print" || type == "speech") result = false;
            i = j;
        } else if (q[i] == '(') {
            int depth = 0;
            size_t k = i;
            for (; k < q.size(); ++k) {
                if (q[k] == '(') ++depth;
                if (q[k] == ')') {
                    --depth;
                    if (depth == 0) break;
                }
            }
            const std::string inner = q.substr(i + 1, (k < q.size() ? k : q.size()) - i - 1);
            MediaFeature f;
            size_t op_pos = inner.find(':');
            if (op_pos != std::string::npos) {
                f.name = trim(inner.substr(0, op_pos));
                f.op = ":";
                f.value = trim(inner.substr(op_pos + 1));
            } else {
                for (const char* op : {">=", "<=", ">", "<", "="}) {
                    size_t p = inner.find(op);
                    if (p != std::string::npos) {
                        f.name = trim(inner.substr(0, p));
                        f.op = op;
                        f.value = trim(inner.substr(p + std::string(op).size()));
                        break;
                    }
                }
                if (f.name.empty()) {
                    f.name = trim(inner);
                    f.value = "";
                }
            }
            if (!eval_feature(f, env)) result = false;
            saw_feature = true;
            i = k < q.size() ? k + 1 : q.size();
        } else {
            ++i;
        }
    }
    if (!saw_feature && result) return !negate;
    return negate ? !result : result;
}

}  // namespace

bool media_matches(const std::string& query, const MediaEnv& env) {
    const std::string q = trim(query);
    if (q.empty()) return true;
    // Top-level "and"/"or" chains: `and` binds tighter than the comma union.
    for (const std::string& part : split_commas(q)) {
        std::string p = trim(part);
        if (p.empty()) continue;
        // "screen and (min-width: 768px)" -> evaluate each side of `and`.
        std::vector<std::string> terms;
        int depth = 0;
        std::string cur;
        const std::string lp = lower(p);
        for (size_t i = 0; i < p.size();) {
            const char c = p[i];
            if (c == '(') ++depth;
            if (c == ')') --depth;
            if (depth == 0 && lp.compare(i, 5, " and ") == 0) {
                terms.push_back(trim(cur));
                cur.clear();
                i += 5;
                continue;
            }
            cur.push_back(c);
            ++i;
        }
        terms.push_back(trim(cur));
        bool all = true;
        for (const std::string& t : terms) {
            if (t.empty()) continue;
            if (!eval_query(t, env)) all = false;
        }
        if (all) return true;
    }
    return false;
}

bool supports_matches(const std::string& condition) {
    const std::string c = lower(trim(condition));
    if (c.empty()) return true;
    bool negate = false;
    std::string body = c;
    if (body.rfind("not ", 0) == 0) {
        negate = true;
        body = trim(body.substr(4));
    }
    // "(display: grid) and (gap: 1rem)" -> every feature must be known.
    bool ok = true;
    int depth = 0;
    std::string cur;
    std::vector<std::string> terms;
    for (size_t i = 0; i < body.size(); ++i) {
        if (body[i] == '(') ++depth;
        if (body[i] == ')') --depth;
        if (depth == 0 && body.compare(i, 5, " and ") == 0) {
            terms.push_back(cur);
            cur.clear();
            i += 4;
            continue;
        }
        cur.push_back(body[i]);
    }
    terms.push_back(cur);
    static const char* known[] = {"display", "grid", "flex", "gap", "color", "background",
                                  "border", "border-radius", "width", "height", "position",
                                  "transform", "transition", "opacity", "margin", "padding",
                                  "font", "text", "box-shadow", "aspect-ratio", "inset",
                                  "container", "clip-path", "object-fit", "animation",
                                  "overflow", "isolation", "filter", "backdrop-filter",
                                  "white-space", "counter-reset", "counter-increment"};
    for (std::string& t : terms) {
        std::string s = trim(t);
        if (s.empty()) continue;
        if (s.front() == '(' && s.back() == ')') s = trim(s.substr(1, s.size() - 2));
        size_t colon = s.find(':');
        if (colon == std::string::npos) {
            ok = false;
            continue;
        }
        const std::string prop = trim(s.substr(0, colon));
        bool found = false;
        for (const char* k : known)
            if (prop.find(k) != std::string::npos) found = true;
        if (!found) ok = false;
    }
    return negate ? !ok : ok;
}

// ---- var() substitution ---------------------------------------------------

namespace {

bool is_var_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '.';
}

size_t matching_paren(const std::string& s, size_t open) {
    int depth = 0;
    for (size_t i = open; i < s.size(); ++i) {
        if (s[i] == '(') ++depth;
        if (s[i] == ')') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

}  // namespace

using VarLookup = std::function<bool(const std::string&, std::string&)>;

std::string resolve_vars(const std::string& value, const VarLookup& lookup, int depth) {
    if (value.find("var(") == std::string::npos) return value;
    if (depth > 16) return value;
    std::string out;
    size_t i = 0;
    while (i < value.size()) {
        const size_t at = value.find("var(", i);
        if (at == std::string::npos) {
            out.append(value, i, std::string::npos);
            break;
        }
        out.append(value, i, at - i);
        const size_t close = matching_paren(value, at + 3);
        if (close == std::string::npos) {
            out.append(value, at, std::string::npos);
            break;
        }
        std::string args = value.substr(at + 4, close - at - 4);
        std::string name, fallback;
        const size_t comma = args.find(',');
        if (comma == std::string::npos) {
            name = trim(args);
        } else {
            name = trim(args.substr(0, comma));
            fallback = trim(args.substr(comma + 1));
        }
        std::string replacement;
        bool found = lookup(name, replacement);
        if (found) {
            replacement = resolve_vars(replacement, lookup, depth + 1);
            // A definition that resolves back into a var() (a self-referential or
            // too-deep chain) is not a usable value: use the fallback, which is
            // what the browser does. Vector sizes every icon with
            // `calc(var(--font-size-medium, 1rem) + 4px)`; leaving the raw chain
            // in place made the whole navbar 4px tall.
            if (!fallback.empty() && replacement.find("var(") != std::string::npos) {
                replacement = resolve_vars(fallback, lookup, depth + 1);
            }
        } else if (!fallback.empty()) {
            replacement = resolve_vars(fallback, lookup, depth + 1);
        }
        out += replacement;
        i = close + 1;
    }
    return trim(out);
}

std::string resolve_value(const std::string& value,
                          const std::unordered_map<std::string, std::string>& props,
                          int depth) {
    VarLookup lookup = [&props](const std::string& name, std::string& out) {
        auto it = props.find(name);
        if (it == props.end()) return false;
        out = it->second;
        return true;
    };
    return resolve_vars(value, lookup, depth);
}

}  // namespace nordwind
