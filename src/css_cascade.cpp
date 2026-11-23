#include "css.h"
#include "js.h"
#include "dom.h"
#include "js.h"

#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstring>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <unordered_set>
#include <unordered_map>
#include <utility>
#include <vector>

namespace nordwind {
namespace {

// ---- cascade instrumentation ---------------------------------------------
// Per-element stage timers and work counters, off unless NW_DEBUG_CASCADE_STATS
// is set. The top-level `time: cascade` line bundles CSS parse + the document
// cascade; these numbers say which part of the cascade the time is in.
struct CascadeStats {
    bool on = false;
    long long elements = 0;
    long long candidates = 0;   // candidate rules offered by the index
    long long matched_decls = 0;// declarations in rules that matched
    long long applied = 0;      // longhands written to computed_style
    long long cand_el = 0;      // declarations routed to the element
    long long cand_pseudo = 0;  // declarations routed to pseudo buckets
    long long empty_values = 0; // declarations dropped as invalid (empty resolved value)
    long long iterated = 0;     // candidates visited by the declaration-apply loop
    long long custom_decls = 0; // --* declarations seen by the apply loop
    long long scope_props = 0;  // --* entries resolved per element
    long long expanded_n = 0;   // longhands produced by expand_declaration
    long long vars = 0;         // resolve_vars calls
    long long bloom_pruned = 0; // selector candidates rejected by the ancestor bloom
    double setup_ms = 0, collect_ms = 0, match_ms = 0, sort_ms = 0;
    double custom_ms = 0, apply_ms = 0, pseudo_ms = 0, expand_ms = 0;
};

CascadeStats g_stats;

void stats_begin() {
    g_stats = CascadeStats{};
    g_stats.on = std::getenv("NW_DEBUG_CASCADE_STATS") != nullptr;
}

void report_cascade_stats(const char* why) {
    if (!g_stats.on) return;
    std::fprintf(stderr,
                 "cascade: %s elements %lld candidates %lld matched-decls %lld applied %lld "
                 "vars %lld bloom %lld cand-el %lld cand-pseudo %lld empty %lld iter %lld exp %lld "
                 "custom %lld scope %lld | setup %.1fms collect %.1fms match %.1fms sort %.1fms "
                 "custom %.1fms apply %.1fms (expand %.1fms) pseudo %.1fms\n",
                 why, g_stats.elements, g_stats.candidates, g_stats.matched_decls,
                 g_stats.applied, g_stats.vars, g_stats.bloom_pruned, g_stats.cand_el,
                 g_stats.cand_pseudo,
                 g_stats.empty_values, g_stats.iterated, g_stats.expanded_n,
                 g_stats.custom_decls, g_stats.scope_props,
                 g_stats.setup_ms, g_stats.collect_ms,
                 g_stats.match_ms, g_stats.sort_ms, g_stats.custom_ms, g_stats.apply_ms,
                 g_stats.expand_ms, g_stats.pseudo_ms);
}

using StageClock = std::chrono::steady_clock;
inline double ms_between(StageClock::time_point a, StageClock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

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
    bool pending = false;
    for (char c : s) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            pending = !out.empty();
            continue;
        }
        if (pending) out.push_back(' ');
        pending = false;
        out.push_back(c);
    }
    return out;
}

bool is_ident_char(char c) {
    return std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_' || c == '\\';
}

// ---- selector model -------------------------------------------------------

struct AttrSel {
    std::string name, op, value;
    bool ci = false;
};

struct Pseudo {
    std::string name, arg;
    bool element = false;
};

struct Compound {
    std::string tag;  // "" or "*" = any
    std::string id;
    std::vector<std::string> classes;
    std::vector<AttrSel> attrs;
    std::vector<Pseudo> pseudos;
    bool empty() const {
        return tag.empty() && id.empty() && classes.empty() && attrs.empty() && pseudos.empty();
    }
};

struct Part {
    char comb = ' ';  // relation of this part to the part on its left
    Compound c;
};
using Parts = std::vector<Part>;

size_t matching_paren(const std::string& s, size_t open) {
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
        if (c == '(') ++depth;
        if (c == ')') {
            --depth;
            if (depth == 0) return i;
        }
    }
    return std::string::npos;
}

std::vector<std::string> split_top_commas(const std::string& s) {
    std::vector<std::string> out;
    int depth = 0;
    char quote = 0;
    std::string cur;
    for (char c : s) {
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

Parts parse_complex(const std::string& text);

// Nested selector lists (:is/:not/:where/:has) parsed once and cached.
const Parts& nested_parts(const std::string& text) {
    static std::unordered_map<std::string, Parts> cache;
    auto it = cache.find(text);
    if (it != cache.end()) return it->second;
    Parts parsed = parse_complex(text);
    return cache.emplace(text, std::move(parsed)).first->second;
}

const Parts& cached_complex(const std::string& text) {
    static std::unordered_map<std::string, Parts> cache;
    auto it = cache.find(text);
    if (it != cache.end()) return it->second;
    return cache.emplace(text, parse_complex(text)).first->second;
}

// ---- ancestor bloom -------------------------------------------------------
// A 64-bit bloom of the tags/ids/classes an element's ancestors carry. Matching
// a descendant selector re-walks ancestors for every candidate rule; a bloom
// test rejects the candidates whose ancestor tokens cannot be present, with no
// false negatives (collisions only add work, never change a match).
inline std::uint64_t bloom_token(const std::string& s) {
    std::uint64_t h = 1469598103934665603ull;
    for (unsigned char c : s) {
        h ^= c;
        h *= 1099511628211ull;
    }
    return 1ull << (h & 63u);
}

inline std::uint64_t bloom_node(const Node* n) {
    std::uint64_t b = 0;
    if (!n || n->type != NodeType::Element) return b;
    b |= bloom_token("t:" + lower(n->tag));
    for (const auto& kv : n->attrs) {
        if (kv.first == "id") b |= bloom_token("i:" + kv.second);
    }
    const std::string& cls = n->get_attr("class");
    size_t i = 0;
    while (i < cls.size()) {
        while (i < cls.size() && std::isspace(static_cast<unsigned char>(cls[i]))) ++i;
        const size_t start = i;
        while (i < cls.size() && !std::isspace(static_cast<unsigned char>(cls[i]))) ++i;
        if (i > start) b |= bloom_token("c:" + cls.substr(start, i - start));
    }
    return b;
}

// Tokens of every part that is guaranteed to be an ancestor of the subject.
// Sibling combinators (`+`, `~`) make that untrue, so those selectors opt out.
std::uint64_t ancestor_required(const Parts& parts) {
    if (parts.size() < 2) return 0;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        const char comb = parts[i + 1].comb;
        if (comb != ' ' && comb != '>') return 0;
    }
    std::uint64_t req = 0;
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        const Compound& c = parts[i].c;
        if (!c.tag.empty() && c.tag != "*") req |= bloom_token("t:" + c.tag);
        if (!c.id.empty()) req |= bloom_token("i:" + c.id);
        for (const std::string& cl : c.classes) req |= bloom_token("c:" + cl);
    }
    return req;
}

// ---- selector dependency metadata (NEA-V2 phase A) ------------------------
// What a selector reads from the tree, compiled once per selector text. Nothing
// consumes this yet except the tests and the invalidation design: the point is
// that invalidation never re-parses selector strings, and that the flags are a
// conservative superset of what the matcher reads.
enum DepFlag : std::uint32_t {
    kDepOwnId = 1u << 0,
    kDepOwnClass = 1u << 1,
    kDepOwnAttribute = 1u << 2,
    kDepOwnState = 1u << 3,
    kDepAncestor = 1u << 4,
    kDepPreviousSibling = 1u << 6,
    kDepNextSibling = 1u << 7,
    kDepStructural = 1u << 8,
    kDepHas = 1u << 9,
    kDepDynamic = 1u << 11,
    kDepNthChild = 1u << 12,
};

struct SelectorDeps {
    std::uint32_t flags = 0;
    std::vector<std::string> own_classes, ancestor_classes, sibling_classes;
    std::vector<std::string> own_ids, ancestor_ids;
    bool depends_on_subtree = false;
};

bool is_structural_pseudo(const std::string& name) {
    return name == "nth-child" || name == "nth-of-type" || name == "first-child" ||
           name == "last-child" || name == "only-child" || name == "first-of-type" ||
           name == "last-of-type" || name == "only-of-type";
}

bool is_dynamic_pseudo(const std::string& name) {
    return name == "hover" || name == "active" || name == "focus" || name == "focus-visible" ||
           name == "focus-within" || name == "visited";
}

SelectorDeps compute_selector_deps(const Parts& parts) {
    SelectorDeps d;
    if (parts.empty()) return d;
    const size_t last = parts.size() - 1;
    // Subject compound.
    {
        const Compound& c = parts[last].c;
        if (!c.id.empty()) { d.flags |= kDepOwnId; d.own_ids.push_back(c.id); }
        for (const std::string& cl : c.classes) { d.flags |= kDepOwnClass; d.own_classes.push_back(cl); }
        if (!c.attrs.empty()) d.flags |= kDepOwnAttribute;
        for (const Pseudo& p : c.pseudos) {
            if (p.name == "has") { d.flags |= kDepHas; d.depends_on_subtree = true; }
            else if (is_structural_pseudo(p.name)) {
                d.flags |= kDepStructural;
                if (p.name.rfind("nth-", 0) == 0) d.flags |= kDepNthChild;
            } else if (is_dynamic_pseudo(p.name)) d.flags |= kDepDynamic;
            else if (p.name == "checked" || p.name == "disabled" || p.name == "enabled" ||
                     p.name == "required" || p.name == "optional" || p.name == "open")
                d.flags |= kDepOwnState;
        }
    }
    // Everything to the left is an ancestor only when the combinator joining it
    // to its right is descendant/child; `+`/`~` are siblings.
    for (size_t i = 0; i + 1 < parts.size(); ++i) {
        const Part& part = parts[i];
        const char comb = parts[i + 1].comb;
        const bool sibling = comb == '+' || comb == '~';
        if (sibling) {
            d.flags |= (comb == '+') ? kDepPreviousSibling : kDepNextSibling;
            for (const std::string& cl : part.c.classes) d.sibling_classes.push_back(cl);
        } else {
            d.flags |= kDepAncestor;
            for (const std::string& cl : part.c.classes) d.ancestor_classes.push_back(cl);
            if (!part.c.id.empty()) d.ancestor_ids.push_back(part.c.id);
            if (!part.c.attrs.empty()) d.flags |= kDepOwnAttribute;
        }
        for (const Pseudo& p : part.c.pseudos) {
            if (p.name == "has") { d.flags |= kDepHas; d.depends_on_subtree = true; }
            if (is_structural_pseudo(p.name)) d.flags |= kDepStructural | kDepNthChild;
            if (is_dynamic_pseudo(p.name)) d.flags |= kDepDynamic;
        }
    }
    return d;
}

const SelectorDeps& cached_selector_deps(const std::string& text) {
    static std::unordered_map<std::string, SelectorDeps> cache;
    auto it = cache.find(text);
    if (it != cache.end()) return it->second;
    return cache.emplace(text, compute_selector_deps(cached_complex(text))).first->second;
}

// Per-selector compiled data, keyed by the ComplexSelector's address (rules live
// in a stable vector for the sheet's lifetime). Matching asks for this once per
// candidate rule per element — 4M string-keyed lookups on a Wikipedia article
// before this cache became pointer-keyed.
struct CompiledSelector {
    const Parts* parts = nullptr;
    std::uint64_t ancestor_required = 0;
};

std::unordered_map<const ComplexSelector*, CompiledSelector>& compiled_cache() {
    static std::unordered_map<const ComplexSelector*, CompiledSelector> cache;
    return cache;
}
void clear_compiled_selectors() { compiled_cache().clear(); }

const CompiledSelector& compiled_selector(const ComplexSelector& cs) {
    auto& cache = compiled_cache();
    auto it = cache.find(&cs);
    if (it != cache.end()) return it->second;
    CompiledSelector c;
    c.parts = &cached_complex(cs.text);
    c.ancestor_required = ancestor_required(*c.parts);
    return cache.emplace(&cs, c).first->second;
}

const std::uint64_t& cached_ancestor_required(const std::string& text) {
    static std::unordered_map<std::string, std::uint64_t> cache;
    auto it = cache.find(text);
    if (it != cache.end()) return it->second;
    const Parts& parts = cached_complex(text);
    return cache.emplace(text, ancestor_required(parts)).first->second;
}

// CSS escapes in identifiers: `\:` in Tailwind/Bootstrap's `lg:d-flex` utilities,
// `\.` in numeric class names, and `\3A ` hex escapes. The escape is swallowed and
// the literal character kept, so the selector compares against the real class
// attribute value.
std::string unescape_ident(const std::string& in) {
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\' || i + 1 >= in.size()) {
            out.push_back(in[i]);
            continue;
        }
        size_t j = i + 1;
        if (std::isxdigit(static_cast<unsigned char>(in[j]))) {
            unsigned cp = 0;
            size_t digits = 0;
            while (j < in.size() && digits < 6 && std::isxdigit(static_cast<unsigned char>(in[j]))) {
                const char h = in[j];
                cp = cp * 16 + static_cast<unsigned>((h <= '9') ? h - '0' : (std::tolower(h) - 'a' + 10));
                ++j;
                ++digits;
            }
            if (j < in.size() && std::isspace(static_cast<unsigned char>(in[j]))) ++j;
            if (cp < 0x80) out.push_back(static_cast<char>(cp));
            else out.append("?");
            i = j - 1;
        } else {
            out.push_back(in[j]);
            i = j;
        }
    }
    return out;
}

// Reads an identifier, keeping escapes intact ("lg\:d-flex" stays one token);
// unescape_ident() turns them back into real characters afterwards.
std::string scan_ident(const std::string& s, size_t& i) {
    std::string out;
    while (i < s.size()) {
        if (s[i] == '\\') {
            out.push_back(s[i++]);
            if (i >= s.size()) break;
            if (std::isxdigit(static_cast<unsigned char>(s[i]))) {
                size_t digits = 0;
                while (i < s.size() && digits < 6 && std::isxdigit(static_cast<unsigned char>(s[i]))) {
                    out.push_back(s[i++]);
                    ++digits;
                }
                if (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) out.push_back(s[i++]);
            } else {
                out.push_back(s[i++]);
            }
            continue;
        }
        if (!is_ident_char(s[i])) break;
        out.push_back(s[i++]);
    }
    return out;
}

