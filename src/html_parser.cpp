#include "dom.h"
#include "html_tokenizer.h"

#include <algorithm>
#include <cstdlib>

namespace nordwind {
namespace {

bool is_all_space(const std::string& s) {
    for (char c : s) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f') return false;
    }
    return true;
}

bool is_head_content(const std::string& tag) {
    return tag == "title" || tag == "meta" || tag == "link" || tag == "style" ||
           tag == "script" || tag == "base";
}

// Named entities worth decoding without an HTML5 table (real pages mostly use
// these); numeric references cover everything else.
void append_utf8(std::string& out, unsigned long cp) {
    if (cp < 0x80) {
        out.push_back(static_cast<char>(cp));
    } else if (cp < 0x800) {
        out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else if (cp < 0x10000) {
        out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    } else {
        out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
        out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
    }
}

struct NamedEntity {
    const char* name;
    unsigned long cp;
    bool needs_semicolon;
};

const NamedEntity kNamedEntities[] = {
    {"amp", '&', true},      {"lt", '<', true},       {"gt", '>', true},
    {"quot", '"', true},     {"apos", '\'', true},    {"nbsp", 0xA0, true},
    {"copy", 0xA9, true},    {"reg", 0xAE, true},     {"trade", 0x2122, true},
    {"hellip", 0x2026, true},{"mdash", 0x2014, true}, {"ndash", 0x2013, true},
    {"middot", 0xB7, false}, {"bull", 0x2022, true},  {"times", 0xD7, true},
    {"divide", 0xF7, true},  {"deg", 0xB0, true},     {"laquo", 0xAB, true},
    {"raquo", 0xBB, true},   {"ldquo", 0x201C, true}, {"rdquo", 0x201D, true},
    {"lsquo", 0x2018, true}, {"rsquo", 0x2019, true}, {"larr", 0x2190, true},
    {"rarr", 0x2192, true},  {"uarr", 0x2191, true},  {"darr", 0x2193, true},
    {"check", 0x2713, true}, {"thinsp", 0x2009, true},{"ensp", 0x2002, true},
    {"emsp", 0x2003, true},  {"shy", 0xAD, true},     {"euro", 0x20AC, true},
    {"pound", 0xA3, true},   {"yen", 0xA5, true},     {"cent", 0xA2, true},
    {"sect", 0xA7, true},    {"para", 0xB6, true},    {"plusmn", 0xB1, true},
    {"frac12", 0xBD, true},  {"frac14", 0xBC, true},  {"sup2", 0xB2, true},
    {"micro", 0xB5, true},   {"rsaquo", 0x203A, true},
    {"lsaquo", 0x2039, true},{"star", 0x2606, true},  {"num", '#', true},
};

// Decodes `&amp;`, `&#38;`, `&#x26;` and a small named table. Unknown or
// unterminated references are left untouched, like a browser does.
std::string decode_entities(const std::string& in) {
    if (in.find('&') == std::string::npos) return in;
    std::string out;
    out.reserve(in.size());
    for (size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '&') {
            out.push_back(in[i]);
            continue;
        }
        const size_t semi = in.find(';', i + 1);
        // A reference never spans a space or a second ampersand; cap the scan.
        if (semi == std::string::npos || semi - i > 12) {
            out.push_back('&');
            continue;
        }
        const std::string ref = in.substr(i + 1, semi - i - 1);
        if (!ref.empty() && ref[0] == '#') {
            unsigned long cp = 0;
            bool ok = false;
            if (ref.size() > 1 && (ref[1] == 'x' || ref[1] == 'X')) {
                char* end = nullptr;
                cp = std::strtoul(ref.c_str() + 2, &end, 16);
                ok = end && *end == '\0' && ref.size() > 2;
            } else if (ref.size() > 1) {
                char* end = nullptr;
                cp = std::strtoul(ref.c_str() + 1, &end, 10);
                ok = end && *end == '\0';
            }
            if (ok && cp > 0 && cp <= 0x10FFFF) {
                append_utf8(out, cp);
                i = semi;
                continue;
            }
            out.push_back('&');
            continue;
        }
        bool matched = false;
        for (const NamedEntity& e : kNamedEntities) {
            if (ref == e.name) {
                append_utf8(out, e.cp);
                matched = true;
                break;
            }
        }
        if (!matched) {
            out.push_back('&');
            continue;
        }
        i = semi;
    }
    return out;
}

Node* append_child(Node* parent, NodeType type, const std::string& tag) {
    auto n = std::make_unique<Node>();
    n->type = type;
    n->tag = tag;
    n->parent = parent;
    Node* raw = n.get();
    parent->children.push_back(std::move(n));
    return raw;
}

}  // namespace

