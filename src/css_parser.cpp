#include "css.h"
#include "css_tokenizer.h"

#include <cctype>

namespace nordwind {
namespace {

std::string trim(const std::string& s) {
    size_t b = 0, e = s.size();
    while (b < e && std::isspace(static_cast<unsigned char>(s[b]))) ++b;
    while (e > b && std::isspace(static_cast<unsigned char>(s[e - 1]))) --e;
    return s.substr(b, e - b);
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
    std::string cur;
    for (char c : text) {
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

}  // namespace

int selector_specificity(const std::string& selector) {
    int spec = 0;
    char prev_significant = 0;
    for (size_t i = 0; i < selector.size();) {
        const char c = selector[i];
        if (c == '#') {
            spec += 10000;
            prev_significant = c;
            ++i;
            while (i < selector.size() &&
                   (std::isalnum(static_cast<unsigned char>(selector[i])) || selector[i] == '-' ||
                    selector[i] == '_')) {
                ++i;
            }
        } else if (c == '.' || c == '[' || c == ':') {
            spec += 100;
            prev_significant = c;
            ++i;
        } else if (c == '*' || c == '>' || c == '+' || c == '~' || std::isspace(static_cast<unsigned char>(c))) {
            prev_significant = c;
            ++i;
        } else if (std::isalnum(static_cast<unsigned char>(c)) || c == '-' || c == '_') {
            size_t j = i;
            while (j < selector.size() &&
                   (std::isalnum(static_cast<unsigned char>(selector[j])) || selector[j] == '-' ||
                    selector[j] == '_')) {
                ++j;
            }
            const bool is_after_qualifier = prev_significant == '.' || prev_significant == '#' ||
                                            prev_significant == ':' || prev_significant == '[';
            if (!is_after_qualifier) spec += 1;
            prev_significant = 'a';
            i = j;
        } else {
            ++i;
        }
    }
    return spec;
}

StyleSheet StyleSheet::parse(const std::string& css) {
    StyleSheet sheet;
    std::vector<CssToken> toks = tokenize_css(css);

    size_t i = 0;
    while (i < toks.size() && toks[i].type != CssTokenType::Eof) {
        if (toks[i].type == CssTokenType::RBrace || toks[i].type == CssTokenType::Semicolon) {
            ++i;
            continue;
        }

        const size_t sel_first = i;
        size_t brace = i;
        while (brace < toks.size() && toks[brace].type != CssTokenType::LBrace &&
               toks[brace].type != CssTokenType::Eof) {
            ++brace;
        }
        if (brace >= toks.size() || toks[brace].type == CssTokenType::Eof) break;

        const CssToken& first = toks[sel_first];
        const CssToken& last = toks[brace - 1 >= sel_first ? brace - 1 : sel_first];
        std::string selector_text =
            trim(css.substr(first.pos, (last.pos + last.len) - first.pos));

        Rule rule;
        bool is_at_rule = !selector_text.empty() && selector_text[0] == '@';

        // Declarations until the matching RBrace.
        size_t k = brace + 1;
        while (k < toks.size() && toks[k].type != CssTokenType::RBrace &&
               toks[k].type != CssTokenType::Eof) {
            if (toks[k].type != CssTokenType::Ident) {
                ++k;
                continue;
            }
            std::string name = toks[k].text;
            size_t colon = k + 1;
            while (colon < toks.size() && toks[colon].type != CssTokenType::Colon &&
                   toks[colon].type != CssTokenType::Semicolon &&
                   toks[colon].type != CssTokenType::RBrace) {
                ++colon;
            }
            if (colon >= toks.size() || toks[colon].type != CssTokenType::Colon) {
                k = colon;
                continue;
            }
            size_t v = colon + 1;
            size_t v_end = v;
            while (v_end < toks.size() && toks[v_end].type != CssTokenType::Semicolon &&
                   toks[v_end].type != CssTokenType::RBrace && toks[v_end].type != CssTokenType::Eof) {
                ++v_end;
            }
            std::string value;
            if (v_end > v) {
                const CssToken& vf = toks[v];
                const CssToken& vl = toks[v_end - 1];
                value = collapse_ws(trim(css.substr(vf.pos, (vl.pos + vl.len) - vf.pos)));
            }
            // Strip quotes from quoted values we kept verbatim.
            if (value.size() >= 2 && ((value.front() == '"' && value.back() == '"') ||
                                      (value.front() == '\'' && value.back() == '\''))) {
                value = value.substr(1, value.size() - 2);
            }
            if (!value.empty()) rule.decls.push_back({name, value});
            k = v_end;
            if (k < toks.size() && toks[k].type == CssTokenType::Semicolon) ++k;
        }

        if (!is_at_rule && !rule.decls.empty()) {
            for (const std::string& sel : split_selector_list(selector_text)) {
                if (sel.empty()) continue;
                ComplexSelector cs;
                cs.text = sel;
                cs.specificity = selector_specificity(sel);
                rule.selectors.push_back(std::move(cs));
            }
            if (!rule.selectors.empty()) sheet.rules.push_back(std::move(rule));
        }

        // Skip past this block's closing brace.
        i = k;
        if (i < toks.size() && toks[i].type == CssTokenType::RBrace) ++i;
    }

    return sheet;
}

}  // namespace nordwind