void parse_compound(const std::string& s, size_t& i, Compound& c) {
    while (i < s.size()) {
        const char ch = s[i];
        if (ch == ' ' || ch == '>' || ch == '+' || ch == '~') break;
        if (ch == '*') {
            c.tag = "*";
            ++i;
        } else if (ch == '#') {
            ++i;
            const std::string name = scan_ident(s, i);
            if (!name.empty()) c.id = unescape_ident(name);
        } else if (ch == '.') {
            ++i;
            const std::string name = scan_ident(s, i);
            if (!name.empty()) c.classes.push_back(unescape_ident(name));
        } else if (ch == '[') {
            const size_t close = s.find(']', i);
            const std::string inner = s.substr(i + 1, (close == std::string::npos ? s.size() : close) - i - 1);
            AttrSel a;
            size_t p = 0;
            while (p < inner.size() && !std::isspace(static_cast<unsigned char>(inner[p])) && inner[p] != '=' &&
                   inner[p] != '~' && inner[p] != '|' && inner[p] != '^' && inner[p] != '$' && inner[p] != '*') {
                a.name.push_back(inner[p++]);
            }
            while (p < inner.size() && std::isspace(static_cast<unsigned char>(inner[p]))) ++p;
            if (p < inner.size()) {
                if (inner[p] == '~' || inner[p] == '|' || inner[p] == '^' || inner[p] == '$' || inner[p] == '*') {
                    a.op.push_back(inner[p++]);
                }
                if (p < inner.size() && inner[p] == '=') {
                    a.op.push_back('=');
                    ++p;
                }
                while (p < inner.size() && std::isspace(static_cast<unsigned char>(inner[p]))) ++p;
                std::string value;
                if (p < inner.size() && (inner[p] == '"' || inner[p] == '\'')) {
                    const char q = inner[p++];
                    while (p < inner.size() && inner[p] != q) value.push_back(inner[p++]);
                    if (p < inner.size()) ++p;
                } else {
                    while (p < inner.size() && !std::isspace(static_cast<unsigned char>(inner[p]))) value.push_back(inner[p++]);
                }
                a.value = value;
                while (p < inner.size() && std::isspace(static_cast<unsigned char>(inner[p]))) ++p;
                if (p < inner.size() && (inner[p] == 'i' || inner[p] == 'I')) a.ci = true;
            }
            if (!a.name.empty()) c.attrs.push_back(std::move(a));
            i = close == std::string::npos ? s.size() : close + 1;
        } else if (ch == ':') {
            bool element = false;
            ++i;
            if (i < s.size() && s[i] == ':') {
                element = true;
                ++i;
            }
            std::string name;
            while (i < s.size() && is_ident_char(s[i])) name.push_back(s[i++]);
            Pseudo p;
            p.name = lower(name);
            p.element = element;
            if (i < s.size() && s[i] == '(') {
                const size_t close = matching_paren(s, i);
                p.arg = s.substr(i + 1, (close == std::string::npos ? s.size() : close) - i - 1);
                i = close == std::string::npos ? s.size() : close + 1;
            }
            if (!p.name.empty()) c.pseudos.push_back(std::move(p));
        } else if (is_ident_char(ch)) {
            std::string name;
            while (i < s.size() && is_ident_char(s[i])) name.push_back(s[i++]);
            // namespace prefix: svg|a -> a
            const size_t bar = name.find('|');
            if (bar != std::string::npos) name = name.substr(bar + 1);
            if (!name.empty()) c.tag = lower(name);
        } else {
            ++i;  // stray character
        }
    }
}

Parts parse_complex(const std::string& raw) {
    Parts parts;
    const std::string s = trim(raw);
    size_t i = 0;
    char pending_comb = 0;  // 0 = none yet
    while (i < s.size()) {
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i >= s.size()) break;
        char comb = pending_comb ? pending_comb : ' ';
        if (s[i] == '>' || s[i] == '+' || s[i] == '~') {
            comb = s[i++];
            while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        }
        Compound c;
        parse_compound(s, i, c);
        if (!c.empty() || !parts.empty()) {
            Part p;
            p.comb = parts.empty() ? ' ' : comb;
            p.c = std::move(c);
            parts.push_back(std::move(p));
        }
        pending_comb = 0;
        while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i]))) ++i;
        if (i < s.size() && (s[i] == '>' || s[i] == '+' || s[i] == '~')) {
            pending_comb = s[i++];
        }
    }
    return parts;
}

// ---- matching -------------------------------------------------------------

bool match_nth(int index, const std::string& arg_raw) {
    const std::string arg = lower(trim(arg_raw));
    if (arg == "odd") return index % 2 == 1;
    if (arg == "even") return index % 2 == 0;
    const size_t npos = arg.find('n');
    if (npos == std::string::npos) {
        char* end = nullptr;
        const long v = std::strtol(arg.c_str(), &end, 10);
        return end != arg.c_str() && v == index;
    }
    std::string a_text = trim(arg.substr(0, npos));
    std::string b_text = trim(arg.substr(npos + 1));
    long a = 1;
    if (a_text == "-") a = -1;
    else if (!a_text.empty()) a = std::strtol(a_text.c_str(), nullptr, 10);
    long b = 0;
    if (!b_text.empty()) b = std::strtol(b_text.c_str(), nullptr, 10);
    if (a == 0) return index == b;
    const long delta = index - b;
    if (a > 0) return delta >= 0 && delta % a == 0;
    return delta <= 0 && (-delta) % (-a) == 0;
}

std::vector<const Node*> element_siblings(const Node* n) {
    std::vector<const Node*> out;
    const Node* parent = n ? n->parent : nullptr;
    if (!parent) return out;
    for (const auto& c : parent->children)
        if (c->type == NodeType::Element) out.push_back(c.get());
    return out;
}

bool match_compound(const Node* n, const Compound& c);
bool match_parts(const Node* n, const Parts& parts, size_t idx);

bool match_simple_list(const Node* n, const std::string& arg, bool negate_all) {
    if (trim(arg).empty()) return false;
    for (const std::string& piece : split_top_commas(arg)) {
        if (piece.empty()) continue;
        bool hit = false;
        const Parts& parts = nested_parts(piece);
        if (parts.empty()) continue;
        // A :where()/:is()/:not() argument may itself be a complex selector
        // (".space-y-4>:not(:last-child)"); matching only the trailing compound
        // made every element that is not a last child match, which inflated
        // margins and heights across whole pages.
        hit = match_parts(n, parts, parts.size() - 1);
        if (negate_all ? hit : hit) {
            if (negate_all) return false;
            return true;
        }
    }
    return negate_all ? true : false;
}

bool has_descendant_match(const Node* n, const std::string& arg) {
    std::string sel = trim(arg);
    bool child_only = false;
    if (!sel.empty() && sel[0] == '>') {
        child_only = true;
        sel = trim(sel.substr(1));
    }
    const Parts& parts = nested_parts(sel);
    if (parts.empty()) return false;
    std::vector<const Node*> stack;
    for (const auto& c : n->children)
        if (!child_only || c->type == NodeType::Element) stack.push_back(c.get());
    while (!stack.empty()) {
        const Node* cur = stack.back();
        stack.pop_back();
        if (cur->type == NodeType::Element) {
            // `:has()` takes a *relative* selector anchored at this element, so
            // the whole selector has to match, not just its rightmost compound.
            // Testing the rightmost only made `.doljm:has(.Egmwab :first-child)`
            // true whenever any descendant was a first child, which turned on
            // Google's hidden search-field chevron.
            if (match_parts(cur, parts, parts.size() - 1)) {
                if (parts.size() == 1) return true;
                for (const Node* a = cur->parent; a && a != n; a = a->parent) {
                    if (a->type == NodeType::Element && match_compound(a, parts[0].c)) return true;
                }
            }
        }
        if (!child_only)
            for (const auto& c : cur->children) stack.push_back(c.get());
    }
    return false;
}

// Defined below with the cascade context; :hover/:focus only match when the
// caller forces the state.
bool state_forced(const std::string& name);
const Node* hover_node_for_cascade();

bool match_pseudo(const Node* n, const Pseudo& p) {
    const std::string& name = p.name;
    if (p.element) return true;  // ::before/::after/... approximated on the element
    // Legacy single-colon pseudo-elements (`:after`, `:before`) are parsed as
    // pseudo-classes; without this they matched nothing, so Carbon's
    // `...-wrap-bg:after{backdrop-filter:blur(8px)}` never reached the element
    // and the photo-backed ad card stayed a hard, unreadable photo.
    if (name == "before" || name == "after" || name == "first-line" || name == "first-letter" ||
        name == "backdrop")
        return true;
    if (name == "root") return n->parent == nullptr || n->parent->type != NodeType::Element;
    if (name == "host" || name == "host-context") return true;
    if (name == "first-child" || name == "last-child" || name == "only-child" ||
        name == "first-of-type" || name == "last-of-type" || name == "only-of-type") {
        const std::vector<const Node*> sibs = element_siblings(n);
        auto same_type = [&](const Node* x) { return x->tag == n->tag; };
        if (name == "first-child") return !sibs.empty() && sibs.front() == n;
        if (name == "last-child") return !sibs.empty() && sibs.back() == n;
        if (name == "only-child") return sibs.size() == 1;
        std::vector<const Node*> typed;
        for (const Node* s : sibs)
            if (same_type(s)) typed.push_back(s);
        if (name == "first-of-type") return !typed.empty() && typed.front() == n;
        if (name == "last-of-type") return !typed.empty() && typed.back() == n;
        return typed.size() == 1;
    }
    if (name == "nth-child" || name == "nth-last-child" || name == "nth-of-type" ||
        name == "nth-last-of-type") {
        std::vector<const Node*> sibs = element_siblings(n);
        if (name.find("of-type") != std::string::npos) {
            std::vector<const Node*> typed;
            for (const Node* s : sibs)
                if (s->tag == n->tag) typed.push_back(s);
            sibs = typed;
        }
        if (name.find("last") != std::string::npos) std::reverse(sibs.begin(), sibs.end());
        int index = 0;
        for (size_t k = 0; k < sibs.size(); ++k)
            if (sibs[k] == n) index = static_cast<int>(k) + 1;
        if (index == 0) return false;
        return match_nth(index, p.arg);
    }
    if (name == "not") return match_simple_list(n, p.arg, true);
    if (name == "is" || name == "where" || name == "matches" || name == "-webkit-any" || name == "-moz-any")
        return match_simple_list(n, p.arg, false);
    if (name == "has") return has_descendant_match(n, p.arg);
    if (name == "disabled") return n->has_attr("disabled") || n->get_attr("aria-disabled") == "true";
    if (name == "enabled") return !n->has_attr("disabled");
    if (name == "checked") return n->has_attr("checked") || n->has_attr("selected");
    if (name == "required") return n->has_attr("required");
    if (name == "optional") return !n->has_attr("required");
    if (name == "read-only") return n->has_attr("readonly");
    if (name == "link" || name == "any-link") return n->tag == "a" && n->has_attr("href");
    if (name == "empty") {
        for (const auto& c : n->children) {
            if (c->type == NodeType::Element) return false;
            if (c->type == NodeType::Text && !trim(c->text).empty()) return false;
        }
        return true;
    }
    if (name == "open") return n->get_attr("open") != "";
    if (name == "placeholder-shown") return true;
    if (name == "target") return state_forced("target");
    if (name == "hover" || name == "focus" || name == "focus-visible" || name == "focus-within" ||
        name == "active" || name == "visited") {
        // Real pointer state: the CLI hit-tests `--hover x,y` / `--click x,y`
        // and records the element here. `:hover` matches the element and its
        // ancestors (as in a browser); `:focus`/`:focus-within` only that
        // subtree. `NW_STATE=hover` still forces the state globally for a
        // static screenshot.
        const Node* h = hover_node_for_cascade();
        if (h && (name == "hover" || name == "active")) {
            for (const Node* p = h; p; p = p->parent)
                if (p == n) return true;
        } else if (h && name == "focus-within") {
            for (const Node* p = h; p; p = p->parent)
                if (p == n) return true;
        } else if (h && (name == "focus" || name == "focus-visible")) {
            if (n == h) return true;
        }
        return state_forced(name);
    }
    if (name == "user-invalid" || name == "invalid" || name == "valid" || name == "indeterminate" ||
        name == "autofill" || name == "default" || name == "fullscreen" || name == "modal" ||
        name == "popover-open" || name == "playing" || name == "paused" || name == "defined" ||
        name == "scope" || name == "selected") {
        return false;
    }
    if (name == "lang" || name == "dir" || name == "state" || name == "current") return false;
    return false;
}

bool match_attr(const Node* n, const AttrSel& a) {
    const std::string* found = n->attr(a.name);
    if (!found) return false;
    if (a.op.empty()) return true;
    const std::string actual = a.ci ? lower(*found) : *found;
    std::string expected = a.ci ? lower(a.value) : a.value;
    if (a.op == "=") return actual == expected;
    if (a.op == "~=") {
        for (const std::string& tok : [&] {
                 std::vector<std::string> out;
                 std::string cur;
                 for (char c : actual) {
                     if (std::isspace(static_cast<unsigned char>(c))) {
                         if (!cur.empty()) out.push_back(cur);
                         cur.clear();
                     } else {
                         cur.push_back(c);
                     }
                 }
                 if (!cur.empty()) out.push_back(cur);
                 return out;
             }())
            if (tok == expected) return true;
        return false;
    }
    if (a.op == "|=") return actual == expected || actual.rfind(expected + "-", 0) == 0;
    if (a.op == "^=") return !expected.empty() && actual.rfind(expected, 0) == 0;
    if (a.op == "$=")
        return !expected.empty() && actual.size() >= expected.size() &&
               actual.compare(actual.size() - expected.size(), expected.size(), expected) == 0;
    if (a.op == "*=") return !expected.empty() && actual.find(expected) != std::string::npos;
    return false;
}

// Case-insensitive, allocation-free tag compare. `lower(n->tag)` allocated a
// string for every candidate rule tested against every element.
bool tag_is(const std::string& tag, const std::string& want) {
    if (tag.size() != want.size()) return false;
    for (size_t i = 0; i < tag.size(); ++i) {
        const unsigned char a = static_cast<unsigned char>(tag[i]);
        const unsigned char b = static_cast<unsigned char>(want[i]);
        if (a == b) continue;
        if (std::tolower(a) != std::tolower(b)) return false;
    }
    return true;
}

