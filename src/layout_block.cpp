#include "layout.h"

#include "image.h"
#include "page.h"

#include <algorithm>
#include <cctype>
#include <cstdlib>

namespace nordwind {

float css_px(const std::string& value, float fallback) {
    if (value.empty()) return fallback;
    char* end = nullptr;
    const double v = std::strtod(value.c_str(), &end);
    if (end == value.c_str()) return fallback;
    while (*end && std::isspace(static_cast<unsigned char>(*end))) ++end;
    if (*end == '%') return fallback;
    return static_cast<float>(v);
}

namespace {

bool is_inline_level(const Node* n) {
    if (n->type == NodeType::Text) return true;
    if (n->type != NodeType::Element) return false;
    const std::string d = style_of(n).display;
    return d == "inline" || d == "inline-block";
}

bool is_blank_text(const Node* n) {
    if (n->type != NodeType::Text) return false;
    for (char c : n->text) {
        if (c != ' ' && c != '\t' && c != '\n' && c != '\r' && c != '\f') return false;
    }
    return true;
}

Box* make_box(Layout& layout, const Node* node) {
    Box* box = layout.alloc();
    box->node = node;
    box->style = style_of(node);

    // <img> is replaced content: always a block-level box of its own so the
    // layout pass can give it a real width/height from the bitmap.
    if (node->type == NodeType::Element && node->tag == "img") {
        const std::string src = node->get_attr("src");
        if (!src.empty()) {
            box->kind = BoxKind::Block;
            box->image_url = url_join(layout.base_url, src);
            return box;
        }
    }
    box->margin_top = css_px(box->style.margin_top, 0);
    box->margin_bottom = css_px(box->style.margin_bottom, 0);
    box->margin_left = css_px(box->style.margin_left, 0);
    box->margin_right = css_px(box->style.margin_right, 0);
    box->padding_top = css_px(box->style.padding_top, 0);
    box->padding_bottom = css_px(box->style.padding_bottom, 0);
    box->padding_left = css_px(box->style.padding_left, 0);
    box->padding_right = css_px(box->style.padding_right, 0);
    if (!box->style.background.empty() && box->style.background != "transparent") {
        box->background = box->style.background;
    }
    box->border_width = css_px(box->style.border_width, 0);
    if (box->border_width > 0 && !box->style.border_color.empty()) {
        box->border_color = box->style.border_color;
    }

    if (is_inline_level(node)) {
        box->kind = (node->type == NodeType::Text) ? BoxKind::Text : BoxKind::Inline;
        if (node->type == NodeType::Element) {
            for (auto& c : node->children) {
                if (c->type == NodeType::Comment || c->type == NodeType::Doctype) continue;
                if (style_of(c.get()).display == "none") continue;
                box->children.push_back(make_box(layout, c.get()));
            }
        }
        return box;
    }

    box->kind = BoxKind::Block;
    Box* anonymous = nullptr;
    for (auto& c : node->children) {
        const Node* child = c.get();
        if (child->type == NodeType::Comment || child->type == NodeType::Doctype) continue;
        if (is_inline_level(child)) {
            if (is_blank_text(child)) continue;
            if (!anonymous) {
                anonymous = layout.alloc();
                anonymous->kind = BoxKind::Anonymous;
                anonymous->node = nullptr;
                anonymous->style.text_align = box->style.text_align;
                box->children.push_back(anonymous);
            }
            anonymous->children.push_back(make_box(layout, child));
        } else {
            if (style_of(child).display == "none") continue;
            anonymous = nullptr;
            box->children.push_back(make_box(layout, child));
        }
    }
    return box;
}

// Max-content width: what the box would take on a single line.
void layout_block(Box* box, float x, float y, float width);

float intrinsic_width(const Box& b) {
    if (b.kind == BoxKind::Text) {
        if (!b.node) return 0;
        const float fs = css_px(b.style.font_size, 16);
        const bool bold = b.style.font_weight == "bold" || b.style.font_weight == "700";
        return measure_text_width_family(b.node->text, fs, bold, b.style.font_family);
    }
    float inner = 0;
    if (b.kind == BoxKind::Inline || b.kind == BoxKind::Anonymous) {
        for (const Box* c : b.children) inner += intrinsic_width(*c);
    } else {
        for (const Box* c : b.children) inner = std::max(inner, intrinsic_width(*c));
    }
    return inner + b.padding_left + b.padding_right + 2 * b.border_width;
}

// Adjacent vertical margins collapse: the gap is the larger of the two rather
// than their sum. Negative margins just add, which matches browsers closely
// enough for the cases we render.
float collapse_margin(float prev_bottom, float next_top) {
    if (prev_bottom <= 0 || next_top <= 0) return prev_bottom + next_top;
    return std::max(prev_bottom, next_top);
}

// Margins that collapse through their parent: when a block has no top padding
// or border, its first child's top margin merges with its own and the merged
// value applies above the parent (CSS 2.1 §8.3.1). Same for the bottom edge.
// Applied bottom-up so a chain like body > header > h1 collapses in one go.
void collapse_through(Box* box) {
    for (Box* c : box->children) collapse_through(c);
    if (box->kind != BoxKind::Block) return;

    if (box->padding_top == 0 && box->border_width == 0) {
        float merged = box->margin_top;
        Box* first = nullptr;
        for (Box* c : box->children) {
            if (c->kind == BoxKind::Block) {
                first = c;
                break;
            }
        }
        if (first) {
            merged = collapse_margin(box->margin_top, first->margin_top);
            box->margin_top = merged;
            first->margin_top = 0;
        }
    }
    if (box->padding_bottom == 0 && box->border_width == 0) {
        float merged = box->margin_bottom;
        Box* last = nullptr;
        for (auto it = box->children.rbegin(); it != box->children.rend(); ++it) {
            if ((*it)->kind == BoxKind::Block) {
                last = *it;
                break;
            }
        }
        if (last) {
            merged = collapse_margin(box->margin_bottom, last->margin_bottom);
            box->margin_bottom = merged;
            last->margin_bottom = 0;
        }
    }
}

bool is_flex_row(const Box* b) {
    return b->style.display == "flex" && b->style.flex_direction != "column";
}

// Row flex: share the line by intrinsic widths, grow when there is room and
// scale down proportionally when there is not.
void layout_flex_row(Box* box, float x, float y, float width) {
    box->x = x;
    box->y = y;
    box->width = width;

    const float inset_l = box->padding_left + box->border_width;
    const float inset_r = box->padding_right + box->border_width;
    const float content_x = x + inset_l;
    const float content_w = std::max(0.0f, width - inset_l - inset_r);

    std::vector<float> widths(box->children.size());
    std::vector<float> margins(box->children.size());
    float total = 0;
    for (size_t i = 0; i < box->children.size(); ++i) {
        const Box* c = box->children[i];
        widths[i] = std::max(1.0f, intrinsic_width(*c));
        margins[i] = css_px(c->style.margin_left, 0) + css_px(c->style.margin_right, 0);
        total += widths[i] + margins[i];
    }

    if (total > 0 && total < content_w && box->children.size() > 1) {
        // Spread the slack: browsers grow flex:1 items; without flex parsing the
        // closest sane approximation is an even share of the leftover space.
        const float slack = (content_w - total) / static_cast<float>(box->children.size());
        for (size_t i = 0; i < widths.size(); ++i) widths[i] += slack;
    } else if (total > content_w && total > 0) {
        const float scale = content_w / total;
        for (size_t i = 0; i < widths.size(); ++i) widths[i] *= scale;
    }

    float cursor = content_x;
    float max_h = 0;
    for (size_t i = 0; i < box->children.size(); ++i) {
        Box* c = box->children[i];
        cursor += css_px(c->style.margin_left, 0);
        layout_block(c, cursor, y + box->padding_top + box->border_width, widths[i]);
        max_h = std::max(max_h, c->height + css_px(c->style.margin_top, 0) +
                                     css_px(c->style.margin_bottom, 0));
        cursor += widths[i] + css_px(c->style.margin_right, 0);
    }
    box->height = max_h + box->padding_top + box->padding_bottom + 2 * box->border_width;
}

void layout_block(Box* box, float x, float y, float width) {
    // Anonymous boxes only ever hold inline content: flow it, never stack it.
    if (box->kind == BoxKind::Anonymous) {
        box->x = x;
        box->y = y;
        box->width = width;
        box->height = layout_inline(*box, x, y, width);
        return;
    }

    if (!box->image_url.empty()) {
        const Image* img = load_image(box->image_url);
        float w = css_px(box->style.width, 0);
        if (w <= 0) w = css_px(box->node->get_attr("width"), 0);
        float h = css_px(box->style.height, 0);
        if (h <= 0) h = css_px(box->node->get_attr("height"), 0);
        if (w <= 0 && img) w = static_cast<float>(img->width);
        if (h <= 0 && img && w > 0) h = w * static_cast<float>(img->height) / img->width;
        if (width > 0 && w > width) {
            const float s = width / w;
            w *= s;
            h *= s;
        }
        box->x = x;
        box->y = y;
        box->width = w;
        box->height = h;
        return;
    }

    if (is_flex_row(box)) {
        layout_flex_row(box, x, y, width);
        return;
    }

    box->x = x;
    box->y = y;
    box->width = width;
    box->height = 0;

    // Children live in the content box, so horizontal padding/border insets them.
    const float content_x = x + box->padding_left + box->border_width;
    const float content_w = std::max(0.0f, width - box->padding_left - box->padding_right -
                                              2 * box->border_width);

    float cy = y + box->padding_top + box->border_width;
    // Vertical margins between siblings collapse to the larger of the two
    // (CSS 2.1 §8.3.1); without this, unstyled documents come out too tall.
    float pending_margin = 0;
    bool first_child = true;
    for (Box* child : box->children) {
        if (child->kind == BoxKind::Anonymous) {
            cy += collapse_margin(first_child ? 0.0f : pending_margin, 0);
            pending_margin = 0;
            first_child = false;
            const float h = layout_inline(*child, content_x, cy, content_w);
            child->x = content_x;
            child->y = cy;
            child->width = content_w;
            child->height = h;
            cy += h;
            continue;
        }
        float inset = collapse_margin(first_child ? 0.0f : pending_margin, child->margin_top);
        // Parent/first-child collapsing: a child's top margin escapes its parent
        // when the parent has no top padding/border, so it overlaps the margin
        // the parent already contributed instead of stacking on top of it.
        if (first_child && box->padding_top == 0 && box->border_width == 0) {
            inset = std::max(0.0f, child->margin_top - box->margin_top);
        }
        cy += inset;
        first_child = false;
        pending_margin = child->margin_bottom;
        child->x = content_x + child->margin_left;
        layout_block(child, content_x + child->margin_left, cy,
                     std::max(0.0f, content_w - child->margin_left - child->margin_right));
        cy += child->height;
    }
    cy += pending_margin;
    box->height = (cy - y) + box->padding_bottom + box->border_width;
}

const Node* find_first(const Node* n, const char* tag) {
    if (n->type == NodeType::Element && n->tag == tag) return n;
    for (auto& c : n->children) {
        if (const Node* hit = find_first(c.get(), tag)) return hit;
    }
    return nullptr;
}

}  // namespace

std::unique_ptr<Layout> compute_layout(Node* doc, float viewport_width,
                                       const std::string& base_url) {
    // Gather document styles (inline <style> content only; no network yet).
    std::string css;
    std::vector<Node*> todo{doc};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->tag == "style") {
            for (auto& c : n->children) {
                if (c->type == NodeType::Text) css += c->text;
            }
            css += "\n";
        }
        for (auto& c : n->children) todo.push_back(c.get());
    }
    // Always run the cascade: it also installs the user-agent defaults that make
    // an unstyled document look like a browser's rendering.
    apply_cascade(doc, StyleSheet::parse(css));

    auto layout = std::make_unique<Layout>();
    layout->base_url = base_url;
    // Start at <html> so the body's 8px UA margin becomes a real offset; fall
    // back to <body> (or the document) for fragments without an <html> root.
    const Node* root_node = find_first(doc, "html");
    if (!root_node) root_node = find_first(doc, "body");
    if (!root_node) root_node = doc;

    layout->root = make_box(*layout, root_node);
    collapse_through(layout->root);
    layout_block(layout->root, 0, 0, viewport_width);
    return layout;
}

}  // namespace nordwind
