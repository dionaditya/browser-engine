#include "dom.h"
#include "html_tokenizer.h"

#include <algorithm>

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
                n->text = tok.text;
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
