#include "session.h"

#include "js.h"
#include "page.h"
#include "paint.h"
#include "selection.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <functional>

namespace nordwind {

void Session::read_title() {
    title.clear();
    std::function<void(const Node*)> walk = [&](const Node* n) {
        if (!title.empty()) return;
        if (n->type == NodeType::Element && n->tag == "title") {
            for (const auto& c : n->children)
                if (c->type == NodeType::Text) title += c->text;
            return;
        }
        for (const auto& c : n->children) walk(c.get());
    };
    if (doc) walk(doc);
}

bool Session::load(const std::string& url_in, int w, int h) {
    width = w;
    height = h;
    g_viewport_height = static_cast<float>(h);
    LoadedPage page = load_page(url_in);
    if (!page.error.empty()) {
        std::fprintf(stderr, "nordwind: %s\n", page.error.c_str());
        return false;
    }
    base_url = page.base_url;
    url = url_in;
    doc = parse_html(page.html).release();
    if (!doc) return false;
    const std::string css_text = collect_css(doc, base_url);
    sheet = std::make_shared<StyleSheet>(StyleSheet::parse(css_text));
    load_font_faces(sheet->font_faces, base_url);
    apply_cascade(doc, *sheet);
    set_reflow_hook([this] {
        apply_cascade_incremental(doc, *sheet);
        auto l = compute_layout(doc, static_cast<float>(width), base_url);
        if (l && l->root) layout = std::move(l);
    });
    mark_layout_dirty();
    const JsReport js = run_scripts(doc, base_url);
    std::printf("nordwind: live %s: js %d/%d scripts (%d failed)\n", url_in.c_str(),
                js.scripts_run, js.scripts_seen, js.scripts_failed);
    if (!js.first_error.empty()) std::printf("nordwind: js: %s\n", js.first_error.c_str());
    read_title();
    return relayout();
}

bool Session::relayout() {
    apply_cascade_incremental(doc, *sheet);
    auto l = compute_layout(doc, static_cast<float>(width), base_url);
    if (!l || !l->root) return false;
    layout = std::move(l);
    dirty = true;
    return true;
}

// A window resize is a re-flow, not a rescale: media queries and percentages
// only fire if the page is laid out again at the new width.
void Session::resize(int w, int h) {
    if (w < 1 || h < 1 || (w == width && h == height)) return;
    width = w;
    height = h;
    g_viewport_height = static_cast<float>(h);
    if (doc) relayout();
    dirty = true;
}

bool Session::tick(float ms) {
    if (!js_available()) return false;
    // A page with no queued work cannot queue any without an event, so an idle
    // session answers from the cache instead of asking the guest every frame
    // (a `js_pending()` call marshals a string into the wasm runtime and costs
    // ~11 ms — at the window's 30 Hz timer that was a third of a core spent on
    // an idle page, on the main thread, competing with input).
    if (js_idle) return false;
    if (js_pending() == 0) {
        js_idle = true;
        return false;
    }
    clock += ms;
    {
        const std::string secs = std::to_string(clock / 1000.0f);
        setenv("NW_ANIM_TIME", secs.c_str(), 1);
    }
    if (!js_frame(clock)) return false;
    if (layout_dirty()) {
        clear_layout_dirty();
        relayout();
    }
    return true;
}

bool Session::render() {
    if (!layout || !layout->root) return false;
    const int page_h = static_cast<int>(std::ceil(layout->root->height));
    const float max_scroll = std::max(0.0f, layout->root->height - height);
    scroll_y = std::min(std::max(0.0f, scroll_y), max_scroll);
    if (doc) doc->scroll_y = scroll_y;
    const int view_h = std::max(1, std::min(height, page_h > 0 ? page_h : height));
    frame_w = width;
    frame_h = view_h;
    if (!paint_to_png_buffer(*layout, frame_png, width, frame_h, "#ffffff", scroll_y, scale))
        return false;
    dirty = false;
    return true;
}

bool Session::render_rgba() {
    if (!layout || !layout->root) return false;
    const int page_h = static_cast<int>(std::ceil(layout->root->height));
    const float max_scroll = std::max(0.0f, layout->root->height - height);
    scroll_y = std::min(std::max(0.0f, scroll_y), max_scroll);
    if (doc) doc->scroll_y = scroll_y;
    const int view_h = std::max(1, std::min(height, page_h > 0 ? page_h : height));
    frame_w = width;
    frame_h = view_h;
    int stride = 0;
    const int device = std::max(1, static_cast<int>(std::lround(scale)));
    if (!paint_to_rgba_buffer(*layout, frame_rgba, stride, width, frame_h, "#ffffff",
                              scroll_y, 1.0f, device))
        return false;
    frame_stride = stride;
    dirty = false;
    return true;
}

void Session::set_scroll(float y) {
    scroll_y = y;
    scroll_only = true;
    if (doc) doc->scroll_y = y;
}

void Session::after_input() {
    js_idle = false;   // input may have queued timers/rAF: re-ask next tick
    if (scroll_only) {
        // Scrolling is a paint-time change: no scripts, no timers, no layout.
        if (layout && layout->root) {
            const float maxs = std::max(0.0f, layout->root->height - height);
            scroll_y = std::min(std::max(0.0f, scroll_y), maxs);
            if (doc) doc->scroll_y = scroll_y;
            update_scroll(layout->root, scroll_y);
            layout->scroll_y = scroll_y;
            dirty = true;
        }
        scroll_only = false;
        return;
    }
    js_run_microtasks();
    if (js_available() && js_pending() > 0) {
        clock += 16;
        js_frame(clock);
    }
    if (layout_dirty()) {
        clear_layout_dirty();
        relayout();
        scroll_only = false;
        return;
    }
    // A scroll changes no box's size, so it never needs a layout pass: move the
    // sticky boxes and repaint. This is the difference between ~1.2s and
    // ~15ms per wheel notch on a 4.6k-rule page.
    if (scroll_only && layout && layout->root) {
        const float maxs = std::max(0.0f, layout->root->height - height);
        scroll_y = std::min(std::max(0.0f, scroll_y), maxs);
        if (doc) doc->scroll_y = scroll_y;
        update_scroll(layout->root, scroll_y);
        layout->scroll_y = scroll_y;
        dirty = true;
    }
    scroll_only = false;
}

bool Session::scroll_moved() {
    const float want = std::min(std::max(0.0f, scroll_y),
                                std::max(0.0f, layout && layout->root ? layout->root->height - height : 0.0f));
    return std::fabs(want - layout->scroll_y) > 0.5f;
}

}  // namespace nordwind
