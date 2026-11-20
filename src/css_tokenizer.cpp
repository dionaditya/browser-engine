#include "css_tokenizer.h"

#include <cctype>
#include <cstdlib>

namespace nordwind {
namespace {

bool is_ident_start(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_' || c == '-';
}
bool is_ident_char(char c) {
    return is_ident_start(c) || (c >= '0' && c <= '9');
}
bool is_digit(char c) { return c >= '0' && c <= '9'; }
bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}

}  // namespace

std::vector<CssToken> tokenize_css(const std::string& css) {
    std::vector<CssToken> out;
    size_t i = 0;
    const size_t n = css.size();

    auto push = [&](CssTokenType t, size_t pos, size_t len) {
        CssToken tok;
        tok.type = t;
        tok.pos = pos;
        tok.len = len;
        tok.text = css.substr(pos, len);
        out.push_back(std::move(tok));
    };

    while (i < n) {
        const char c = css[i];

        if (is_space(c)) { ++i; continue; }

        // Comments
        if (c == '/' && i + 1 < n && css[i + 1] == '*') {
            size_t close = css.find("*/", i + 2);
            i = (close == std::string::npos) ? n : close + 2;
            continue;
        }

        // Strings
        if (c == '"' || c == '\'') {
            size_t j = i + 1;
            while (j < n && css[j] != c) {
                if (css[j] == '\\' && j + 1 < n) ++j;
                ++j;
            }
            CssToken tok;
            tok.type = CssTokenType::String;
            tok.pos = i;
            tok.len = (j < n ? j + 1 : n) - i;
            tok.text = css.substr(i + 1, tok.len - 2 < tok.len ? tok.len - 2 : 0);
            out.push_back(std::move(tok));
            i = (j < n) ? j + 1 : n;
            continue;
        }

        // Numbers / dimensions
        if (is_digit(c) || (c == '.' && i + 1 < n && is_digit(css[i + 1]))) {
            size_t j = i;
            while (j < n && is_digit(css[j])) ++j;
            if (j < n && css[j] == '.' && j + 1 < n && is_digit(css[j + 1])) {
                ++j;
                while (j < n && is_digit(css[j])) ++j;
            }
            std::string numtext = css.substr(i, j - i);
            CssToken tok;
            tok.number = std::atof(numtext.c_str());
            if (j < n && (is_ident_start(css[j]) || css[j] == '%')) {
                size_t u = j;
                if (css[u] == '%') {
                    ++u;
                } else {
                    while (u < n && is_ident_char(css[u])) ++u;
                }
                tok.type = CssTokenType::Dimension;
                tok.unit = css.substr(j, u - j);
                tok.pos = i;
                tok.len = u - i;
                tok.text = numtext;
                i = u;
            } else {
                tok.type = CssTokenType::Number;
                tok.pos = i;
                tok.len = j - i;
                tok.text = numtext;
                i = j;
            }
            out.push_back(std::move(tok));
            continue;
        }

        // Hash (id selector / color)
        if (c == '#') {
            size_t j = i + 1;
            while (j < n && (is_ident_char(css[j]) || is_digit(css[j]))) ++j;
            CssToken tok;
            tok.type = CssTokenType::Hash;
            tok.pos = i;
            tok.len = j - i;
            tok.text = css.substr(i + 1, tok.len - 1);
            out.push_back(std::move(tok));
            i = j;
            continue;
        }

        // Ident
        if (is_ident_start(c)) {
            size_t j = i;
            while (j < n && is_ident_char(css[j])) ++j;
            push(CssTokenType::Ident, i, j - i);
            i = j;
            continue;
        }

        switch (c) {
            case ':': push(CssTokenType::Colon, i, 1); ++i; break;
            case ';': push(CssTokenType::Semicolon, i, 1); ++i; break;
            case '{': push(CssTokenType::LBrace, i, 1); ++i; break;
            case '}': push(CssTokenType::RBrace, i, 1); ++i; break;
            case '(': push(CssTokenType::LParen, i, 1); ++i; break;
            case ')': push(CssTokenType::RParen, i, 1); ++i; break;
            case ',': push(CssTokenType::Comma, i, 1); ++i; break;
            default: push(CssTokenType::Delim, i, 1); ++i; break;
        }
    }

    CssToken eof;
    eof.type = CssTokenType::Eof;
    eof.pos = n;
    out.push_back(std::move(eof));
    return out;
}

}  // namespace nordwind
