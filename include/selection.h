#pragma once
#include "layout.h"

#include <string>
#include <vector>

typedef struct _cairo cairo_t;

namespace nordwind {

// A text selection is stored as two points in page coordinates (the same space
// the box tree uses), not as box/offset indices: layout is rebuilt whenever the
// DOM changes, and points stay meaningful across that.
struct Selection {
    bool active = false;
    float ax = 0, ay = 0;   // anchor (where the drag started)
    float bx = 0, by = 0;   // focus (where it ended)
};

void set_selection_points(float ax, float ay, float bx, float by);
void clear_selection();
const Selection& current_selection();

// Text under the selection, joined with newlines between lines — this is what
// window.getSelection().toString() returns.
std::string selection_text(const Layout& layout);

// Publishes the selected text onto the document node (attribute
// `data-nw-selection`), which is how the JS shim's getSelection().toString()
// reads it: the guest has no string channel of its own.
void publish_selection(Node* doc, const Layout& layout);

// Paints the selection highlight. Called after the page is painted, so the
// highlight sits over the glyphs (a browser paints it under them; over is the
// cheaper approximation and stays readable at low alpha).
void paint_selection(cairo_t* cr, const Layout& layout, float scroll_y, float scale);

}  // namespace nordwind
