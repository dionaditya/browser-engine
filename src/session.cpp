#include "session.h"

#include "js.h"
#include "image.h"
#include "page.h"
#include "paint.h"
#include "selection.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>

namespace nordwind {

// The scrollable extent of the document. `root->height` is NOT it: Wikipedia's
// `html{height:100%}` pins the root box to the viewport while the article runs
// to 5,504 px, so clamping to root->height made max scroll 0 — the page could
// not scroll in the live view at all. `content_height` is the extent layout
// published for the whole document.
static float doc_extent(const Layout& l) {
    return std::max(l.root ? l.root->height : 0.0f, l.content_height);
}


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
    if (!load_shell(url_in, w, h)) return false;
    run_pending_scripts();
    return layout && layout->root != nullptr;
}

bool Session::load_shell(const std::string& url_in, int w, int h) {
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
    clear_css_cache();
    doc = parse_html(page.html).release();
    if (!doc) return false;
    const std::string css_text = collect_css(doc, base_url);
    sheet = std::make_shared<StyleSheet>(StyleSheet::parse(css_text));
    load_font_faces(sheet->font_faces, base_url);
    apply_cascade(doc, *sheet);
    set_reflow_hook([this] {
        apply_cascade_incremental(doc, *sheet);
        auto l = compute_layout(doc, static_cast<float>(width), base_url);
        if (l && l->root) {
            note_page_height(std::max(l->root->height, l->content_height));
            layout = std::move(l);
        }
    });
    prefetch_images(collect_image_urls(doc, base_url));
    mark_layout_dirty();
    // Present a styled frame first: scripts are the multi-second part.
    relayout();
    scripts_pending = true;
    return true;
}

bool Session::run_pending_scripts() {
    if (!scripts_pending || !doc || !sheet) return false;
    scripts_pending = false;
    const JsReport js = run_scripts(doc, base_url);
    std::printf("nordwind: live %s: js %d/%d scripts (%d failed)\n", url.c_str(),
                js.scripts_run, js.scripts_seen, js.scripts_failed);
    if (!js.first_error.empty()) std::printf("nordwind: js: %s\n", js.first_error.c_str());
    read_title();
    return relayout();
}

bool Session::relayout() {
    ++layout_epoch;
    frame_valid = false;
    apply_cascade_incremental(doc, *sheet);
    auto l = compute_layout(doc, static_cast<float>(width), base_url);
    if (!l || !l->root) return false;
    note_page_height(std::max(l->root->height, l->content_height));
    layout = std::move(l);
    dirty = true;
    return true;
}

// A window resize is a re-flow, not a rescale: media queries and percentages
// only fire if the page is laid out again at the new width.
void Session::resize(int w, int h) {
    if (w < 1 || h < 1 || (w == width && h == height)) return;
    frame_valid = false;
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
    // The live view paints through the same RGBA path as the native window, so a
    // wheel notch can blit the previous frame instead of repainting the page and
    // every frame is encoded once, straight from the pixels.
    if (!render_rgba()) return false;
    if (frame_rgba.empty()) return false;
    int level = 3;
    if (const char* lv = std::getenv("NW_PNG_LEVEL")) level = std::atoi(lv);
    if (!png_encode_bgra(frame_rgba.data(), frame_stride, frame_w, frame_h, frame_png, level))
        return false;
    dirty = false;
    return true;
}

namespace {
// Bands a scrolled frame has to repaint in full besides the exposed strip: the
// viewport-anchored things (sticky headers, fixed bars) moved relative to the
// pixels we just shifted, and a modal sits in the top layer. Chromium puts those
// on their own composited layers for exactly this reason.
struct Bands {
    float y0 = 1e9f, y1 = -1e9f;
    bool any = false;
    void add(float a, float b) {
        if (a < y0) y0 = a;
        if (b > y1) y1 = b;
        any = true;
    }
};

void collect_anchored(const Box* b, Bands& bands, bool& modal, float extra) {
    if (!b) return;
    if (b->node && b->node->type == NodeType::Element && b->node->get_attr("data-nw-modal") == "1")
        modal = true;
    if (b->style.position == "sticky" || b->style.position == "fixed")
        bands.add(b->y - extra - 8, b->y + b->height + 8);
    for (const Box* c : b->children) collect_anchored(c, bands, modal, extra);
}
}  // namespace

