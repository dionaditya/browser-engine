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
    // ::before/::after declarations, keyed by pseudo name ("before"/"after").
    // Kept apart from computed_style so a generated box can be built from them
    // without leaking `position:absolute; inset:0` onto the element itself.
    std::map<std::string, std::map<std::string, std::string>> pseudo_styles;
    // Inline styles applied by scripts; they win over the cascade.
    std::map<std::string, std::string> style_override;
    // Custom properties ("--bs-body-bg" -> value) declared on this element.
    // Consumers inherit these down the tree while applying the cascade.
    std::map<std::string, std::string> custom_props;

    Node* find_by_id(const std::string& id);
    std::string get_attr(const std::string& name) const;
    void set_attr(const std::string& name, const std::string& value);
    bool has_class(const std::string& cls) const;
};

std::unique_ptr<Node> parse_html(const std::string& html);
}
