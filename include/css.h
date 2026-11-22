#pragma once
#include "dom.h"
#include <functional>
#include <map>
#include <unordered_map>
#include <string>
#include <vector>

namespace nordwind {

struct Node;

struct Declaration {
    std::string name;
    std::string value;
    bool important = false;
};

struct ComplexSelector {
    std::string text;
    int specificity = 0;
    bool matches(const Node* n) const;
};

struct Rule {
    std::vector<ComplexSelector> selectors;
    std::vector<Declaration> decls;
    // Prelude of the enclosing conditional group rule ("" = unconditional).
    // @media keeps its query, @supports its condition; both may be present.
    std::string media;
    std::string supports;
    // @container prelude ("" = not inside a container query).
    std::string container;
    // Cascade layer this rule was written in (-1 = unlayered, which wins over
    // every layer). The index is the layer's position in StyleSheet::layers.
    int layer = -1;
    size_t order = 0;        // document order, for the cascade
};

// One @keyframes block: named steps keyed by their offset selector ("0%",
// "from", "50%, 100%").
struct KeyframeStep {
    std::string selector;
    std::vector<Declaration> decls;
};

struct KeyframeBlock {
    std::string name;
    std::vector<KeyframeStep> steps;
};

// One @font-face rule. `src` keeps the raw descriptor so the loader can pick
// the first url() and the format hint.
struct FontFace {
    std::string family;
    std::string src;
    std::string weight = "normal";
    std::string style = "normal";
};

struct StyleSheet {
    // Monotonic identity of this rule set. A sheet is reassigned in place
    // (`*sheet_ptr = StyleSheet::parse(...)` after scripts run), so its address
    // alone cannot key a cache whose entries hold pointers into `rules`.
    unsigned long long generation = 0;
    std::vector<Rule> rules;
    // Layer order as declared (first mention wins): `@layer a, b;` registers
    // both before any rule inside them is seen.
    std::vector<std::string> layers;
    std::vector<FontFace> font_faces;
    std::vector<KeyframeBlock> keyframes;
    static StyleSheet parse(const std::string& css);
    int layer_index(const std::string& name);
};

int selector_specificity(const std::string& selector);

// ---- selector dependency metadata (NEA-V2 phase A) -----------------------
// What a selector reads from the tree, compiled once per selector text and
// cached. Flags are a conservative superset: they say "this selector may depend
// on X", never "it does not". Bit values are part of the API for tests.
// Bit values, part of the public contract so callers (and tests) never invent
// their own numbering.
enum SelectorDependency : std::uint32_t {
    kSelDepOwnId = 1u << 0,
    kSelDepOwnClass = 1u << 1,
    kSelDepOwnAttribute = 1u << 2,
    kSelDepOwnState = 1u << 3,
    kSelDepAncestor = 1u << 4,
    kSelDepPreviousSibling = 1u << 6,
    kSelDepNextSibling = 1u << 7,
    kSelDepStructural = 1u << 8,
    kSelDepHas = 1u << 9,
    kSelDepDynamic = 1u << 11,
    kSelDepNthChild = 1u << 12,
};

std::uint32_t selector_dependency_flags(const std::string& selector);
bool selector_depends_on_ancestor_class(const std::string& selector, const std::string& cls);

// ---- values ---------------------------------------------------------------

// A CSS length reduced to a linear expression: px + percent * containing block,
// plus fr (grid) and auto. calc() sums are folded into px/percent when the
// terms allow it.
struct Length {
    float px = 0;
    float percent = 0;
    bool has_percent = false;
    bool fr = false;
    float fr_value = 1;
    bool is_auto = false;
    bool valid = false;
};

// Parses "12px", "1.5rem", "50%", "auto", "0", "calc(100% - 2rem)",
// "min(...)"/"max(...)" (first argument wins), "clamp(a,b,c)" (b).
Length parse_length(const std::string& value, float font_size = 16.0f,
                    float root_font = 16.0f);

inline float length_px(const Length& l, float basis, float fallback = 0.0f) {
    if (!l.valid || l.is_auto) return fallback;
    return l.px + (l.has_percent ? l.percent * basis / 100.0f : 0.0f);
}

struct MediaEnv {
    float width = 1280.0f;
    float height = 720.0f;
};

// True when `query` (an @media prelude or a matchMedia argument) matches the
// environment. Unknown features evaluate false, `not` negates, `,` is a union.
bool media_matches(const std::string& query, const MediaEnv& env);
// Same for @supports conditions; the engine implements the properties it knows.
bool supports_matches(const std::string& condition);

// ---- computed style -------------------------------------------------------

struct ComputedStyle {
    std::string color = "black";
    std::string background = "transparent";
    std::string background_image;      // "" for none
    std::string backdrop_filter;       // e.g. "blur(8px)" from ::after rules
    std::string font_size = "16px";    // always resolved to px by the cascade
    std::string font_family = "serif";
    std::string font_weight = "normal";
    std::string font_style = "normal";
    std::string line_height = "normal";
    std::string display = "block";
    std::string text_align = "left";
    std::string text_decoration = "none";
    std::string text_transform = "none";
    std::string white_space = "normal";
    std::string text_wrap = "wrap";        // wrap | nowrap | balance | pretty
    std::string letter_spacing = "normal";
    std::string flex_direction = "row";
    std::string flex_wrap = "nowrap";
    std::string justify_content = "flex-start";
    std::string align_items = "stretch";
    std::string justify_items = "normal";
    std::string align_content = "normal";   // grid rows: normal/stretch/center/end/start
    std::string align_self = "auto";
    std::string flex_grow = "0";
    std::string flex_shrink = "1";
    std::string flex_basis = "auto";
    std::string row_gap = "0";
    std::string column_gap = "0";
    std::string grid_template_columns = "none";
    std::string grid_template_areas;      // raw `"a b" "c d"` value
    std::string grid_area = "auto";       // this item's named area
    std::string grid_template_rows = "none";
    std::string grid_auto_flow = "row";
    std::string grid_column = "auto";
    std::string order = "0";
    std::string box_sizing = "content-box";
    std::string width = "auto";
    std::string height = "auto";
    std::string min_width = "0";
    std::string max_width = "none";
    std::string min_height = "0";
    std::string max_height = "none";
    std::string position = "static";
    std::string top = "auto", right = "auto", bottom = "auto", left = "auto";
    std::string z_index = "auto";
    std::string opacity = "1";
    std::string overflow = "visible";
    std::string border_style = "solid";
    std::string border_width = "0";
    std::string border_color = "currentColor";
    std::string border_top_width = "0", border_right_width = "0";
    std::string border_bottom_width = "0", border_left_width = "0";
    std::string border_top_color = "currentColor", border_right_color = "currentColor";
    std::string border_bottom_color = "currentColor", border_left_color = "currentColor";
    std::string border_radius = "0";
    std::string margin_top = "0", margin_bottom = "0";
    std::string margin_left = "0", margin_right = "0";
    std::string padding_top = "0", padding_bottom = "0";
    std::string padding_left = "0", padding_right = "0";
    std::string vertical_align = "baseline";
    std::string visibility = "visible";
    std::string cursor;
    // ---- modern box/effect properties -------------------------------------
    std::string transform = "none";        // translate()/scale()/rotate()/matrix()
    std::string transform_origin = "50% 50%";
    std::string box_shadow = "none";       // offset-x offset-y blur spread colour
    std::string aspect_ratio = "auto";     // "16 / 9" or "1.5"
    std::string object_fit = "fill";       // fill|contain|cover|none|scale-down
    std::string object_position = "50% 50%";
    std::string text_overflow = "clip";    // clip|ellipsis
    std::string overflow_x = "visible";    // split axes (paint clipping)
    std::string overflow_y = "visible";
    std::string clip_path = "none";
    std::string mask_image;   // url(...) for monochrome CSS icons
    std::string transition;                // parsed; a static render is the end state
    std::string animation;                 // name duration ... (frozen at --anim-time)
    std::string container_type = "normal"; // normal|inline-size|size
    std::string container_name = "none";
    std::string content;                   // ::before/::after generated content
};

// Applies `sheet` to `doc`: resolves the cascade (specificity, document order,
// !important, conditional groups, custom properties/inheritance) and leaves the
// winning specified values in Node::computed_style. `viewport_width` drives
// media queries and vw units.
void apply_cascade(Node* doc, const StyleSheet& sheet, float viewport_width = 1280.0f);

// Re-cascades one subtree. `root`'s ancestors must already carry computed styles
// (any cascade run does that): their inherited values and custom properties are
// read from the tree, so `var(--bs-*)` chains below the root still resolve.
// The root may be an element or the document; a document root is a full cascade.
void apply_cascade_subtree(Node* root, const StyleSheet& sheet, float viewport_width = 1280.0f);

// Re-cascade after DOM mutations: consumes take_dirty_nodes() (from js.h) and
// re-cascades only the recorded subtrees, dropping roots that a recorded
// ancestor already covers and roots that were removed from the document. Falls
// back to a full apply_cascade() when nothing was recorded (so callers can use
// it wherever a style may have changed) or when the set is too large to be a
// win.
void apply_cascade_incremental(Node* doc, const StyleSheet& sheet,
                               float viewport_width = 1280.0f);

ComputedStyle style_of(const Node* n);

// Resolves one specified value (var()/calc() left as text by the cascade)
// against a node's custom properties. Public for tests.
std::string resolve_value(const std::string& value,
                          const std::unordered_map<std::string, std::string>& custom_props,
                          int depth = 0);

// Generic var() substitution: `lookup` returns false when a property is not
// defined for the element (the fallback, if any, is then used).
using VarLookup = std::function<bool(const std::string&, std::string&)>;
std::string resolve_vars(const std::string& value, const VarLookup& lookup, int depth = 0);


// Synthetic pointer state for :hover/:focus matching (`--hover`, `--click`).
void set_hover_node(const Node* n);
const Node* hover_node();

}  // namespace nordwind