bool Session::render_rgba() {
    if (!layout || !layout->root) return false;
    const int page_css_height = static_cast<int>(std::ceil(layout->root->height));
    const float max_scroll = std::max(0.0f, doc_extent(*layout) - height);
    scroll_y = std::min(std::max(0.0f, scroll_y), max_scroll);
    if (doc) doc->scroll_y = scroll_y;
    const int view_h = std::max(1, std::min(height, page_css_height > 0 ? page_css_height : height));
    const int device = std::max(1, static_cast<int>(std::lround(scale)));
    const float dy = scroll_y - frame_scroll;

    // Scroll fast path. Everything it needs is that the pixels in frame_rgba are
    // a full paint of this exact layout at this exact size and scale: then moving
    // the offset is a row shift plus the exposed band, not a repaint of the page
    // (~500ms at 2x on getbootstrap, which is why scrolling crawled).
    bool can_blit = frame_valid && frame_epoch == layout_epoch && frame_device == device &&
                    frame_w == width && frame_h == view_h && frame_stride > 0 &&
                    std::fabs(dy) > 0.4f && std::fabs(dy) < view_h - 1 &&
                    (doc == nullptr || doc->get_attr("data-nw-selection").empty()) &&
                    // Opt-in (NW_SCROLL_BLIT=1). Shifting the frame is 3-4x
                    // cheaper, but on samples/layout-rich.html a blitted frame is
                    // NOT pixel-identical to a full repaint (glyph edges composite
                    // twice across the whole viewport), and a scroll that drifts
                    // from the correct picture every notch is worse than a slow
                    // one. Keep the full repaint until the band painting is fixed.
                    std::getenv("NW_SCROLL_BLIT") != nullptr &&
                    std::getenv("NW_NO_SCROLL_BLIT") == nullptr &&
                    frame_rgba.size() >= static_cast<size_t>(frame_stride) * view_h * device;
    // ---- whole-page layer ------------------------------------------------
    // Paint the page once at this width/scale, then a scroll is a memcpy of the
    // slice that came into view. Exact by construction: same painter, same
    // pixels. Viewport-anchored content (fixed/sticky), selections and pages
    // taller than the memory cap fall back to the general path.
    const bool page_cache_allowed = std::getenv("NW_NO_PAGE_CACHE") == nullptr;
    const bool anchors_possible = true;
    if (page_cache_allowed && std::fabs(dy) > 0.4f && anchors_possible &&
        (doc == nullptr || doc->get_attr("data-nw-selection").empty())) {
        bool modal = false;
        Bands anchored;
        collect_anchored(layout->root, anchored, modal, std::fabs(dy));
        if (!anchored.any && !modal) {
            const int page_css = std::min(page_css_height, 20000);
            const unsigned long long row_bytes =
                static_cast<unsigned long long>(width) * device * 4ull;
            // Keep the layer small: a 72k-px Wikipedia article at 96 MB was the
            // single largest allocation in the process. Three viewports covers
            // normal scrolling; longer jumps fall back to a repaint.
            const unsigned long long cap_rows =
                std::min<unsigned long long>((48ull << 20) / std::max(1ull, row_bytes),
                                             static_cast<unsigned long long>(view_h) * 3ull);
            const int cap_css = static_cast<int>(cap_rows / static_cast<unsigned long long>(device));
            const int want_h = std::min(page_css, cap_css);
            const bool stale = !layer_valid || layer_epoch != layout_epoch ||
                               layer_device != device || layer_w != width || layer_h != want_h;
            if (stale && want_h >= view_h) {
                if (paint_to_rgba_buffer(*layout, layer_rgba, layer_stride, width, want_h, "#ffffff",
                                         0.0f, 1.0f, device)) {
                    layer_h = want_h;
                    layer_w = width;
                    layer_device = device;
                    layer_epoch = layout_epoch;
                    layer_valid = true;
                } else {
                    layer_valid = false;
                }
            }
            const int top_rows = static_cast<int>(std::lround(scroll_y)) * device;
            const int view_rows = view_h * device;
            if (layer_valid && top_rows >= 0 && top_rows + view_rows <= layer_h * device &&
                frame_rgba.size() >= static_cast<size_t>(frame_stride) * view_rows) {
                for (int r = 0; r < view_rows; ++r)
                    std::memcpy(frame_rgba.data() + static_cast<long>(r) * frame_stride,
                                layer_rgba.data() + static_cast<long>(top_rows + r) * layer_stride,
                                static_cast<size_t>(row_bytes));
                paint_chrome_into(frame_rgba, frame_stride, width, view_h, *layout, scroll_y, device);
                frame_scroll = scroll_y;
                dirty = false;
                return true;
            }
        }
    }
    Bands bands;
    if (can_blit) {
        bool modal = false;
        collect_anchored(layout->root, bands, modal, std::fabs(dy));
        if (modal) can_blit = false;   // the top layer is viewport-anchored too
    }

    if (can_blit) {
        scroll_buffer(frame_rgba, frame_stride, width, view_h, device,
                      static_cast<int>(std::lround(dy)) * device);
        // Exposed band, in page coordinates (the band paint clips in surface space).
        if (dy > 0)
            paint_rows_into(frame_rgba, frame_stride, width, view_h, *layout, "#ffffff", scroll_y,
                            scale, device, scroll_y + static_cast<float>(view_h) - dy - 4,
                            scroll_y + static_cast<float>(view_h) + 4);
        else
            paint_rows_into(frame_rgba, frame_stride, width, view_h, *layout, "#ffffff", scroll_y,
                            scale, device, scroll_y - 4, scroll_y + (-dy) + 4);
        if (bands.any)
            paint_rows_into(frame_rgba, frame_stride, width, view_h, *layout, "#ffffff", scroll_y,
                            scale, device, bands.y0, bands.y1);
        paint_chrome_into(frame_rgba, frame_stride, width, view_h, *layout, scroll_y, device);
        frame_scroll = scroll_y;
        dirty = false;
        return true;
    }

    frame_w = width;
    frame_h = view_h;
    int stride = 0;
    if (!paint_to_rgba_buffer(*layout, frame_rgba, stride, width, frame_h, "#ffffff",
                              scroll_y, 1.0f, device))
        return false;
    frame_stride = stride;
    frame_scroll = scroll_y;
    frame_device = device;
    frame_epoch = layout_epoch;
    frame_valid = true;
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
            const float maxs = std::max(0.0f, doc_extent(*layout) - height);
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
        const float maxs = std::max(0.0f, doc_extent(*layout) - height);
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
