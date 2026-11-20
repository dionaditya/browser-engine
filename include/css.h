#pragma once
#include "dom.h"
#include <map>
#include <string>
#include <vector>

namespace nordwind {
struct Declaration { std::string name, value; };

struct ComplexSelector {
    std::string text;
    int specificity = 0;
    bool matches(const Node* n) const;
};

struct Rule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> decls;
};

struct StyleSheet {
    std::vector<Rule> rules;
    static StyleSheet parse(const std::string& css);
};

struct ComputedStyle {
    std::string color = "black";
    std::string background = "transparent";
    std::string font_size = "16px";
    std::string font_family = "serif";
    std::string font_weight = "normal";
    std::string font_style = "normal";
    std::string line_height = "normal";
    std::string display = "block";
    std::string text_align = "left";
    std::string flex_direction = "row";
    std::string width = "auto";
    std::string height = "auto";
    std::string border_width = "0";
    std::string border_color = "currentColor";
    std::string margin_top = "0", margin_bottom = "0";
    std::string margin_left = "0", margin_right = "0";
    std::string padding_top = "0", padding_bottom = "0";
    std::string padding_left = "0", padding_right = "0";
};

int selector_specificity(const std::string& selector);
void apply_cascade(Node* doc, const StyleSheet& sheet);
ComputedStyle style_of(const Node* n);
}
