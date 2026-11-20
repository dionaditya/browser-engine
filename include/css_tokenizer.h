#pragma once
#include <string>
#include <vector>

namespace nordwind {

enum class CssTokenType {
    Ident, Hash, Number, Dimension, String, Delim,
    Colon, Semicolon, LBrace, RBrace, LParen, RParen, Comma, Eof
};

struct CssToken {
    CssTokenType type = CssTokenType::Eof;
    std::string text;   // Ident/string content, or dim unit in `unit`
    std::string unit;   // for Dimension
    double number = 0;  // for Number/Dimension
    size_t pos = 0;     // byte offset in source
    size_t len = 0;     // byte length in source
};

std::vector<CssToken> tokenize_css(const std::string& css);
}
