#pragma once
#include <string>
#include <utility>
#include <vector>

namespace nordwind {

enum class TokenType { StartTag, EndTag, Text, Comment, Doctype, Eof };

struct Token {
    TokenType type = TokenType::Eof;
    std::string name;   // tag name (lowercased) for StartTag/EndTag
    std::string text;   // Text / Comment / Doctype content
    std::vector<std::pair<std::string, std::string>> attrs;
    bool self_closing = false;
};

std::vector<Token> tokenize(const std::string& html);
bool is_void_tag(const std::string& name);
}