bool match_compound(const Node* n, const Compound& c) {
    if (!n || n->type != NodeType::Element) return false;
    if (!c.tag.empty() && c.tag != "*" && !tag_is(n->tag, c.tag)) return false;
    if (!c.id.empty()) {
        const std::string* id = n->attr("id");
        if (!id || *id != c.id) return false;
    }
    for (const std::string& cls : c.classes)
        if (!n->has_class(cls)) return false;
    for (const AttrSel& a : c.attrs)
        if (!match_attr(n, a)) return false;
    for (const Pseudo& p : c.pseudos)
        if (!match_pseudo(n, p)) return false;
    return true;
}

const Node* prev_element_sibling(const Node* n) {
    const Node* parent = n->parent;
    if (!parent) return nullptr;
    const Node* prev = nullptr;
    for (const auto& c : parent->children) {
        if (c.get() == n) return prev;
        if (c->type == NodeType::Element) prev = c.get();
    }
    return nullptr;
}

bool match_parts(const Node* n, const Parts& parts, size_t idx) {
    if (!match_compound(n, parts[idx].c)) return false;
    if (idx == 0) return true;
    const char comb = parts[idx].comb;
    if (comb == '>') {
        const Node* p = n->parent;
        return p && p->type == NodeType::Element && match_parts(p, parts, idx - 1);
    }
    if (comb == '+') {
        const Node* s = prev_element_sibling(n);
        return s && match_parts(s, parts, idx - 1);
    }
    if (comb == '~') {
        for (const Node* s = prev_element_sibling(n); s; s = prev_element_sibling(s))
            if (match_parts(s, parts, idx - 1)) return true;
        return false;
    }
    for (const Node* p = n->parent; p && p->type == NodeType::Element; p = p->parent)
        if (match_parts(p, parts, idx - 1)) return true;
    return false;
}

int spec_of_parts(const Parts& parts);

int spec_of_compound(const Compound& c) {
    int spec = 0;
    if (!c.id.empty()) spec += 10000;
    spec += 100 * static_cast<int>(c.classes.size() + c.attrs.size());
    if (!c.tag.empty() && c.tag != "*") spec += 1;
    for (const Pseudo& p : c.pseudos) {
        if (p.element) {
            spec += 1;
        } else if (p.name == "where") {
            // zero
        } else if (p.name == "is" || p.name == "not" || p.name == "has" || p.name == "matches") {
            int best = 0;
            for (const std::string& piece : split_top_commas(p.arg)) best = std::max(best, spec_of_parts(nested_parts(piece)));
            spec += best;
        } else {
            spec += 100;
        }
    }
    return spec;
}

int spec_of_parts(const Parts& parts) {
    int spec = 0;
    for (const Part& p : parts) spec += spec_of_compound(p.c);
    return spec;
}

// ---- shorthand expansion --------------------------------------------------

bool is_length_token(const std::string& t) {
    return !parse_length(t, 16, 16).is_auto ? parse_length(t, 16, 16).valid
                                            : true;
}

std::vector<std::string> split_space_values(const std::string& value) {
    std::vector<std::string> v;
    std::string cur;
    int depth = 0;
    for (char c : value) {
        if (c == '(') ++depth;
        if (c == ')') --depth;
        if (std::isspace(static_cast<unsigned char>(c)) && depth == 0) {
            if (!cur.empty()) v.push_back(cur);
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) v.push_back(cur);
    return v;
}

void expand_box_values(const std::string& prefix, const std::string& value,
                       std::vector<std::pair<std::string, std::string>>& out) {
    const std::vector<std::string> v = split_space_values(value);
    if (v.empty()) return;
    std::string top = v[0], right = v[0], bottom = v[0], left = v[0];
    if (v.size() == 2) {
        right = left = v[1];
    } else if (v.size() == 3) {
        right = left = v[1];
        bottom = v[2];
    } else if (v.size() >= 4) {
        right = v[1];
        bottom = v[2];
        left = v[3];
    }
    out.push_back({prefix + "-top", top});
    out.push_back({prefix + "-right", right});
    out.push_back({prefix + "-bottom", bottom});
    out.push_back({prefix + "-left", left});
}

void expand_border_side(const std::string& side, const std::string& value,
                        std::vector<std::pair<std::string, std::string>>& out) {
    std::vector<std::string> v;
    std::string cur;
    for (char c : value) {
        if (std::isspace(static_cast<unsigned char>(c))) {
            if (!cur.empty()) v.push_back(cur);
            cur.clear();
            continue;
        }
        cur.push_back(c);
    }
    if (!cur.empty()) v.push_back(cur);
    std::string width = "medium", style = "solid", color = "currentColor";
    for (const std::string& t : v) {
        const std::string lt = lower(t);
        if (lt == "none" || lt == "hidden" || lt == "solid" || lt == "dashed" || lt == "dotted" ||
            lt == "double" || lt == "groove" || lt == "ridge" || lt == "inset" || lt == "outset") {
            style = lt;
        } else if (parse_length(t, 16, 16).valid || lt == "thin" || lt == "medium" || lt == "thick") {
            width = (lt == "thin") ? "1px" : (lt == "medium") ? "3px" : (lt == "thick") ? "5px" : t;
        } else if (lt != "!important") {
            color = t;
        }
    }
    out.push_back({"border-" + side + "-width", width});
    out.push_back({"border-" + side + "-color", color});
    out.push_back({"border-style", style});
    if (style == "none" || style == "hidden") out.push_back({"border-" + side + "-width", "0"});
}

bool looks_like_color(const std::string& t) {
    const std::string lt = lower(t);
    if (lt == "transparent" || lt == "currentcolor" || lt == "inherit" || lt == "initial" ||
        lt == "unset" || lt == "revert")
        return true;
    if (lt.rfind("var(", 0) == 0) return true;
    if (lt[0] == '#') return true;
    if (lt.rfind("rgb", 0) == 0 || lt.rfind("hsl", 0) == 0 || lt.rfind("oklch", 0) == 0 ||
        lt.rfind("oklab", 0) == 0 || lt.rfind("lab(", 0) == 0 || lt.rfind("lch(", 0) == 0 ||
        lt.rfind("color(", 0) == 0 || lt.rfind("color-mix", 0) == 0 || lt.rfind("light-dark", 0) == 0)
        return true;
    static const char* names[] = {"white",   "black",  "red",    "green",  "blue",    "gray",   "grey",
                                  "silver",  "orange", "yellow", "purple", "teal",    "navy",   "maroon",
                                  "olive",   "lime",   "aqua",   "fuchsia","pink",   "brown",  "cyan",
                                  "magenta", "violet",  "indigo", "gold",   "beige",   "ivory",  "khaki",
                                  "coral",   "salmon",  "crimson","transparent"};
    for (const char* n : names)
        if (lt == n) return true;
    return false;
}

// Names that `expand_declaration` can split or map. Everything else is a plain
// property, so the caller skips the table walk entirely — on Bootstrap's sheet
// that is ~40 string comparisons saved per declaration.
static bool maybe_expands(const std::string& name) {
    static const std::unordered_set<std::string> kNames = {
        "margin", "padding", "border", "border-top", "border-right", "border-bottom",
        "border-left", "border-color", "border-width", "border-style", "border-radius",
        "font", "background", "flex", "flex-flow", "gap", "grid-gap", "grid-template",
        "grid-area", "grid-template", "inset", "overflow", "transition", "animation", "outline", "list-style",
        "place-items", "place-content", "place-self", "text-decoration", "columns", "column-rule",
        "padding-block", "padding-inline", "margin-block", "margin-inline", "inset-block",
        "inset-inline", "padding-block-start", "padding-block-end", "padding-inline-start",
        "padding-inline-end", "margin-block-start", "margin-block-end", "margin-inline-start",
        "margin-inline-end", "inset-block-start", "inset-block-end", "inset-inline-start",
        "inset-inline-end", "scroll-margin", "scroll-padding", "border-inline", "border-block",
        "border-inline-start", "border-inline-end", "border-block-start", "border-block-end",
        "border-inline-width", "border-block-width", "border-inline-color", "border-block-color"};
    return kNames.count(name) > 0;
}

void expand_declaration(const std::string& name, const std::string& value,
                        std::vector<std::pair<std::string, std::string>>& out) {
    if (!maybe_expands(name)) {
        out.push_back({name, value});
        return;
    }
    // Logical properties, LTR-only mapping (Bootstrap 6 writes padding-block /
    // margin-inline everywhere instead of the physical sides).
    {
        struct Logical { const char* logical; const char* physical; bool two_sides; };
        static const Logical kLogical[] = {
            {"padding-block-start", "padding-top", false},
            {"padding-block-end", "padding-bottom", false},
            {"padding-inline-start", "padding-left", false},
            {"padding-inline-end", "padding-right", false},
            {"margin-block-start", "margin-top", false},
            {"margin-block-end", "margin-bottom", false},
            {"margin-inline-start", "margin-left", false},
            {"margin-inline-end", "margin-right", false},
            {"inset-block-start", "top", false},
            {"inset-block-end", "bottom", false},
            {"inset-inline-start", "left", false},
            {"inset-inline-end", "right", false},
        };
        for (const Logical& l : kLogical) {
            if (name == l.logical) {
                out.push_back({l.physical, value});
                return;
            }
        }
        struct LogicalPair { const char* logical; const char* first; const char* second; bool box; };
        static const LogicalPair kPairs[] = {
            {"padding-block", "padding-top", "padding-bottom", true},
            {"padding-inline", "padding-left", "padding-right", true},
            {"margin-block", "margin-top", "margin-bottom", true},
            {"margin-inline", "margin-left", "margin-right", true},
            {"inset-block", "top", "bottom", false},
            {"inset-inline", "left", "right", false},
        };
        for (const LogicalPair& p : kPairs) {
            if (name != p.logical) continue;
            if (p.box) {
                // `padding-inline: a b` maps block-start/eponymous start = a,
                // end = b. Only the two sides in the pair are set; the other
                // axis must be left untouched (this used to write all four).
                const std::vector<std::string> v = split_space_values(value);
                if (v.empty()) return;
                const std::string start = v[0];
                const std::string end = v.size() >= 2 ? v[1] : v[0];
                out.push_back({p.first, start});
                out.push_back({p.second, end});
            } else {
                out.push_back({p.first, value});
                out.push_back({p.second, value});
            }
            return;
        }
    }
    // `grid-template: <rows> / <columns>` sets both tracks. Vector 2022 sizes its
    // whole article column through this shorthand; ignoring it left the page as a
    // single 1fr track with zero-width children.
    if (name == "grid-template") {
        std::vector<std::string> sides;
        std::string cur;
        int depth = 0;
        bool quoted = false;
        for (char c : value) {
            if (c == '"' || c == '\'') quoted = !quoted;
            if (!quoted) {
                if (c == '(') ++depth;
                if (c == ')') --depth;
                if (c == '/' && depth == 0) {
                    sides.push_back(trim(cur));
                    cur.clear();
                    continue;
                }
            }
            cur.push_back(c);
        }
        sides.push_back(trim(cur));
        if (sides.size() == 2) {
            out.push_back({"grid-template-rows", sides[0]});
            out.push_back({"grid-template-columns", sides[1]});
        }
        return;
    }

    if (name == "margin" || name == "padding" || name == "inset") {
        expand_box_values(name, value, out);
        return;
    }
    if (name == "border") {
        std::vector<std::pair<std::string, std::string>> sides;
        expand_border_side("top", value, sides);
        std::string w = "0", col = "currentColor", st = "solid";
        for (auto& kv : sides) {
            if (kv.first == "border-top-width") w = kv.second;
            else if (kv.first == "border-top-color") col = kv.second;
            else if (kv.first == "border-style") st = kv.second;
        }
        out.push_back({"border-width", w});
        out.push_back({"border-color", col});
        out.push_back({"border-style", st});
        for (const char* s : {"top", "right", "bottom", "left"}) {
            out.push_back({std::string("border-") + s + "-width", w});
            out.push_back({std::string("border-") + s + "-color", col});
        }
        return;
    }
    if (name == "border-top" || name == "border-right" || name == "border-bottom" || name == "border-left") {
        expand_border_side(name.substr(7), value, out);
        return;
    }
    if (name == "border-width" || name == "border-color") {
        std::vector<std::pair<std::string, std::string>> sides;
        expand_box_values("", value, sides);
        // expand_box_values yields "-top" keys; rewrite against the property.
        const std::string suffix = name == "border-width" ? "-width" : "-color";
        const std::string base = name == "border-width" ? "border" : "border";
        out.push_back({name, value});
        for (auto& kv : sides) out.push_back({base + kv.first + suffix, kv.second});
        return;
    }
    if (name == "background") {
        // Split into a colour and an image layer.
        std::vector<std::string> tokens;
        std::string cur;
        int depth = 0;
        for (char c : value) {
            if (c == '(') ++depth;
            if (c == ')') --depth;
            if (std::isspace(static_cast<unsigned char>(c)) && depth == 0) {
                if (!cur.empty()) tokens.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) tokens.push_back(cur);
        std::string color = "transparent", image;
        // Commas separate layers ("url(a), linear-gradient(...)"); only the
        // first layer may also carry the background colour.
        std::vector<std::string> layers;
        std::string layer;
        int d2 = 0;
        for (char c : value) {
            if (c == '(') ++d2;
            if (c == ')') --d2;
            if (c == ',' && d2 == 0) {
                layers.push_back(layer);
                layer.clear();
                continue;
            }
            layer.push_back(c);
        }
        if (!trim(layer).empty()) layers.push_back(layer);
        std::string images;
        for (const std::string& l : layers) {
            std::string cur2, img;
            int d3 = 0;
            auto flush = [&]() {
                const std::string lt = lower(cur2);
                if (lt.find("gradient(") != std::string::npos || lt.rfind("url(", 0) == 0 ||
                    lt.rfind("image-set(", 0) == 0) {
                    img = cur2;
                } else if (looks_like_color(cur2)) {
                    color = cur2;
                }
                cur2.clear();
            };
            for (char c : l) {
                if (c == '(') ++d3;
                if (c == ')') --d3;
                if (std::isspace(static_cast<unsigned char>(c)) && d3 == 0) { flush(); continue; }
                cur2.push_back(c);
            }
            flush();
            if (!img.empty()) {
                if (!images.empty()) images += ", ";
                images += img;
            }
        }
        out.push_back({"background-color", color});
        if (!images.empty()) out.push_back({"background-image", images});
        return;
    }
    if (name == "flex") {
        std::vector<std::string> v;
        std::string cur;
        for (char c : value) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) v.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) v.push_back(cur);
        const std::string lv = lower(value);
        if (lv == "none") {
            out.push_back({"flex-grow", "0"});
            out.push_back({"flex-shrink", "0"});
            out.push_back({"flex-basis", "auto"});
            return;
        }
        if (lv == "auto") {
            out.push_back({"flex-grow", "1"});
            out.push_back({"flex-shrink", "1"});
            out.push_back({"flex-basis", "auto"});
            return;
        }
        if (lv == "initial") {
            out.push_back({"flex-grow", "0"});
            out.push_back({"flex-shrink", "1"});
            out.push_back({"flex-basis", "auto"});
            return;
        }
        size_t idx = 0;
        auto t = [&](size_t k) { return k < v.size() ? v[k] : std::string(); };
        if (!t(0).empty() && std::isdigit(static_cast<unsigned char>(t(0)[0]))) {
            out.push_back({"flex-grow", t(0)});
            ++idx;
        }
        if (!t(idx).empty() && std::isdigit(static_cast<unsigned char>(t(idx)[0]))) {
            out.push_back({"flex-shrink", t(idx)});
            ++idx;
        }
        if (!t(idx).empty()) out.push_back({"flex-basis", t(idx)});
        return;
    }
    if (name == "gap" || name == "grid-gap") {
        const size_t sp = value.find(' ');
        out.push_back({"row-gap", sp == std::string::npos ? value : trim(value.substr(0, sp))});
        out.push_back({"column-gap", sp == std::string::npos ? value : trim(value.substr(sp + 1))});
        return;
    }
    if (name == "grid-template" || name == "grid-template-columns") {
        out.push_back({"grid-template-columns", value});
        return;
    }
    if (name == "background-color") {
        out.push_back({"background-color", value});
        return;
    }
    if (name == "background-image") {
        out.push_back({"background-image", value});
        return;
    }
    if (name == "font") {
        std::vector<std::string> v;
        std::string cur;
        for (char c : value) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) v.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) v.push_back(cur);
        size_t size_idx = v.size();
        for (size_t k = 0; k < v.size(); ++k) {
            std::string tok = v[k];
            const size_t slash = tok.find('/');
            if (slash != std::string::npos) tok = tok.substr(0, slash);
            const Length l = parse_length(tok, 16, 16);
            if (l.valid && !l.is_auto) {
                size_idx = k;
                break;
            }
            const std::string lt = lower(tok);
            if (lt == "small" || lt == "medium" || lt == "large" || lt == "x-large") {
                size_idx = k;
                break;
            }
        }
        if (size_idx < v.size()) {
            std::string size = v[size_idx];
            const size_t slash = size.find('/');
            if (slash != std::string::npos) {
                out.push_back({"line-height", size.substr(slash + 1)});
                size = size.substr(0, slash);
            }
            out.push_back({"font-size", size});
            if (size_idx > 0) {
                const std::string w = lower(v[size_idx - 1]);
                if (w == "bold" || w == "bolder" || w == "lighter" || w == "normal" ||
                    std::isdigit(static_cast<unsigned char>(w[0])))
                    out.push_back({"font-weight", v[size_idx - 1]});
                else if (w == "italic" || w == "oblique")
                    out.push_back({"font-style", w});
            }
            std::string family;
            for (size_t k = size_idx + 1; k < v.size(); ++k) family += (family.empty() ? "" : " ") + v[k];
            if (!family.empty()) out.push_back({"font-family", family});
        }
        return;
    }
    if (name == "border-radius" || name == "overflow" || name == "text-decoration" ||
        name == "place-items" || name == "align-content") {
        if (name == "place-items") {
            const size_t sp = value.find(' ');
            const std::string first = sp == std::string::npos ? value : trim(value.substr(0, sp));
            out.push_back({"align-items", first});
            out.push_back({"justify-items", sp == std::string::npos ? first : trim(value.substr(sp + 1))});
            return;
        }
        if (name == "text-decoration") {
            out.push_back({"text-decoration", value});
            return;
        }
        out.push_back({name, value});
        return;
    }
    if (name == "flex-flow") {
        std::vector<std::string> v;
        std::string cur;
        for (char c : value) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) v.push_back(cur);
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        if (!cur.empty()) v.push_back(cur);
        for (const std::string& t : v) {
            const std::string lt = lower(t);
            if (lt == "wrap" || lt == "nowrap" || lt == "wrap-reverse")
                out.push_back({"flex-wrap", lt});
            else if (lt == "row" || lt == "column" || lt == "row-reverse" || lt == "column-reverse")
                out.push_back({"flex-direction", lt});
        }
        return;
    }
    if (name == "text-wrap") {
        // `text-wrap` is its own property: `balance`/`pretty` steer line
        // breaking, `nowrap`/`wrap` mirror white-space and are read as such.
        out.push_back({"text-wrap", value});
        return;
    }
    out.push_back({name, value});
}

