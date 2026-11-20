#include "html_tokenizer.h"

#include <cctype>
#include <cstring>

namespace nordwind {
namespace {

char lower(char c) { return static_cast<char>(std::tolower(static_cast<unsigned char>(c))); }

bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f';
}
bool is_alpha(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}
bool is_tag_char(char c) {
    return is_alpha(c) || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == ':' || c == '.';
}

std::string lowercased(const std::string& s) {
    std::string out = s;
    for (char& c : out) c = lower(c);
    return out;
}

// Case-insensitive search for needle in haystack starting at `from`.
size_t find_ci(const std::string& haystack, const char* needle, size_t from) {
    const size_t n = std::strlen(needle);
    if (haystack.size() < n) return std::string::npos;
    for (size_t i = from; i + n <= haystack.size(); ++i) {
        size_t j = 0;
        for (; j < n; ++j) {
            if (lower(haystack[i + j]) != lower(needle[j])) break;
        }
        if (j == n) return i;
    }
    return std::string::npos;
}

const char* const kVoidTags[] = {"area", "base",  "br",    "col",   "embed", "hr",   "img",
                                 "input", "link", "meta",  "source", "track", "wbr", "param"};

const char* const kRawTextTags[] = {"script", "style"};

}  // namespace

bool is_void_tag(const std::string& name) {
    for (const char* t : kVoidTags) {
        if (name == t) return true;
    }
    return false;
}

static bool is_raw_text_tag(const std::string& name) {
    for (const char* t : kRawTextTags) {
        if (name == t) return true;
    }
    return false;
}

std::vector<Token> tokenize(const std::string& html) {
    std::vector<Token> out;
    size_t i = 0;
    const size_t n = html.size();

    auto flush_text = [&](size_t begin, size_t end) {
        if (end > begin) {
            Token t;
            t.type = TokenType::Text;
            t.text = html.substr(begin, end - begin);
            out.push_back(std::move(t));
        }
    };

    while (i < n) {
        if (html[i] != '<') {
            size_t next = html.find('<', i);
            if (next == std::string::npos) next = n;
            flush_text(i, next);
            i = next;
            continue;
        }

        // Comment
        if (html.compare(i, 4, "<!--") == 0) {
            size_t close = html.find("-->", i + 4);
            Token t;
            t.type = TokenType::Comment;
            if (close == std::string::npos) {
                t.text = html.substr(i + 4);
                i = n;
            } else {
                t.text = html.substr(i + 4, close - (i + 4));
                i = close + 3;
            }
            out.push_back(std::move(t));
            continue;
        }

        // Doctype / markup declaration
        if (html.compare(i, 2, "<!") == 0) {
            size_t close = html.find('>', i);
            Token t;
            if (close == std::string::npos) {
                t.type = TokenType::Comment;
                t.text = html.substr(i + 2);
                i = n;
            } else {
                std::string body = html.substr(i + 2, close - i - 2);
                if (lowercased(body.substr(0, 7)) == "doctype") {
                    t.type = TokenType::Doctype;
                    t.text = body.substr(7);
                } else {
                    t.type = TokenType::Comment;
                    t.text = body;
                }
                i = close + 1;
            }
            out.push_back(std::move(t));
            continue;
        }

        // End tag
        if (html.compare(i, 2, "</") == 0 && i + 2 < n && is_alpha(html[i + 2])) {
            size_t j = i + 2;
            size_t name_begin = j;
            while (j < n && is_tag_char(html[j])) ++j;
            Token t;
            t.type = TokenType::EndTag;
            t.name = lowercased(html.substr(name_begin, j - name_begin));
            size_t close = html.find('>', j);
            i = (close == std::string::npos) ? n : close + 1;
            out.push_back(std::move(t));
            continue;
        }

        // Start tag
        if (i + 1 < n && is_alpha(html[i + 1])) {
            size_t j = i + 1;
            size_t name_begin = j;
            while (j < n && is_tag_char(html[j])) ++j;
            Token t;
            t.type = TokenType::StartTag;
            t.name = lowercased(html.substr(name_begin, j - name_begin));

            bool closed = false;
            while (j < n) {
                while (j < n && is_space(html[j])) ++j;
                if (j >= n) break;
                if (html[j] == '>') { ++j; closed = true; break; }
                if (html[j] == '/') {
                    if (j + 1 < n && html[j + 1] == '>') {
                        t.self_closing = true;
                        j += 2;
                        closed = true;
                        break;
                    }
                    ++j;
                    continue;
                }
                // attribute name
                size_t an_begin = j;
                while (j < n && !is_space(html[j]) && html[j] != '=' && html[j] != '>' &&
                       html[j] != '/') {
                    ++j;
                }
                std::string aname = lowercased(html.substr(an_begin, j - an_begin));
                while (j < n && is_space(html[j])) ++j;
                std::string avalue;
                if (j < n && html[j] == '=') {
                    ++j;
                    while (j < n && is_space(html[j])) ++j;
                    if (j < n && (html[j] == '"' || html[j] == '\'')) {
                        char q = html[j++];
                        size_t v_begin = j;
                        while (j < n && html[j] != q) ++j;
                        avalue = html.substr(v_begin, j - v_begin);
                        if (j < n) ++j;
                    } else {
                        size_t v_begin = j;
                        while (j < n && !is_space(html[j]) && html[j] != '>') ++j;
                        avalue = html.substr(v_begin, j - v_begin);
                    }
                }
                if (!aname.empty()) t.attrs.emplace_back(std::move(aname), std::move(avalue));
            }

            if (!closed) {
                // Unterminated tag: treat rest as text.
                flush_text(i, n);
                i = n;
                continue;
            }

            bool self_closing = t.self_closing || is_void_tag(t.name);
            t.self_closing = self_closing;
            std::string tag_name = t.name;
            out.push_back(std::move(t));
            i = j;

            // Raw text elements: script/style content is text until matching close tag.
            if (!self_closing && is_raw_text_tag(tag_name)) {
                std::string close_pattern = "</" + tag_name;
                size_t close = find_ci(html, close_pattern.c_str(), i);
                if (close == std::string::npos) {
                    flush_text(i, n);
                    i = n;
                } else {
                    flush_text(i, close);
                    i = close;
                }
            }
            continue;
        }

        // Lone '<' is text.
        flush_text(i, i + 1);
        ++i;
    }

    Token eof;
    eof.type = TokenType::Eof;
    out.push_back(std::move(eof));
    return out;
}

}  // namespace nordwind