Node* Node::find_by_id(const std::string& id) {
    if (get_attr("id") == id) return this;
    for (auto& child : children) {
        if (Node* hit = child->find_by_id(id)) return hit;
    }
    return nullptr;
}

std::string Node::get_attr(const std::string& name) const {
    for (const auto& kv : attrs) {
        if (kv.first == name) return kv.second;
    }
    return {};
}

const std::string* Node::attr(const std::string& name) const {
    for (const auto& kv : attrs)
        if (kv.first == name) return &kv.second;
    return nullptr;
}

bool Node::has_attr(const std::string& name) const {
    for (const auto& kv : attrs) {
        if (kv.first == name) return true;
    }
    return false;
}

// Declared in dom.h and used by tests to model what the JS host's
// `setAttribute` native does; the host itself writes `attrs` in place.
void Node::set_attr(const std::string& name, const std::string& value) {
    for (auto& kv : attrs) {
        if (kv.first == name) {
            kv.second = value;
            return;
        }
    }
    attrs.emplace_back(name, value);
}

bool Node::has_class(const std::string& cls) const {
    // `get_attr` returns a copy; matching calls this for every class of every
    // candidate rule, so the copy dominated selector matching.
    const std::string* classes_ptr = attr("class");
    if (!classes_ptr || classes_ptr->empty()) return false;
    const std::string& classes = *classes_ptr;
    size_t i = 0;
    while (i < classes.size()) {
        while (i < classes.size() && std::isspace(static_cast<unsigned char>(classes[i]))) ++i;
        const size_t start = i;
        while (i < classes.size() && !std::isspace(static_cast<unsigned char>(classes[i]))) ++i;
        if (i > start && classes.compare(start, i - start, cls) == 0) return true;
    }
    return false;
}

std::unique_ptr<Node> parse_html(const std::string& html) {
    auto doc = std::make_unique<Node>();
    doc->type = NodeType::Document;
    doc->tag = "#document";

    Node* html_node = append_child(doc.get(), NodeType::Element, "html");
    Node* head = nullptr;
    Node* body = nullptr;

    std::vector<Node*> stack{doc.get(), html_node};

    auto cur = [&]() -> Node* { return stack.back(); };
    auto ensure_head = [&]() -> Node* {
        if (!head) head = append_child(html_node, NodeType::Element, "head");
        return head;
    };
    auto ensure_body = [&]() -> Node* {
        if (!body) body = append_child(html_node, NodeType::Element, "body");
        return body;
    };
    auto pop_to = [&](Node* target) {
        while (stack.size() > 1 && stack.back() != target) stack.pop_back();
    };

    for (const Token& tok : tokenize(html)) {
        switch (tok.type) {
            case TokenType::StartTag: {
                if (tok.name == "html") {
                    html_node->attrs = tok.attrs;
                    break;
                }
                if (tok.name == "head") {
                    ensure_head();
                    head->attrs = tok.attrs;
                    pop_to(html_node);
                    stack.push_back(head);
                    break;
                }
                if (tok.name == "body") {
                    ensure_body();
                    body->attrs = tok.attrs;
                    pop_to(html_node);
                    stack.push_back(body);
                    break;
                }
                if (cur() == html_node) {
                    stack.push_back(is_head_content(tok.name) ? ensure_head() : ensure_body());
                } else if (cur() == head && !is_head_content(tok.name)) {
                    pop_to(html_node);
                    stack.push_back(ensure_body());
                }
                Node* n = append_child(cur(), NodeType::Element, tok.name);
                n->attrs = tok.attrs;
                for (auto& kv : n->attrs) kv.second = decode_entities(kv.second);
                if (!tok.self_closing) stack.push_back(n);
                break;
            }
            case TokenType::EndTag: {
                if (tok.name == "html") {
                    pop_to(html_node);
                    break;
                }
                for (size_t i = stack.size(); i-- > 1;) {
                    if (stack[i]->tag == tok.name) {
                        stack.resize(i);
                        break;
                    }
                }
                break;
            }
            case TokenType::Text: {
                if (is_all_space(tok.text)) {
                    if (cur() == html_node) break;  // ignore stray whitespace between blocks
                } else if (cur() == html_node) {
                    stack.push_back(ensure_body());
                }
                Node* n = append_child(cur(), NodeType::Text, "");
                n->text = decode_entities(tok.text);
                break;
            }
            case TokenType::Comment: {
                Node* n = append_child(cur(), NodeType::Comment, "");
                n->text = tok.text;
                break;
            }
            case TokenType::Doctype: {
                Node* n = append_child(doc.get(), NodeType::Doctype, "");
                n->text = tok.text;
                break;
            }
            case TokenType::Eof:
                break;
        }
    }

    return doc;
}

}  // namespace nordwind