// Font-size keywords -> px, plus em/% resolution against the parent.
std::string resolve_font_size(const std::string& value, float parent_size, float root_font) {
    const std::string v = lower(trim(value));
    static const struct {
        const char* name;
        float factor;
    } keywords[] = {{"xx-small", 0.6f}, {"x-small", 0.75f}, {"small", 0.83f},
                    {"medium", 1.0f},   {"large", 1.12f},   {"x-large", 1.5f},
                    {"xx-large", 2.0f}, {"smaller", 0.83f}, {"larger", 1.2f}};
    for (const auto& k : keywords)
        if (v == k.name) return std::to_string(static_cast<int>(std::lround(parent_size * k.factor))) + "px";
    if (v == "inherit") return std::string();
    const Length l = parse_length(v, parent_size, root_font);
    if (!l.valid || l.is_auto) return value;
    float px = l.px + (l.has_percent ? l.percent * parent_size / 100.0f : 0.0f);
    char buf[32];
    std::snprintf(buf, sizeof(buf), "%gpx", px);
    return buf;
}

std::string resolve_line_height(const std::string& value, const std::string& font_size) {
    const std::string v = lower(trim(value));
    if (v == "normal" || v.empty()) return "normal";
    Length l = parse_length(v, 16, 16);
    if (l.valid && !l.is_auto) return value;
    // A bare multiplier stays a multiplier: layout multiplies by font-size.
    return value;
}

// ---- cascade --------------------------------------------------------------

// The pseudo-element tail of a selector (`::name`, or a legacy single-colon
// form), "" when the selector targets an element. Any `::name` counts, not only
// the ones we build.
std::string pseudo_element_of(const std::string& text) {
    std::string s = text;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    const size_t c = s.rfind(':');
    if (c == std::string::npos || c + 1 >= s.size()) return std::string();
    const bool dbl = c > 0 && s[c - 1] == ':';
    const std::string nm = s.substr(c + 1);
    for (char ch : nm) {
        if (!(std::isalnum(static_cast<unsigned char>(ch)) || ch == '-')) return std::string();
    }
    if (dbl) return nm;
    // Legacy single-colon pseudo-elements; `:hover`, `:checked` and friends are
    // ordinary states and must keep matching the element.
    static const char* legacy[] = {"before", "after", "first-line", "first-letter"};
    for (const char* l : legacy)
        if (nm == l) return nm;
    return std::string();
}

// `X::before` / `X:after` rules describe a generated box we do not build. We
// approximate them on the element itself, but only for properties that paint:
// applying their `position`/`inset` to the element collapses real layouts
// (bootstrap.com lost 58px of page height when content/position leaked through).
//
// Any `::name` tail is a pseudo-element, including the ones we do not model —
// `pseudo_element_of` decides, and a rule whose subject is an unmodelled
// pseudo-element is skipped entirely (see the match loop below).
static bool pseudo_paint_prop(const std::string& name) {
    return name.rfind("background", 0) == 0 || name == "backdrop-filter" ||
           name == "-webkit-backdrop-filter" || name == "filter" || name == "opacity" ||
           name == "border-radius" || name == "box-shadow";
}

// Pseudo-element tail of a selector, or "" for a normal rule. `:after` and
// `::after` both land on "after".
std::string pseudo_name_of(const std::string& text) {
    static const char* names[] = {"before", "after", "marker", "placeholder", "selection",
                                  "first-line", "first-letter", "backdrop"};
    std::string s = text;
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
    for (const char* nm : names) {
        const std::string one = std::string("::") + nm;
        if (s.size() > one.size() && s.compare(s.size() - one.size(), one.size(), one) == 0) return nm;
        const std::string two = std::string(":") + nm;
        if (s.size() > two.size() && s.compare(s.size() - two.size(), two.size(), two) == 0) return nm;
    }
    return std::string();
}

// px length for the pre-layout approximations below (parse_length lives in css.h;
// layout's css_px is not visible from the cascade unit).
float len_px_or(const std::string& v, float fallback) {
    if (v.empty() || v == "auto" || v == "none" || v == "normal") return fallback;
    const Length l = parse_length(v, 16.0f, 16.0f);
    if (!l.valid || l.is_auto || l.has_percent) return fallback;
    return l.px;
}

// Approximate inline size of `el`: viewport, then each ancestor's declared
// width (percentages against what its own parent gave it) minus its horizontal
// padding and border. Layout has not run yet, and a container query has to be
// answered *before* layout — this is the cheap stand-in, accurate for the
// `width:100%; max-width:…` columns container queries are written against.
float approx_inline_size(const Node* el, float viewport) {
    std::vector<const Node*> chain;
    for (const Node* p = el; p; p = p->parent) chain.push_back(p);
    std::reverse(chain.begin(), chain.end());
    float avail = viewport;
    for (const Node* p : chain) {
        if (p->type != NodeType::Element) continue;
        auto it = p->computed_style.find("width");
        float w = -1;
        if (it != p->computed_style.end() && !it->second.empty() && it->second != "auto") {
            const std::string& v = it->second;
            if (v.back() == '%') w = avail * static_cast<float>(std::atof(v.c_str())) / 100.0f;
            else w = len_px_or(v, -1);
        }
        const ComputedStyle s = style_of(p);
        const float pad = len_px_or(s.padding_left, 0) + len_px_or(s.padding_right, 0) +
                          2 * len_px_or(s.border_width, 0);
        avail = w > 0 ? std::max(0.0f, w - pad) : std::max(0.0f, avail - pad);
    }
    return avail;
}

// One size comparison: "(min-width: 30rem)", "(width >= 400px)", "(inline-size > 20em)".
bool container_term(const std::string& raw, float size) {
    std::string t = lower(trim(raw));
    if (!t.empty() && t.front() == '(' && t.back() == ')') t = trim(t.substr(1, t.size() - 2));
    std::string prop, op, val;
    const size_t colon = t.find(':');
    if (colon != std::string::npos) {
        prop = trim(t.substr(0, colon));
        val = trim(t.substr(colon + 1));
        op = prop.rfind("min-", 0) == 0 ? ">=" : (prop.rfind("max-", 0) == 0 ? "<=" : "=");
    } else {
        size_t at = t.find_first_of("<>=");
        if (at == std::string::npos) return true;  // unknown feature: do not block
        prop = trim(t.substr(0, at));
        op = t.substr(at, t[at + 1] == '=' ? 2 : 1);
        val = trim(t.substr(at + op.size()));
    }
    if (prop != "width" && prop != "inline-size" && prop != "min-width" && prop != "max-width")
        return true;   // aspect-ratio/block-size etc: treat as satisfied
    const float v = len_px_or(val, -1);
    if (v < 0) return true;
    if (op == ">=") return size >= v;
    if (op == "<=") return size <= v;
    if (op == ">") return size > v;
    if (op == "<") return size < v;
    return std::fabs(size - v) < 0.5f;
}

// True when the nearest container ancestor of `n` satisfies `cond`. A leading
// identifier in the prelude is a container-name filter; without a qualifying
// ancestor the query is false (CSS: an element that is not a container query
// container answers nothing).
bool container_matches(const Node* n, const std::string& cond, float viewport) {
    const std::string c = lower(trim(cond));
    if (c.empty()) return true;
    std::string name, body = c;
    if (!c.empty() && c.front() != '(') {
        const size_t sp = c.find(' ');
        if (sp != std::string::npos) {
            name = c.substr(0, sp);
            body = trim(c.substr(sp + 1));
        }
    }
    const Node* container = nullptr;
    for (const Node* p = n->parent; p; p = p->parent) {
        if (p->type != NodeType::Element) continue;
        auto it = p->computed_style.find("container-type");
        const bool is_container = it != p->computed_style.end() && it->second != "normal" &&
                                  !it->second.empty();
        if (!is_container) continue;
        if (!name.empty()) {
            auto nm = p->computed_style.find("container-name");
            if (nm == p->computed_style.end()) continue;
            const std::string& names = nm->second;
            if (names.find(name) == std::string::npos) continue;
        }
        container = p;
        break;
    }
    if (!container) return false;
    const float size = approx_inline_size(container, viewport);
    for (const std::string& term : split_top_commas(body)) {
        if (term.empty()) continue;
        if (!container_term(term, size)) return false;
    }
    return true;
}

struct Candidate {
    int spec = 0;
    size_t order = 0;
    bool important = false;
    const Declaration* decl = nullptr;
    const Rule* owner = nullptr;
    const char* sel = "";
};

// Interactive states a static render can be asked to fake: `NW_STATE=hover`
// (or `--state hover,focus`) makes :hover/:focus rules match, which is the only
// way to screenshot a hover style without an input pipeline.
namespace {
// Element under the synthetic pointer (`--hover`), or nullptr.
const Node* g_hover_node = nullptr;
}  // namespace

const Node* hover_node_for_cascade() { return g_hover_node; }

namespace {
// The inputs a cascade can depend on beyond recorded mutations: the document,
// the pointer state, NW_STATE and the viewport width. A cascade that just ran
// leaves all of them exactly as this snapshot says, so the next call with no
// recorded mutations is provably a no-op — Nordstjernen's `ns_css_compute`
// relies on the same rule (one style table, reused until something invalidates
// it). Recorded after *every* cascade path, not only the empty one: the initial
// load cascades straight through `apply_cascade`, and leaving the snapshot
// stale made the first post-layout reflow re-cascade the whole document for
// nothing (2.3 s on Wikipedia/Cairo).
struct CascadeSignature {
    const Node* doc = nullptr;
    const Node* hover = nullptr;
    std::string forced;
    float width = -1;
} g_last_cascade;

void remember_cascade(const Node* doc, float width) {
    const char* forced_env = std::getenv("NW_STATE");
    g_last_cascade.doc = doc;
    g_last_cascade.hover = hover_node_for_cascade();
    g_last_cascade.forced = forced_env ? forced_env : "";
    g_last_cascade.width = width;
}

bool cascade_is_noop(const Node* doc, float width) {
    const char* forced_env = std::getenv("NW_STATE");
    const std::string forced = forced_env ? forced_env : "";
    return doc == g_last_cascade.doc && hover_node_for_cascade() == g_last_cascade.hover &&
           forced == g_last_cascade.forced &&
           std::fabs(width - g_last_cascade.width) < 0.01f;
}
}  // namespace

