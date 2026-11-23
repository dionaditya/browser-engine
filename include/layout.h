#pragma once
#include "css.h"
#include "dom.h"
#include "text.h"

#include <memory>
#include <string>
#include <vector>

namespace nordwind {

struct TextBox {
    std::string text;
    float x = 0, y = 0;      // y = top of the line box
    float max_x = 0;          // right edge of previous content on the line
    float advance = 0;        // measured width of `text`
    float font_size = 16;
    float line_height = 19;
    bool bold = false;
    std::string color = "black";
    std::string family = "serif";
    // Glyphs are shaped once, at layout time, and painted from here. Shaping at
    // paint time meant HarfBuzz ran again for every text run on every frame
    // (~500ms per Retina frame on getbootstrap) and, worse, it shared the FT face
    // cairo rescales for the device — see Font::shape_face.
    std::vector<Glyph> glyphs;
};

enum class BoxKind { Block, Inline, Text, Anonymous };

struct Layout;

struct Box {
    BoxKind kind = BoxKind::Block;
    const Node* node = nullptr;
    ComputedStyle style;
    float x = 0, y = 0, width = 0, height = 0;
    float margin_top = 0, margin_bottom = 0;
    float margin_left = 0, margin_right = 0;
    float padding_top = 0, padding_bottom = 0;
    float padding_left = 0, padding_right = 0;
    float border_width = 0;             // max of the four sides (compat helper)
    std::string border_color;           // "" = none
    float border_top = 0, border_right = 0, border_bottom = 0, border_left = 0;
    std::string border_top_color, border_right_color;
    std::string border_bottom_color, border_left_color;
    float radius_tl = 0, radius_tr = 0, radius_br = 0, radius_bl = 0;
    float opacity = 1;
    std::string background;  // "" or "transparent" = nothing to paint
    std::string background_image;  // css gradient/url text ("" = none)
    float backdrop_blur = 0;       // px, from backdrop-filter: blur()
    std::string image_url;   // replaced content (<img>)
    // ::before/::after paint layer: Bootstrap's frosted navbar is
    // `.navbar:before{content:"";inset:0;background:color-mix(..80%,transparent);
    // backdrop-filter:blur(5px)}` — an empty generated box, so it never reaches
    // the text path. Its background/blur are carried here and painted over the
    // element's own background, under its content.
    std::string overlay_bg;
    std::string overlay_image;
    float overlay_blur = 0;
    // Geometry of the generated layer from its own declarations (position:absolute
    // + bottom/left/right/height). Without it a 1px keyline painted the whole
    // element, which is what turned Wikipedia's title bar into a grey band.
    float overlay_dx = 0, overlay_dy = 0;
    float overlay_w = -1, overlay_h = -1;
    bool overlay_bottom = false;
    float overlay_opacity = 1.0f;   // ::before/::after `opacity`
    int z_index = 0;
    // Scroll port: `overflow-y: scroll|auto` with a definite height. `scroll_y`
    // is the (clamped) offset the children are painted at; `content_h` is the
    // scrollable extent, `client_h` the visible part.
    bool scroll_port = false;
    float scroll_y = 0, scroll_x = 0;
    float content_h = 0, client_h = 0;
    // Offset the sticky pass applied to this box; scrolling again recomputes
    // from the un-shifted position, which is why it is kept per box.
    float sticky_dy = 0;
    // Nested document for an <iframe> (laid out at the frame's size and painted
    // clipped inside it).
    std::shared_ptr<Layout> frame;
    std::string frame_base;   // base URL for the framed document
    std::vector<Box*> children;
    std::vector<TextBox> textboxes;
};

struct Layout {
    Box* root = nullptr;
    std::string base_url;
    float viewport_width = 1280;
    float viewport_height = 720;
    // Document scroll offset this pass was built for (CLI --scroll, or a
    // script's window.scrollTo). Sticky boxes and the viewport scrollbar use it.
    float scroll_y = 0;
    // Extent of the in-flow content: the scrollable height of the document. It
    // can exceed root->height when the root is pinned to the viewport with
    // `height:100%` but the content overflows it (Vector 2022 on Wikipedia).
    float content_height = 0;
    std::vector<std::unique_ptr<Box>> storage;
    // Synthetic nodes for generated content (::before/::after text has no DOM
    // node of its own).
    std::vector<std::unique_ptr<Node>> synthetic;
    // CSS counters, incremented in document order while boxes are made.
    std::map<std::string, int> counters;

    Box* alloc() {
        storage.push_back(std::make_unique<Box>());
        return storage.back().get();
    }
    Node* alloc_node() {
        synthetic.push_back(std::make_unique<Node>());
        return synthetic.back().get();
    }
};

std::unique_ptr<Layout> compute_layout(Node* doc, float viewport_width,
                                       const std::string& base_url = "");

// Deepest box containing the point, searched in paint order (later siblings win),
// which is what `--click x,y` dispatches at.
// Layout instrumentation counters (only read by NW_DEBUG_LAYOUT_STATS).
extern long g_layout_calls, g_measure_hits, g_measure_misses, g_intrinsic_calls;
extern double g_t_emit, g_t_inline, g_t_collect, g_t_font, g_t_shape, g_t_measure, g_t_atom, g_t_split;
void clear_atom_layout_cache();

const Box* box_at(const Box* root, float x, float y, float scroll_y = 0);
// Hit test with modal semantics: while a modal dialog is open, a click on the
// backdrop belongs to the dialog, not to whatever sits underneath it (that is
// what makes "click outside to close" work).
const Box* box_at_modal(const Box* root, float x, float y, float scroll_y = 0);

// Re-runs only the sticky pass for a new document scroll offset. Scrolling does
// not change any box's size, so a full re-layout is wasted work: shifting the
// sticky subtrees and repainting is what a browser does.
void update_scroll(Box* root, float doc_scroll);

// Walks a finished box tree and copies each element's border box into its Node,
// which is what the JS shim reads for offsetWidth / getBoundingClientRect.
void publish_geometry(const Box* root);

// Length helpers shared by the layout passes.
float css_px(const std::string& value, float fallback);
// Percentage-aware length; `basis` is what 100% refers to.
float css_len(const std::string& value, float basis, float fallback);
extern float g_viewport_width;
extern std::string g_frame_base;   // base URL the current layout was made for
extern float g_viewport_height;
// Text measurement hook: crude estimate now, real HarfBuzz shaping in P5.
float measure_text_width(const std::string& text, float font_size, bool bold);
// Same, with a CSS font-family (generic families are mapped to DejaVu faces).
float measure_text_width_family(const std::string& text, float font_size, bool bold,
                                const std::string& family);

// Flows the inline content of an anonymous/block box into lines.
// Returns the total height consumed. Defined in layout_inline.cpp.
float layout_inline(Box& box, float x, float start_y, float width);
}
