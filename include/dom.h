#pragma once
#include <string>
#include <vector>
#include <memory>
#include <map>
#include <utility>

namespace nordwind {
enum class NodeType { Document, Element, Text, Comment, Doctype };

struct Node {
    NodeType type = NodeType::Element;
    std::string tag;
    std::string text;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<std::unique_ptr<Node>> children;
    Node* parent = nullptr;
    // Declarations resolved by the cascade (property -> specified value).
    std::map<std::string, std::string> computed_style;
    // Inline styles applied by scripts; they win over the cascade.
    std::map<std::string, std::string> style_override;

    Node* find_by_id(const std::string& id);
    std::string get_attr(const std::string& name) const;
};

std::unique_ptr<Node> parse_html(const std::string& html);
}