bool state_forced(const std::string& name) {
    const char* env = std::getenv("NW_STATE");
    if (!env || !*env) return false;
    const std::string states(env);
    size_t at = 0;
    while (at <= states.size()) {
        const size_t comma = states.find(',', at);
        std::string tok = states.substr(at, comma == std::string::npos ? std::string::npos : comma - at);
        while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.front()))) tok.erase(tok.begin());
        while (!tok.empty() && std::isspace(static_cast<unsigned char>(tok.back()))) tok.pop_back();
        if (tok == name) return true;
        if (comma == std::string::npos) break;
        at = comma + 1;
    }
    return false;
}

const std::vector<std::string>& inherited_props() {
    static const std::vector<std::string> props = {
        "color",          "font-size",     "font-family",   "font-weight",   "font-style",
        "line-height",    "text-align",    "text-transform","text-decoration","letter-spacing",
        "word-spacing",   "white-space",   "visibility",    "list-style-type","list-style",
        "cursor",         "direction",     "-webkit-text-size-adjust"};
    return props;
}

bool is_inherited(const std::string& name) {
    for (const std::string& p : inherited_props())
        if (p == name) return true;
    return false;
}

struct Index {
    std::unordered_map<std::string, std::vector<uint32_t>> by_tag, by_id, by_class;
    std::vector<uint32_t> universal;
    std::vector<const Rule*> rules;
};

void index_rule(Index& index, size_t rule_no, const Rule& rule) {
    for (const ComplexSelector& cs : rule.selectors) {
        const Parts& parts = cached_complex(cs.text);
        if (parts.empty()) continue;
        const Compound& right = parts.back().c;
        if (!right.id.empty()) {
            index.by_id[right.id].push_back(static_cast<uint32_t>(rule_no));
        } else if (!right.classes.empty()) {
            for (const std::string& cls : right.classes) index.by_class[cls].push_back(static_cast<uint32_t>(rule_no));
        } else if (!right.tag.empty() && right.tag != "*") {
            index.by_tag[right.tag].push_back(static_cast<uint32_t>(rule_no));
        } else {
            index.universal.push_back(static_cast<uint32_t>(rule_no));
        }
    }
}

struct CascadeCtx {
    const Index* index = nullptr;
    float root_font = 16.0f;
    float viewport = 1280.0f;
    const std::vector<KeyframeBlock>* keyframes = nullptr;
    const std::vector<std::vector<Declaration>>* expanded = nullptr;
    const Rule* rule_base = nullptr;   // sheet.rules.data(), for slot arithmetic
    // Which ::before/::after pseudo classes generate a box (`content` is a real
    // value). It depends only on the stylesheet, so it is computed once per
    // cascade instead of once per element — doing it per element meant walking
    // every matched rule's selectors and declarations to rebuild the same map for
    // all ~1300 nodes.
    std::map<std::string, bool> pseudo_generates;
    bool has_custom_scope = false;
    // Optional element counter (NW_DEBUG_TIME reports subtree sizes).
    int* elements = nullptr;
};

using PropScope = std::unordered_map<std::string, std::string>;

bool lookup_prop(std::vector<const PropScope*>& stack, const std::string& name, std::string& out) {
    for (auto it = stack.rbegin(); it != stack.rend(); ++it) {
        auto found = (*it)->find(name);
        if (found != (*it)->end()) {
            out = found->second;
            return true;
        }
    }
    return false;
}

void collect_candidates(const Node* n, const Index& index, std::vector<const Rule*>& out) {
    out.clear();
    std::vector<uint32_t> ids;
    auto push = [&ids](const std::vector<uint32_t>& v) { ids.insert(ids.end(), v.begin(), v.end()); };
    const std::string tag = lower(n->tag);
    auto it = index.by_tag.find(tag);
    if (it != index.by_tag.end()) push(it->second);
    const std::string id = n->get_attr("id");
    if (!id.empty()) {
        auto f = index.by_id.find(id);
        if (f != index.by_id.end()) push(f->second);
    }
    const std::string classes = n->get_attr("class");
    if (!classes.empty()) {
        std::string cur;
        for (size_t i = 0; i <= classes.size(); ++i) {
            if (i == classes.size() || std::isspace(static_cast<unsigned char>(classes[i]))) {
                if (!cur.empty()) {
                    auto f = index.by_class.find(cur);
                    if (f != index.by_class.end()) push(f->second);
                    cur.clear();
                }
            } else {
                cur.push_back(classes[i]);
            }
        }
    }
    push(index.universal);
    std::sort(ids.begin(), ids.end());
    ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
    for (uint32_t i : ids) out.push_back(index.rules[i]);
}

std::string get_default(const ComputedStyle& s, const std::string& prop) {
    if (prop == "color") return s.color;
    if (prop == "font-size") return s.font_size;
    if (prop == "font-family") return s.font_family;
    if (prop == "font-weight") return s.font_weight;
    if (prop == "font-style") return s.font_style;
    if (prop == "line-height") return s.line_height;
    if (prop == "text-align") return s.text_align;
    if (prop == "text-transform") return s.text_transform;
    if (prop == "text-decoration") return s.text_decoration;
    if (prop == "letter-spacing") return s.letter_spacing;
    if (prop == "white-space") return s.white_space;
    if (prop == "visibility") return s.visibility;
    if (prop == "cursor") return s.cursor;
    return std::string();
}

// Length in px for the UA sheet's own values ("32px", "1.5em", "0.83rem").
float css_len_px_local(const std::string& v, float base) {
    char* end = nullptr;
    const double num = std::strtod(v.c_str(), &end);
    if (end == v.c_str()) return 0;
    std::string unit = v.substr(static_cast<size_t>(end - v.c_str()));
    while (!unit.empty() && (unit.front() == ' ' || unit.front() == '\t')) unit.erase(unit.begin());
    if (unit == "em") return static_cast<float>(num) * base;
    if (unit == "rem") return static_cast<float>(num) * 16.0f;
    if (unit == "%") return static_cast<float>(num) * base / 100.0f;
    return static_cast<float>(num);
}

// The handful of UA defaults that make unstyled HTML readable and give layout
// a sane starting point. Lowest priority: any author rule overrides them.
void apply_ua_defaults(Node* n, StyleMap& style, float parent_size,
                       float root_font) {
    static const char* block_tags[] = {
        "html", "body", "div", "p", "h1", "h2", "h3", "h4", "h5", "h6", "ul", "ol", "li", "dl",
        "dt", "dd", "section", "article", "aside", "header", "footer", "nav", "main", "figure",
        "figcaption", "blockquote", "pre", "form", "fieldset", "hr", "table", "thead", "tbody",
        "tfoot", "tr", "td", "th", "caption", "details", "summary", "address", "center", "iframe",
        "canvas", "video", "hgroup", "dialog", "legend", "noscript", "search", "menu", "dir"};
    static const char* inline_block_tags[] = {"button", "input", "select", "textarea", "img", "svg",
                                              "progress", "meter", "output", "marquee"};
    const std::string tag = lower(n->tag);
    // Document metadata never generates a box.
    static const char* none_tags[] = {"head", "script", "style", "title", "meta", "link", "base",
                                      "template", "noscript", "param", "source", "track",
                                      "option", "optgroup", "datalist"};
    for (const char* t : none_tags) {
        if (tag == t) {
            style["display"] = "none";
            return;
        }
    }
    if (n->attrs.end() != std::find_if(n->attrs.begin(), n->attrs.end(), [](const auto& kv) {
            return kv.first == "hidden";
        })) {
        style["display"] = "none";
        return;
    }
    if (tag == "dialog" &&
        n->attrs.end() == std::find_if(n->attrs.begin(), n->attrs.end(), [](const auto& kv) {
            return kv.first == "open";
        })) {
        // A closed <dialog> is display:none in the UA sheet; treating it as a
        // block floated the search dialog into the masthead on bootstrap.com.
        style["display"] = "none";
        return;
    }
    bool block = false;
    for (const char* t : block_tags)
        if (tag == t) block = true;
    // ---- <dialog> ---------------------------------------------------------
    // Chromium's UA sheet gives dialogs a Canvas (white) background, a border and
    // 1em of padding; a *modal* dialog is pulled out of flow and centred in the
    // viewport with `inset:0; margin:auto`. Without the background bootstrap 6's
    // search dialog painted as a transparent hole over its own backdrop (the
    // site never declares a background — it relies on this rule), and without
    // the fixed positioning `dialog.showModal()` grew the document by the
    // dialog's own height instead of floating over it.
    if (tag == "dialog") {
        const bool modal = n->get_attr("data-nw-modal") == "1";
        style["background"] = "#ffffff";
        style["color"] = "#000000";
        style["border-style"] = "solid";
        for (const char* side : {"top", "right", "bottom", "left"}) {
            style[std::string("border-") + side + "-width"] = "1px";
            style[std::string("border-") + side + "-color"] = "#767676";
        }
        style["padding-top"] = style["padding-bottom"] = "1em";
        style["padding-left"] = style["padding-right"] = "1em";
        style["margin-top"] = style["margin-bottom"] = "auto";
        style["margin-left"] = style["margin-right"] = "auto";
        style["left"] = style["right"] = "0";
        style["top"] = style["bottom"] = "0";
        if (modal) style["position"] = "fixed";
    }
    // Form controls are styled before the inline-block dispatch below, which
    // returns early and would skip every control rule.
    // ---- form controls ---------------------------------------------------
    // The UA sheet gives controls a grey keyline, a small padding box and the
    // system UI font. Without it a <button>/<input> renders as bare text.
    if (tag == "input" || tag == "select" || tag == "textarea" || tag == "button") {
        style["font-size"] = "13.3333px";
        style["font-family"] = "sans-serif";
        style["color"] = "#000000";
        // Per-side widths: the UA map bypasses shorthand expansion, and the
        // painter reads the four sides, not `border-width`.
        for (const char* side : {"top", "right", "bottom", "left"}) {
            style[std::string("border-") + side + "-width"] = "1px";
            style[std::string("border-") + side + "-color"] = "#767676";
        }
        style["border-style"] = "solid";
        style["padding-top"] = "1px";
        style["padding-bottom"] = "1px";
        style["padding-left"] = "2px";
        style["padding-right"] = "2px";
        style["background"] = "#ffffff";
        if (tag == "button" || tag == "select") {
            style["padding-left"] = "6px";
            style["padding-right"] = "6px";
            style["background"] = "#efefef";
            style["text-align"] = "center";
        }
        if (tag == "textarea") {
            style["width"] = "20em";
            style["height"] = "4em";
            style["white-space"] = "pre-wrap";
        }
        // Typed inputs are painted as widgets, not as a text field.
        const std::string type = lower(n->get_attr("type"));
        if (tag == "input") {
            if (type == "hidden") {
                // Chromium's UA sheet: `input[type=hidden] { display:none }`.
                // Rendering them as boxes left six 12x4 keyline rectangles stacked
                // under google.com's search field.
                style["display"] = "none";
                style["border-width"] = "0";
                style["padding-top"] = style["padding-bottom"] = "0";
                style["padding-left"] = style["padding-right"] = "0";
                style["background"] = "transparent";
                return;
            }
            if (type == "checkbox" || type == "radio") {
                style["width"] = "13px";
                style["height"] = "13px";
                style["padding-left"] = style["padding-right"] = "0";
                style["padding-top"] = style["padding-bottom"] = "0";
                style["margin-top"] = "3px";
                style["margin-bottom"] = "3px";
                style["margin-left"] = "3px";
                style["margin-right"] = "3px";
                style["background"] = "#ffffff";
            } else if (type == "range") {
                style["width"] = "129px";
                style["height"] = "16px";
                style["padding-left"] = style["padding-right"] = "0";
                for (const char* side : {"top", "right", "bottom", "left"})
                    style[std::string("border-") + side + "-width"] = "0";
                style["background"] = "transparent";
            } else if (type == "color") {
                style["width"] = "44px";
                style["height"] = "23px";
                style["padding-left"] = "1px";
                style["padding-right"] = "1px";
            } else if (type == "submit" || type == "reset" || type == "button") {
                style["padding-left"] = "6px";
                style["padding-right"] = "6px";
                style["background"] = "#efefef";
                style["text-align"] = "center";
            }
        }
    }
    if (tag == "progress" || tag == "meter") {
        style["width"] = "160px";
        style["height"] = "16px";
        for (const char* side : {"top", "right", "bottom", "left"}) {
            style[std::string("border-") + side + "-width"] = "1px";
            style[std::string("border-") + side + "-color"] = "#767676";
        }
        style["background"] = "#f0f0f0";
        style["padding-top"] = style["padding-bottom"] = "0";
        style["padding-left"] = style["padding-right"] = "0";
    }

    for (const char* t : inline_block_tags)
        if (tag == t) {
            style["display"] = "inline-block";
            block = false;
            return;
        }
    if (block) style["display"] = "block";
    else if (tag == "span" || tag == "a" || tag == "b" || tag == "i" || tag == "em" ||
             tag == "strong" || tag == "code" || tag == "small" || tag == "sub" || tag == "sup" ||
             tag == "label" || tag == "u" || tag == "s" || tag == "mark" || tag == "abbr" ||
             tag == "cite" || tag == "q" || tag == "var" || tag == "kbd" || tag == "samp" ||
             tag == "time" || tag == "bdi" || tag == "bdo" || tag == "ruby" || tag == "rt" ||
             tag == "rp" || tag == "big" || tag == "tt" || tag == "font" || tag == "picture" ||
             tag == "wbr" || tag == "br" || tag == "img")
        style["display"] = "inline";
    // Table layout: without these the UA sheet made every <tr>/<td> a block, so
    // a Wikipedia infobox stacked one cell per line and grew thousands of pixels
    // tall. layout_table() places rows horizontally.
    if (tag == "table") style["display"] = "table";
    else if (tag == "tr") style["display"] = "table-row";
    else if (tag == "td" || tag == "th") style["display"] = "table-cell";
    else if (tag == "thead" || tag == "tbody" || tag == "tfoot") style["display"] = "table-row-group";
    else if (tag == "caption") style["display"] = "table-caption";
    if (tag == "html") style["font-size"] = "16px";
    // Heading sizes are relative to the parent, like the UA sheet's 2em/1.5em.
    auto heading = [&](float factor) {
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%gpx", static_cast<double>(parent_size * factor));
        style["font-size"] = buf;
        style["font-weight"] = "bold";
    };
    if (tag == "h1") heading(2.0f);
    else if (tag == "h2") heading(1.5f);
    else if (tag == "h3") heading(1.17f);
    else if (tag == "h4") heading(1.0f);
    else if (tag == "h5") heading(0.83f);
    else if (tag == "h6") heading(0.67f);
    // UA margins. Chrome's html.css uses em against the element's own font
    // size, so these have to be computed after the heading sizes above.
    auto own_em_px = [&](const char* prop) {
        float size = parent_size;
        auto it = style.find("font-size");
        if (it != style.end()) size = css_len_px_local(it->second, size);
        return size;
    };
    auto set_margin = [&](const char* which, float em) {
        const float size = own_em_px(which);
        char buf[32];
        std::snprintf(buf, sizeof(buf), "%gpx", static_cast<double>(em * size));
        style[std::string("margin-") + which] = buf;
    };
    if (tag == "body") {
        style["margin-top"] = style["margin-right"] = style["margin-bottom"] = style["margin-left"] = "8px";
    }
    if (tag == "h1") { set_margin("top", 0.67f); set_margin("bottom", 0.67f); style["margin-left"] = style["margin-right"] = "0"; }
    else if (tag == "h2") { set_margin("top", 0.83f); set_margin("bottom", 0.83f); style["margin-left"] = style["margin-right"] = "0"; }
    else if (tag == "h3") { set_margin("top", 1.0f); set_margin("bottom", 1.0f); style["margin-left"] = style["margin-right"] = "0"; }
    else if (tag == "h4") { set_margin("top", 1.33f); set_margin("bottom", 1.33f); style["margin-left"] = style["margin-right"] = "0"; }
    else if (tag == "h5") { set_margin("top", 1.67f); set_margin("bottom", 1.67f); style["margin-left"] = style["margin-right"] = "0"; }
    else if (tag == "h6") { set_margin("top", 2.33f); set_margin("bottom", 2.33f); style["margin-left"] = style["margin-right"] = "0"; }
    else if (tag == "p" || tag == "dl" || tag == "pre" || tag == "figure" || tag == "details" ||
             tag == "ul" || tag == "ol" || tag == "menu" || tag == "dir") {
        set_margin("top", 1.0f);
        set_margin("bottom", 1.0f);
        if (tag == "ul" || tag == "ol" || tag == "menu" || tag == "dir") {
            const float size = own_em_px("left");
            char buf[32];
            std::snprintf(buf, sizeof(buf), "%gpx", static_cast<double>(size * 2.5));
            style["padding-left"] = buf;  // 40px at 16px, like the UA sheet
        }
        if (tag == "figure") { style["margin-left"] = style["margin-right"] = "40px"; }
    } else if (tag == "blockquote") {
        set_margin("top", 1.0f);
        set_margin("bottom", 1.0f);
        style["margin-left"] = style["margin-right"] = "40px";
    } else if (tag == "hr") {
        set_margin("top", 0.5f);
        set_margin("bottom", 0.5f);
        style["margin-left"] = style["margin-right"] = "auto";
    } else if (tag == "dd") {
        style["margin-left"] = "40px";
    }
    if (tag == "b" || tag == "strong" || tag == "th") style["font-weight"] = "bold";
    if (tag == "i" || tag == "em" || tag == "cite" || tag == "dfn" || tag == "var" || tag == "address")
        style["font-style"] = "italic";
    if (tag == "a") style["color"] = "#0000ee";
    if (tag == "pre" || tag == "code" || tag == "kbd" || tag == "samp") style["font-family"] = "monospace";
    (void)root_font;
}

