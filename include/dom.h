#pragma once
#include <string>
#include <vector>
#include <memory>
#include <map>
#include <unordered_map>
#include <utility>

namespace nordwind {

// Computed styles are looked up far more often than iterated (8.7M finds in one
// Wikipedia cascade vs 60 fields per element), so they live in a hash map. The
// string keys are still the next thing to replace (property ids); this is the
// first step and it is byte-identical because every consumer is key-based.
using StyleMap = std::unordered_map<std::string, std::string>;
enum class NodeType { Document, Element, Text, Comment, Doctype };

struct Node {
    NodeType type = NodeType::Element;
    std::string tag;
    std::string text;
    std::vector<std::pair<std::string, std::string>> attrs;
    std::vector<std::unique_ptr<Node>> children;
    Node* parent = nullptr;
    // Declarations resolved by the cascade (property -> specified value).
    StyleMap computed_style;
    // ::before/::after declarations, keyed by pseudo name ("before"/"after").
    // Kept apart from computed_style so a generated box can be built from them
    // without leaking `position:absolute; inset:0` onto the element itself.
    std::map<std::string, StyleMap> pseudo_styles;
    // Inline styles applied by scripts; they win over the cascade.
    StyleMap style_override;
    // Custom properties ("--bs-body-bg" -> value) declared on this element.
    // Consumers inherit these down the tree while applying the cascade.
    // Custom properties this element declares (not inherited ones: those live
    // on ancestors). Unordered: lookups dominate, and the map was the single
    // hottest container in the cascade (~457 inserts per element).
    std::unordered_map<std::string, std::string> custom_props;

    // Geometry of the last layout pass (border box, viewport coordinates),
    // published so scripts can read offsetWidth/getBoundingClientRect. Inline
    // elements union their line boxes into the same fields.
    float box_x = 0, box_y = 0, box_w = 0, box_h = 0;
    bool has_rect = false;

    // Scroll state. `scroll_y`/`scroll_x` are the offsets a script or the CLI set
    // (layout clamps them); `scroll_h`/`scroll_w` and `client_h`/`client_w` are
    // what layout reports back, so scrollTop/scrollHeight/clientHeight read real
    // numbers instead of zeros.
    float scroll_y = 0, scroll_x = 0;
    float scroll_h = 0, scroll_w = 0;
    float client_h = 0, client_w = 0;
    bool is_scroll_port = false;

    Node* find_by_id(const std::string& id);
    std::string get_attr(const std::string& name) const;
    // Non-allocating lookup for hot paths (selector matching, layout reads).
    // Returns nullptr when the attribute is absent.
    const std::string* attr(const std::string& name) const;
    // Presence, not value: `<input checked>` and `setAttribute('checked','')`
    // both store an empty string, and `get_attr(x) != ""` is false for them.
    bool has_attr(const std::string& name) const;
    void set_attr(const std::string& name, const std::string& value);
    bool has_class(const std::string& cls) const;
};

std::unique_ptr<Node> parse_html(const std::string& html);
}