void walk(Node* n, const ComputedStyle& parent_style, std::vector<const PropScope*>& props,
          CascadeCtx& ctx, std::uint64_t anc_bloom);

// ---- animations (frozen) ---------------------------------------------------
// A static render has no clock. Animations are therefore sampled at
// NW_ANIM_TIME seconds (default 0 = the first frame), which is what a
// screenshot at t=0 should show; a transition's *end* state is already the
// declared value, so transitions need no sampling at all.

float anim_time() {
    static const float t = [] {
        const char* s = std::getenv("NW_ANIM_TIME");
        return s ? static_cast<float>(std::atof(s)) : 0.0f;
    }();
    return t;
}

// Step offset of a keyframe selector: "from"/"to"/"50%" (first of a list).
float keyframe_offset(const std::string& sel) {
    for (const std::string& piece : split_top_commas(sel)) {
        std::string s = lower(trim(piece));
        if (s == "from") return 0.0f;
        if (s == "to") return 1.0f;
        if (!s.empty() && s.back() == '%') {
            const float v = static_cast<float>(std::atof(s.c_str())) / 100.0f;
            return std::min(1.0f, std::max(0.0f, v));
        }
    }
    return 0.0f;
}

// Name out of the `animation` shorthand: the first token that is not a time,
// number, timing function, iteration keyword or fill/direction keyword.
std::string animation_name_of(const std::string& shorthand, const std::string& longhand) {
    if (!longhand.empty() && longhand != "none") {
        const std::string first = trim(longhand.substr(0, longhand.find(',')));
        return first;
    }
    static const char* keywords[] = {"linear", "ease", "ease-in", "ease-out", "ease-in-out",
                                     "step-start", "step-end", "infinite", "normal", "reverse",
                                     "alternate", "alternate-reverse", "none", "forwards",
                                     "backwards", "both", "running", "paused", "initial"};
    std::string cur;
    std::vector<std::string> toks;
    int depth = 0;
    for (char c : shorthand) {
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
    for (const std::string& t : toks) {
        const std::string lt = lower(t);
        if (!lt.empty() && lt.back() == 's' && std::isdigit(static_cast<unsigned char>(lt[0])))
            continue;  // 0.3s / 300ms
        if (lt.find("cubic-bezier(") == 0 || lt.find("steps(") == 0) continue;
        bool keyword = false;
        for (const char* k : keywords) if (lt == k) keyword = true;
        if (!keyword && !lt.empty() && std::isdigit(static_cast<unsigned char>(lt[0]))) continue;
        if (!keyword) return t;
    }
    return std::string();
}

void cascade_element(Node* n, const ComputedStyle& parent_style, std::vector<const PropScope*>& props,
                     CascadeCtx& ctx, std::uint64_t anc_bloom) {
    if (ctx.elements) ++*ctx.elements;
    const StageClock::time_point t_entry = StageClock::now();
    if (g_stats.on) ++g_stats.elements;
    std::vector<const Rule*> rules;
    collect_candidates(n, *ctx.index, rules);
    const StageClock::time_point t_collect = StageClock::now();
    if (g_stats.on) g_stats.candidates += static_cast<long long>(rules.size());

    // Which ::before/::after layers generate a box (`content` is a real value):
    // precomputed per stylesheet in CascadeCtx, not per element.
    const std::map<std::string, bool>& generates = ctx.pseudo_generates;

    // Reused across elements: a page cascade builds ~19.5M Candidates, and
    // growing/allocating three vectors per element was pure churn.
    static thread_local std::vector<Candidate> matched;
    static thread_local std::vector<Candidate> pseudo_matched;
    static thread_local std::vector<std::string> pseudo_names;
    matched.clear();
    pseudo_matched.clear();
    pseudo_names.clear();
    if (matched.capacity() < rules.size()) matched.reserve(rules.size());
    for (const Rule* rule : rules) {
        int best = -1;
        std::string pseudo;
        for (const ComplexSelector& cs : rule->selectors) {
            const CompiledSelector& compiled = compiled_selector(cs);
            const Parts& parts = *compiled.parts;
            if (parts.empty()) continue;
            const std::uint64_t req = compiled.ancestor_required;
            if (req && (req & anc_bloom) != req) {
                if (g_stats.on) ++g_stats.bloom_pruned;
                continue;
            }
            if (!match_parts(n, parts, parts.size() - 1)) continue;
            const int spec = parts.empty() ? cs.specificity : std::max(cs.specificity, spec_of_parts(parts));
            // A selector whose subject is a pseudo-element we do not build must
            // not style the element: `::-webkit-search-cancel-button{display:none}`
            // hid every Codex search input.
            std::string pname;
            if (!pseudo_element_of(cs.text).empty()) {
                pname = pseudo_name_of(cs.text);
                if (pname.empty()) continue;
            }
            if (spec > best) {
                best = spec;
                pseudo = pname;
            }
        }
        if (best < 0) continue;
        if (!rule->container.empty() && !container_matches(n, rule->container, ctx.viewport))
            continue;
        const size_t rule_slot =
            ctx.rule_base ? static_cast<size_t>(rule - ctx.rule_base) : static_cast<size_t>(-1);
        const std::vector<Declaration>& rule_decls =
            (ctx.expanded && ctx.rule_base && rule_slot < ctx.expanded->size())
                ? (*ctx.expanded)[rule_slot]
                : rule->decls;
        if (g_stats.on) g_stats.matched_decls += static_cast<long long>(rule_decls.size());
        const char* seltext = rule->selectors.empty() ? "" : rule->selectors.front().text.c_str();
        const bool generating = !pseudo.empty() && generates.count(pseudo) > 0 && generates.at(pseudo);
        for (const Declaration& d : rule_decls) {
            Candidate cand{best, rule->order, d.important, &d, rule, seltext};
            if (pseudo.empty()) {
                matched.push_back(cand);
                if (g_stats.on) ++g_stats.cand_el;
                continue;
            }
            pseudo_matched.push_back(cand);
            if (g_stats.on) ++g_stats.cand_pseudo;
            pseudo_names.push_back(pseudo);
            // A generated box paints its own background; without one the paint
            // properties still ride on the element. `::backdrop` is the exception:
            // its background belongs to the backdrop layer only, and letting it
            // through made the dialog itself transparent (Bootstrap 6's
            // `::backdrop{background-color:#0000}` blanked the whole modal).
            if (!generating && pseudo != "backdrop" && pseudo_paint_prop(d.name))
                matched.push_back(cand);
        }
    }
    const StageClock::time_point t_match = StageClock::now();
    // Cascade order: !important, then layer (unlayered last = highest), then
    // specificity, then document order. Layers compare *before* specificity:
    // that inversion is the whole point of @layer.
    auto layer_rank = [](const Candidate& c) {
        return c.owner ? (c.owner->layer < 0 ? 1 << 30 : c.owner->layer) : 1 << 30;
    };
    std::stable_sort(matched.begin(), matched.end(), [&](const Candidate& a, const Candidate& b) {
        if (a.important != b.important) return !a.important;
        const int la = layer_rank(a), lb = layer_rank(b);
        if (la != lb) return la < lb;
        if (a.spec != b.spec) return a.spec < b.spec;
        return a.order < b.order;
    });
    std::stable_sort(pseudo_matched.begin(), pseudo_matched.end(), [&](const Candidate& a, const Candidate& b) {
        if (a.important != b.important) return !a.important;
        const int la = layer_rank(a), lb = layer_rank(b);
        if (la != lb) return la < lb;
        if (a.spec != b.spec) return a.spec < b.spec;
        return a.order < b.order;
    });

    const StageClock::time_point t_sort = StageClock::now();
    // Pass 1: custom properties (they are visible to every declaration on the
    // element and to its descendants).
    // Fill the element's own scope in place. Building a second map and then
    // copying it into `custom_props` doubled the map work for every element
    // (~457 entries x 391 elements on getbootstrap).
    PropScope& local = n->custom_props;
    local.clear();
    bool pushed = false;
    // `matched` is sorted ascending by cascade priority, so walking it backwards
    // visits the winner first. `emplace` then keeps that winner and drops the
    // overridden duplicates instead of allocating a node and overwriting it
    // (~31% of the 260k custom declarations on getbootstrap are overridden).
    for (auto it = matched.rbegin(); it != matched.rend(); ++it) {
        const Candidate& c = *it;
        const std::string& name = c.decl->name;
        if (name.rfind("--", 0) != 0) continue;
        if (!pushed) {
            props.push_back(&local);
            pushed = true;
        }
        // Store the *raw* value first: custom properties resolve lazily, so
        // `--a: var(--b)` written above `--b` in the same rule is valid. Resolving
        // eagerly in declaration order left --a empty, which silently dropped
        // every colour and background that reached Bootstrap through a var
        // chain (buttons rendered with no background at all).
        local.emplace(name, c.decl->value);
    }
    if (pushed && g_stats.on) g_stats.scope_props += static_cast<long long>(local.size());
    if (pushed) {
        VarLookup lookup = [&](const std::string& key, std::string& out) { return lookup_prop(props, key, out); };
        // Two fast paths, both byte-identical: a value with no `var()` does not
        // need resolving (the old loop copied every one of them through
        // resolve_vars), and framework sheets repeat the same var() expression
        // across dozens of properties on one element, so memoise by raw value
        // within the element. 188k resolution calls per document, ~457 custom
        // entries per element on getbootstrap.
        for (auto& kv : local) {
            if (kv.second.find("var(") == std::string::npos) continue;
            if (g_stats.on) ++g_stats.vars;
            kv.second = resolve_vars(kv.second, lookup);
        }
    }

    const StageClock::time_point t_custom = StageClock::now();
    if (const char* dbg = std::getenv("NW_DEBUG_CSS")) {
        if (!n->tag.empty() && n->tag == dbg) {
            for (const Candidate& c : matched)
                std::fprintf(stderr, "[css] '%s' { %s: %s } spec=%d order=%zu media=%.30s\n", c.sel,
                             c.decl->name.c_str(), c.decl->value.c_str(), c.spec, c.order,
                             c.owner ? c.owner->media.c_str() : "");
        }
    }
    StyleMap& style = n->computed_style;
    // Computed style is recomputed from scratch on every cascade run. Keeping
    // stale entries made a second apply_cascade() skip inheritance (the old
    // value was still present, so `style.count(prop)` short-circuited).
    style.clear();
    apply_ua_defaults(n, style, parse_length(parent_style.font_size, 16, ctx.root_font).px, ctx.root_font);

    VarLookup lookup = [&](const std::string& key, std::string& out) { return lookup_prop(props, key, out); };

    // Pass 2: declarations in cascade order. The expansion buffer is reused
    // across declarations — allocating a vector per declaration cost more than
    // the expansion itself on a framework-sized sheet.
    std::vector<std::pair<std::string, std::string>> expanded;
    for (const Candidate& c : matched) {
        if (g_stats.on) ++g_stats.iterated;
        const std::string& name = c.decl->name;
        if (name.rfind("--", 0) == 0) {
            if (g_stats.on) ++g_stats.custom_decls;
            continue;
        }
        if (g_stats.on) ++g_stats.vars;
        std::string value = resolve_vars(c.decl->value, lookup);
        if (value.empty()) {
            if (g_stats.on) {
                if (g_stats.empty_values < 8)
                    std::fprintf(stderr, "cascade-empty: %s { %s: %s }\n", c.sel,
                                 name.c_str(), c.decl->value.c_str());
                ++g_stats.empty_values;
            }
            // An unresolvable var() makes the declaration invalid at computed-
            // value time, and CSS says that behaves like `unset` — it does NOT
            // fall through to a lower-priority rule. Skipping it here left the
            // user-agent value in place, so Bootstrap 6's
            // `.bd-footer a { color: var(--bs-body-color) }` (the variable no
            // longer exists in v6) painted every footer link UA blue instead of
            // inheriting the footer's own colour, the way Chromium does.
            if (is_inherited(name)) {
                const std::string inherited = get_default(parent_style, name);
                if (!inherited.empty()) style[name] = inherited;
                else style.erase(name);
            } else {
                style.erase(name);
            }
            continue;
        }
        const std::string lv = lower(value);
        expanded.clear();
        // Already-expanded declarations come from the setup arena and carry a
        // longhand name. Anything still named like a shorthand was kept raw
        // because its value had var() — it must be split *after* substitution
        // (`padding-inline: calc(var(--gutter) * .5)`), so test the name, not
        // the resolved value.
        if (maybe_expands(name)) {
            const StageClock::time_point te0 = StageClock::now();
            expand_declaration(name, value, expanded);
            if (g_stats.on) g_stats.expand_ms += ms_between(te0, StageClock::now());
        } else {
            expanded.emplace_back(name, value);
        }
        if (g_stats.on) g_stats.expanded_n += static_cast<long long>(expanded.size());
        for (auto& kv : expanded) {
            if (g_stats.on) ++g_stats.applied;
            std::string prop = kv.first;
            std::string val = kv.second;
            const std::string lval = lower(val);
            if (lval == "inherit" || lval == "unset") {
                std::string inherited = get_default(parent_style, prop);
                if (!inherited.empty()) style[prop] = inherited;
                else style.erase(prop);
                continue;
            }
            if (lval == "initial" || lval == "revert" || lval == "revert-layer") {
                style.erase(prop);
                continue;
            }
            if (prop == "font-size") {
                const float parent_px = parse_length(parent_style.font_size, 16, ctx.root_font).px;
                val = resolve_font_size(val, parent_px > 0 ? parent_px : 16.0f, ctx.root_font);
                if (val.empty()) {
                    style[prop] = parent_style.font_size;
                    continue;
                }
            } else if (prop == "line-height") {
                const std::string fs = style.count("font-size") ? style["font-size"] : parent_style.font_size;
                val = resolve_line_height(val, fs);
            } else if (prop == "color" && lval == "currentcolor") {
                val = style.count("color") ? style["color"] : parent_style.color;
            }
            style[prop] = val;
        }
    }

    const StageClock::time_point t_apply = StageClock::now();
    // Inheritance for properties the element did not set itself.
    for (const std::string& prop : inherited_props()) {
        if (style.count(prop)) continue;
        const std::string inherited = get_default(parent_style, prop);
        if (!inherited.empty()) style[prop] = inherited;
    }
    if (!style.count("font-size")) style["font-size"] = parent_style.font_size;

    // Inline style attribute, then script overrides: highest priority.
    std::string inline_css = n->get_attr("style");
    if (!inline_css.empty()) {
        std::vector<std::pair<std::string, std::string>> decls;
        std::string cur;
        int depth = 0;
        for (size_t i = 0; i <= inline_css.size(); ++i) {
            const char c = i < inline_css.size() ? inline_css[i] : ';';
            if (c == '(') ++depth;
            if (c == ')') --depth;
            if (c == ';' && depth == 0) {
                const size_t colon = cur.find(':');
                if (colon != std::string::npos) {
                    std::string prop = lower(trim(cur.substr(0, colon)));
                    std::string val = trim(cur.substr(colon + 1));
                    if (!prop.empty() && !val.empty()) {
                        std::vector<std::pair<std::string, std::string>> expanded;
                        if (g_stats.on) ++g_stats.vars;
                        expand_declaration(prop, resolve_vars(val, lookup), expanded);
                        for (auto& kv : expanded) decls.push_back(kv);
                    }
                }
                cur.clear();
                continue;
            }
            cur.push_back(c);
        }
        for (auto& kv : decls) style[kv.first] = kv.second;
    }
    for (auto& kv : n->style_override) {
        std::vector<std::pair<std::string, std::string>> expanded;
        expand_declaration(kv.first, kv.second, expanded);
        for (auto& e : expanded) style[e.first] = e.second;
    }

    // ::before/::after: keep the cascaded values for the generated box. Custom
    // properties resolve against this element (that is where they are defined).
    n->pseudo_styles.clear();
    for (size_t i = 0; i < pseudo_matched.size(); ++i) {
        const Candidate& c = pseudo_matched[i];
        StyleMap& bucket = n->pseudo_styles[pseudo_names[i]];
        if (g_stats.on) ++g_stats.vars;
        const std::string value = resolve_vars(c.decl->value, lookup);
        if (value.empty()) continue;
        std::vector<std::pair<std::string, std::string>> expanded;
        expand_declaration(c.decl->name, value, expanded);
        for (auto& kv : expanded) bucket[kv.first] = kv.second;
    }

    // Frozen animation: sample `@keyframes` at NW_ANIM_TIME and layer the step's
    // declarations on top of the specified style. Layout and paint then see a
    // plain static style, which is exactly what a still frame is.
    if (ctx.keyframes) {
        auto ait = style.find("animation");
        auto nit = style.find("animation-name");
        const std::string anim =
            animation_name_of(ait == style.end() ? std::string() : ait->second,
                              nit == style.end() ? std::string() : nit->second);
        if (!anim.empty() && anim != "none") {
            for (const KeyframeBlock& kb : *ctx.keyframes) {
                if (kb.name != anim) continue;
                const float t = anim_time();
                const KeyframeStep* chosen = nullptr;
                float best = -1.0f;
                for (const KeyframeStep& st : kb.steps) {
                    const float off = keyframe_offset(st.selector);
                    if (off <= t + 1e-4f && off >= best) {
                        best = off;
                        chosen = &st;
                    }
                }
                if (!chosen) chosen = &kb.steps.front();
                for (const Declaration& d : chosen->decls) {
                    if (d.name == "animation" || d.name == "transition") continue;
                    if (g_stats.on) ++g_stats.vars;
                    const std::string value = resolve_vars(d.value, lookup);
                    if (value.empty()) continue;
                    std::vector<std::pair<std::string, std::string>> expanded;
                    expand_declaration(d.name, value, expanded);
                    for (auto& kv : expanded) style[kv.first] = kv.second;
                }
                break;
            }
        }
    }

    const StageClock::time_point t_pseudo = StageClock::now();
    if (g_stats.on) {
        g_stats.collect_ms += ms_between(t_entry, t_collect);
        g_stats.match_ms += ms_between(t_collect, t_match);
        g_stats.sort_ms += ms_between(t_match, t_sort);
        g_stats.custom_ms += ms_between(t_sort, t_custom);
        g_stats.apply_ms += ms_between(t_custom, t_apply);
        g_stats.pseudo_ms += ms_between(t_apply, t_pseudo);
    }

    const ComputedStyle self = style_of(n);
    const std::uint64_t child_bloom = anc_bloom | bloom_node(n);
    for (auto& child : n->children) walk(child.get(), self, props, ctx, child_bloom);
    if (pushed) props.pop_back();
}

void walk(Node* n, const ComputedStyle& parent_style, std::vector<const PropScope*>& props,
          CascadeCtx& ctx, std::uint64_t anc_bloom) {
    if (n->type != NodeType::Element) {
        for (auto& child : n->children) walk(child.get(), parent_style, props, ctx, anc_bloom);
        return;
    }
    cascade_element(n, parent_style, props, ctx, anc_bloom);
}

float root_font_size(const Node* doc) {
    const Node* html = nullptr;
    std::vector<const Node*> stack{doc};
    while (!stack.empty()) {
        const Node* n = stack.back();
        stack.pop_back();
        if (n->type == NodeType::Element && lower(n->tag) == "html") {
            html = n;
            break;
        }
        for (const auto& c : n->children) stack.push_back(c.get());
    }
    if (!html) return 16.0f;
    auto it = html->computed_style.find("font-size");
    if (it == html->computed_style.end()) return 16.0f;
    const Length l = parse_length(it->second, 16, 16);
    if (!l.valid || l.px <= 0) return 16.0f;
    return l.px;
}

// ---------------------------------------------------------------------------
// Cascade setup and subtree re-cascading
// ---------------------------------------------------------------------------
// Everything the per-element pass needs that depends only on the stylesheet and
// the viewport: the rule index, the media/supports filter, and which pseudo
// layers generate boxes. A subtree re-cascade shares one setup across all dirty
// roots, and a document cascade builds exactly one.
struct CascadeSetup {
    Index index;
    std::map<std::string, bool> pseudo_generates;
    const std::vector<KeyframeBlock>* keyframes = nullptr;
    // Shorthands expanded once per rule, indexed by Rule::order. Declarations
    // whose value contains var() stay raw: the shorthand has to be split AFTER
    // substitution, because a variable may expand to several tokens
    // (`margin: var(--m)` with `--m: 1px 2px`). Everything else is compiled
    // here instead of on every element.
    std::vector<std::vector<Declaration>> expanded;
    const Rule* rule_base = nullptr;   // sheet.rules.data()
};

// Building the setup costs 12-13 ms on a framework-sized sheet (4.7k rules),
// and an interactive page builds one per cascade — every click, every
// mutation-driven reflow. It is a pure function of (rules, generation,
// viewport), so keep the last one. `generation` is what makes an in-place sheet
// reassignment (`*sheet_ptr = StyleSheet::parse(...)`) a miss even though the
// StyleSheet address is unchanged; without it the index would hand out pointers
// into a freed rules vector.
//
// The returned reference lives until the next build_setup() call. Cascade code
// only reads it, and no cascade path re-enters build_setup mid-walk, so a single
// slot is enough.
const CascadeSetup& build_setup(const StyleSheet& sheet, float viewport_width) {
    struct Cache {
        const StyleSheet* sheet = nullptr;
        unsigned long long generation = 0;
        float viewport = -1.0f;
        CascadeSetup setup;
    };
    static Cache cache;
    if (cache.sheet == &sheet && cache.generation == sheet.generation &&
        std::fabs(cache.viewport - viewport_width) < 0.01f)
        return cache.setup;

    CascadeSetup& setup = cache.setup;
    clear_compiled_selectors();   // selector addresses belong to the old sheet
    const StageClock::time_point t_setup0 = StageClock::now();
    // Drop the previous index first: its const Rule* point into a sheet the
    // caller may already have reassigned or destroyed.
    setup = CascadeSetup{};
    MediaEnv env;
    env.width = viewport_width;
    env.height = viewport_width * 9.0f / 16.0f;

    setup.index.rules.reserve(sheet.rules.size());
    for (const Rule& rule : sheet.rules) {
        if (!rule.media.empty() && !media_matches(rule.media, env)) continue;
        if (!rule.supports.empty() && !supports_matches(rule.supports)) continue;
        setup.index.rules.push_back(&rule);
    }
    for (size_t i = 0; i < setup.index.rules.size(); ++i) index_rule(setup.index, i, *setup.index.rules[i]);

    // One pass over the sheet: which pseudo layers generate boxes.
    for (const Rule& rule : sheet.rules) {
        for (const ComplexSelector& cs : rule.selectors) {
            const std::string pname = pseudo_name_of(cs.text);
            if (pname.empty()) continue;
            for (const Declaration& d : rule.decls) {
                if (d.name != "content") continue;
                const std::string v = lower(trim(d.value));
                if (!v.empty() && v != "none" && v != "normal") setup.pseudo_generates[pname] = true;
            }
        }
    }
    setup.keyframes = &sheet.keyframes;

    // Slot = position in sheet.rules. Rule::order is the parser's counter and
    // is not a stable slot (it can advance without a Rule being pushed), which
    // made two rules share an arena entry and silently drop declarations.
    setup.rule_base = sheet.rules.data();
    setup.expanded.resize(sheet.rules.size());
    for (const Rule* rule : setup.index.rules) {
        const size_t slot = static_cast<size_t>(rule - sheet.rules.data());
        if (slot >= setup.expanded.size()) continue;
        std::vector<Declaration>& dst = setup.expanded[slot];
        dst.reserve(rule->decls.size());
        // Expansion is not always one step: `border` yields `border-width`,
        // which is itself a shorthand for the four side widths. Expanding once
        // and then skipping shorthands at apply time left `border-width:1px` in
        // the style instead of the side widths (`border-top-width` etc.).
        // Each recursion level needs its own buffer: clearing a shared one while
        // iterating it corrupted names ("border-bottom-widt").
        std::function<void(const Declaration&, int)> emit = [&](const Declaration& d, int depth) {
            if (depth < 4 && maybe_expands(d.name) && d.value.find("var(") == std::string::npos) {
                std::vector<std::pair<std::string, std::string>> out;
                expand_declaration(d.name, d.value, out);
                for (const auto& kv : out)
                    emit(Declaration{kv.first, kv.second, d.important}, depth + 1);
                return;
            }
            dst.push_back(d);
        };
        for (const Declaration& d : rule->decls) emit(d, 0);
    }

    cache.sheet = &sheet;
    cache.generation = sheet.generation;
    cache.viewport = viewport_width;
    g_stats.setup_ms += ms_between(t_setup0, StageClock::now());
    return cache.setup;
}

// The custom-property stack a document-wide pass would have carried into `root`:
// every ancestor element's own scope, outermost first. Elements that declare no
// properties are skipped — an empty frame can never answer a lookup.
//
// This is what makes a subtree cascade safe on Bootstrap: `--bs-body-color` and
// friends are declared on :root/html and inherited, so re-cascading a deep node
// without the stack resolves every var() to nothing and strips its colours.
std::vector<const PropScope*> ancestor_scope(const Node* root) {
    std::vector<const PropScope*> stack;
    std::vector<const Node*> chain;
    for (const Node* a = root->parent; a; a = a->parent)
        if (a->type == NodeType::Element) chain.push_back(a);
    for (auto it = chain.rbegin(); it != chain.rend(); ++it)
        if (!(*it)->custom_props.empty()) stack.push_back(&(*it)->custom_props);
    return stack;
}

// Re-cascades `root` and its descendants. Returns the number of elements visited.
int cascade_subtree_with(Node* root, const CascadeSetup& setup, float viewport_width, float root_font) {
    CascadeCtx ctx;
    ctx.index = &setup.index;
    ctx.pseudo_generates = setup.pseudo_generates;
    ctx.root_font = root_font;
    ctx.viewport = viewport_width;
    ctx.keyframes = setup.keyframes;
    ctx.expanded = &setup.expanded;
    ctx.rule_base = setup.rule_base;
    int elements = 0;
    ctx.elements = &elements;

    std::vector<const PropScope*> props = ancestor_scope(root);
    ComputedStyle parent_style = style_of(root->parent);
    // The document node has no style of its own; a document-wide pass starts at
    // the initial 16px root font.
    if (!root->parent || root->parent->type == NodeType::Document) parent_style.font_size = "16px";
    std::uint64_t anc_bloom = 0;
    for (const Node* a = root->parent; a; a = a->parent) anc_bloom |= bloom_node(a);
    walk(root, parent_style, props, ctx, anc_bloom);
    return elements;
}

// Is `n` still reachable from the document? A removed subtree is parked in the
// JS host's detached list, so its pointers stay valid but it no longer paints.
bool attached_to(const Node* n, const Node* doc) {
    for (const Node* a = n; a; a = a->parent)
        if (a == doc) return true;
    return false;
}

const Node* document_of(const Node* n) {
    const Node* top = n;
    for (const Node* a = n; a; a = a->parent) top = a;
    return top;
}

}  // namespace

bool ComplexSelector::matches(const Node* n) const {
    const Parts& parts = cached_complex(text);
    if (parts.empty()) return false;
    return match_parts(n, parts, parts.size() - 1);
}

std::uint32_t selector_dependency_flags(const std::string& selector) {
    return cached_selector_deps(selector).flags;
}

bool selector_depends_on_ancestor_class(const std::string& selector, const std::string& cls) {
    const SelectorDeps& d = cached_selector_deps(selector);
    for (const std::string& c : d.ancestor_classes)
        if (c == cls) return true;
    for (const std::string& c : d.sibling_classes)
        if (c == cls) return true;
    return false;
}

int selector_specificity(const std::string& selector) {
    for (const std::string& piece : split_top_commas(selector)) {
        const Parts& parts = nested_parts(piece);
        if (!parts.empty()) return spec_of_parts(parts);
    }
    return 0;
}

void apply_cascade(Node* doc, const StyleSheet& sheet, float viewport_width) {
    stats_begin();
    const CascadeSetup& setup = build_setup(sheet, viewport_width);

    ComputedStyle root_style;
    root_style.font_size = "16px";

    auto pass = [&](float root_font) {
        CascadeCtx ctx;
        ctx.index = &setup.index;
        ctx.pseudo_generates = setup.pseudo_generates;
        ctx.root_font = root_font;
        ctx.viewport = viewport_width;
        ctx.keyframes = setup.keyframes;
        ctx.expanded = &setup.expanded;
        ctx.rule_base = setup.rule_base;
        std::vector<const PropScope*> props;
        walk(doc, root_style, props, ctx, 0);
    };

    pass(16.0f);
    const float detected = root_font_size(doc);
    if (std::fabs(detected - 16.0f) > 0.01f && detected > 4.0f && detected < 64.0f) pass(detected);
    // A document-wide pass leaves every recorded subtree fresh, so the pending
    // mutation list is stale by definition. Without this, a page that mutates
    // heavily while its scripts run would carry those roots into the first live
    // reflow and fall back to a full cascade on it.
    take_dirty_nodes();
    remember_cascade(doc, viewport_width);
    report_cascade_stats("document");
}

void apply_cascade_subtree(Node* root, const StyleSheet& sheet, float viewport_width) {
    if (!root) return;
    if (root->type == NodeType::Document) {
        apply_cascade(root, sheet, viewport_width);
        return;
    }
    // The root font is a property of <html>, which a subtree re-cascade never
    // touches (its own root is below it), so it is read, not re-detected.
    const Node* doc = document_of(root);
    stats_begin();
    const CascadeSetup& setup = build_setup(sheet, viewport_width);
    cascade_subtree_with(root, setup, viewport_width, doc ? root_font_size(doc) : 16.0f);
    remember_cascade(doc, viewport_width);
    report_cascade_stats("subtree");
}

void apply_cascade_incremental(Node* doc, const StyleSheet& sheet, float viewport_width) {
    std::vector<Node*> dirty = take_dirty_nodes();
    const bool debug = std::getenv("NW_DEBUG_TIME") != nullptr;
    if (!doc) return;

    auto full = [&](const char* why) {
        const auto t0 = std::chrono::steady_clock::now();
        apply_cascade(doc, sheet, viewport_width);
        remember_cascade(doc, viewport_width);
        if (debug) {
            const auto t1 = std::chrono::steady_clock::now();
            const double ms =
                std::chrono::duration_cast<std::chrono::microseconds>(t1 - t0).count() / 1000.0;
            std::fprintf(stderr, "reflow: full cascade (%s), %.1fms\n", why, ms);
        }
    };

    if (dirty.empty()) {
        // No mutation was recorded: the caller changed something else (hover,
        // focus, a viewport change), which can match any node in the document.
        // But when none of those actually changed either, re-cascading is pure
        // waste: on getbootstrap.com a document-wide pass is 2.7-3.7 *seconds*,
        // and a click that opened a dialog paid it twice (once for the recorded
        // mutation, once for this empty call) — the frame the user was waiting
        // for arrived ~3.4s after the press, which reads as a dead button. The
        // inputs that legitimately need a re-cascade here are the pointer state,
        // NW_STATE's forced states and the viewport width; anything else marks
        // its nodes dirty.
        if (cascade_is_noop(doc, viewport_width)) return;
        full("nothing recorded");
        return;
    }
    // Escape hatch for the fidelity gate: render a page with this set and the
    // frames must be byte-identical to the incremental path.
    if (std::getenv("NW_NO_SUBTREE_CASCADE")) {
        full("NW_NO_SUBTREE_CASCADE");
        return;
    }
    if (dirty.size() > 64) {
        full("too many mutated nodes");
        return;
    }

    std::unordered_set<Node*> recorded(dirty.begin(), dirty.end());
    std::vector<Node*> roots;
    for (Node* n : recorded) {
        if (!n || n->type == NodeType::Text) continue;
        if (n == doc) {
            full("document mutated");
            return;
        }
        if (!attached_to(n, doc)) continue;   // mutated a detached subtree
        // Drop a root that an already-recorded ancestor covers: cascading the
        // ancestor re-cascades this node anyway, and doing both would run the
        // same element twice (the second pass would read the first pass's
        // output as "inherited").
        bool covered = false;
        for (Node* a = n->parent; a && a != doc; a = a->parent) {
            if (recorded.count(a)) {
                covered = true;
                break;
            }
        }
        if (!covered) roots.push_back(n);
    }
    if (roots.empty()) {
        if (debug) std::fprintf(stderr, "reflow: %zu mutation(s), all detached\n", dirty.size());
        return;
    }

    stats_begin();
    const auto t0 = std::chrono::steady_clock::now();
    const CascadeSetup& setup = build_setup(sheet, viewport_width);
    const auto t1 = std::chrono::steady_clock::now();
    const float root_font = root_font_size(doc);
    int elements = 0;
    for (Node* r : roots) elements += cascade_subtree_with(r, setup, viewport_width, root_font);
    if (debug) {
        const auto t2 = std::chrono::steady_clock::now();
        auto ms = [](auto a, auto b) {
            return std::chrono::duration_cast<std::chrono::microseconds>(b - a).count() / 1000.0;
        };
        std::fprintf(stderr,
                     "reflow: incremental %zu subtree(s), %d element(s), %.1fms "
                     "(setup %.1fms + walk %.1fms)\n",
                     roots.size(), elements, ms(t0, t2), ms(t0, t1), ms(t1, t2));
    }
    remember_cascade(doc, viewport_width);
    report_cascade_stats("incremental");
}

ComputedStyle style_of(const Node* n) {
    ComputedStyle s;
    if (!n) return s;
    const StyleMap& m = n->computed_style;
    auto get = [&m](const char* k, const std::string& def) {
        auto it = m.find(k);
        return it == m.end() || it->second.empty() ? def : it->second;
    };
    s.color = get("color", s.color);
    s.background = get("background-color", get("background", s.background));
    s.background_image = get("background-image", "");
    s.backdrop_filter = get("backdrop-filter", get("-webkit-backdrop-filter", ""));
    s.font_size = get("font-size", s.font_size);
    s.font_family = get("font-family", s.font_family);
    s.font_weight = get("font-weight", s.font_weight);
    s.font_style = get("font-style", s.font_style);
    s.line_height = get("line-height", s.line_height);
    s.display = get("display", s.display);
    s.text_align = get("text-align", s.text_align);
    s.text_decoration = get("text-decoration", s.text_decoration);
    s.text_transform = get("text-transform", s.text_transform);
    s.white_space = get("white-space", s.white_space);
    s.letter_spacing = get("letter-spacing", s.letter_spacing);
    s.flex_direction = get("flex-direction", s.flex_direction);
    s.flex_wrap = get("flex-wrap", s.flex_wrap);
    s.justify_content = get("justify-content", s.justify_content);
    s.align_items = get("align-items", s.align_items);
    s.justify_items = get("justify-items", s.justify_items);
    s.align_content = get("align-content", s.align_content);
    s.align_self = get("align-self", s.align_self);
    s.flex_grow = get("flex-grow", s.flex_grow);
    s.flex_shrink = get("flex-shrink", s.flex_shrink);
    s.flex_basis = get("flex-basis", s.flex_basis);
    s.row_gap = get("row-gap", s.row_gap);
    s.column_gap = get("column-gap", s.column_gap);
    s.grid_template_columns = get("grid-template-columns", s.grid_template_columns);
    s.grid_template_areas = get("grid-template-areas", s.grid_template_areas);
    s.grid_area = get("grid-area", s.grid_area);
    s.grid_template_rows = get("grid-template-rows", s.grid_template_rows);
    s.grid_auto_flow = get("grid-auto-flow", s.grid_auto_flow);
    s.grid_column = get("grid-column", s.grid_column);
    s.order = get("order", s.order);
    s.box_sizing = get("box-sizing", s.box_sizing);
    s.width = get("width", s.width);
    s.height = get("height", s.height);
    s.min_width = get("min-width", s.min_width);
    s.max_width = get("max-width", s.max_width);
    s.min_height = get("min-height", s.min_height);
    s.max_height = get("max-height", s.max_height);
    s.position = get("position", s.position);
    s.top = get("top", s.top);
    s.right = get("right", s.right);
    s.bottom = get("bottom", s.bottom);
    s.left = get("left", s.left);
    s.z_index = get("z-index", s.z_index);
    s.text_wrap = get("text-wrap", s.text_wrap);
    s.opacity = get("opacity", s.opacity);
    s.overflow = get("overflow", s.overflow);
    s.border_style = get("border-style", s.border_style);
    s.border_width = get("border-width", s.border_width);
    s.border_color = get("border-color", s.border_color);
    s.border_top_width = get("border-top-width", s.border_top_width);
    s.border_right_width = get("border-right-width", s.border_right_width);
    s.border_bottom_width = get("border-bottom-width", s.border_bottom_width);
    s.border_left_width = get("border-left-width", s.border_left_width);
    s.border_top_color = get("border-top-color", s.border_top_color);
    s.border_right_color = get("border-right-color", s.border_right_color);
    s.border_bottom_color = get("border-bottom-color", s.border_bottom_color);
    s.border_left_color = get("border-left-color", s.border_left_color);
    s.border_radius = get("border-radius", s.border_radius);
    s.margin_top = get("margin-top", s.margin_top);
    s.margin_bottom = get("margin-bottom", s.margin_bottom);
    s.margin_left = get("margin-left", s.margin_left);
    s.margin_right = get("margin-right", s.margin_right);
    s.padding_top = get("padding-top", s.padding_top);
    s.padding_bottom = get("padding-bottom", s.padding_bottom);
    s.padding_left = get("padding-left", s.padding_left);
    s.padding_right = get("padding-right", s.padding_right);
    s.vertical_align = get("vertical-align", s.vertical_align);
    s.visibility = get("visibility", s.visibility);
    s.cursor = get("cursor", s.cursor);
    s.transform = get("transform", s.transform);
    s.transform_origin = get("transform-origin", s.transform_origin);
    s.box_shadow = get("box-shadow", s.box_shadow);
    s.aspect_ratio = get("aspect-ratio", s.aspect_ratio);
    s.object_fit = get("object-fit", s.object_fit);
    s.object_position = get("object-position", s.object_position);
    s.text_overflow = get("text-overflow", s.text_overflow);
    s.clip_path = get("clip-path", s.clip_path);
    s.mask_image = get("mask-image", get("-webkit-mask-image", s.mask_image));
    if (s.mask_image == "none") s.mask_image.clear();
    s.transition = get("transition", s.transition);
    s.animation = get("animation", s.animation);
    s.container_type = get("container-type", s.container_type);
    s.container_name = get("container-name", s.container_name);
    s.content = get("content", s.content);
    s.overflow_x = get("overflow-x", get("overflow", s.overflow_x));
    s.overflow_y = get("overflow-y", get("overflow", s.overflow_y));
    if (s.border_width == "0" || s.border_width.empty()) {
        // derive the summary width from the per-side values
        const Length tw = parse_length(s.border_top_width, 16, 16);
        if (tw.valid && tw.px > 0) s.border_width = s.border_top_width;
    }
    return s;
}

// Synthetic pointer state (public: the CLI hit-tests and sets it).
void set_hover_node(const Node* n) {
    // A hover change can only restyle the new/old hovered element and their
    // subtrees (`.btn:hover`, `.card:hover .title`), so record those as dirty and
    // let the incremental cascade walk two subtrees instead of the document. The
    // full document pass this replaces costs 2.7-3.7s on getbootstrap.com, which
    // is why a mousemove over a hover-styled page felt frozen.
    const Node* old = g_hover_node;
    g_hover_node = n;
    if (old && old != n) mark_node_dirty(const_cast<Node*>(old));
    if (n) mark_node_dirty(const_cast<Node*>(n));
}
const Node* hover_node() { return g_hover_node; }

}  // namespace nordwind
