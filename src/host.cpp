// The native-host bridge: one opaque handle over the same Session the HTTP live
// view uses. Everything here is deliberately plain C++ so it builds (and is
// tested) on Linux; only macos_window.mm needs AppKit.
#include "host.h"

#include "css.h"
#include "cursor.h"
#include "js.h"
#include "layout.h"
#include "page.h"
#include "selection.h"
#include "session.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>

namespace nordwind {

struct NativeView {
    std::unique_ptr<Session> s;
    std::string error;
    float device = 1.0f;
    const Node* hover = nullptr;   // last hovered node: mousemove repaints only on change
    // Hash of the frame that was last handed to the host. A window that swaps in
    // a new image for every tick that ran *some* script flickers on a page whose
    // timers never change a pixel; the hash is what makes "nothing moved" a
    // no-op (Chromium calls the same idea damage: no damage, no frame).
    unsigned long long frame_hash = 0;
    bool has_hash = false;
};

namespace {

Session* S(NativeView* v) { return v ? v->s.get() : nullptr; }
const Session* S(const NativeView* v) { return v ? v->s.get() : nullptr; }

// FNV-1a over the painted buffer, 8 bytes at a time: ~1 ms for a 2560x1800
// Retina frame, and it only ever has to *disagree* when a pixel changed.
unsigned long long hash_frame(const Session& s) {
    const unsigned char* p = s.frame_rgba.data();
    const size_t n = s.frame_rgba.size();
    unsigned long long h = 1469598103934665603ull;
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
        unsigned long long w = 0;
        std::memcpy(&w, p + i, 8);
        h = (h ^ w) * 1099511628211ull;
    }
    for (; i < n; ++i) h = (h ^ p[i]) * 1099511628211ull;
    return h;
}

// Repaint now: the host holds no queue, so the frame is always the effect of the
// event that just happened. Returns false when the new frame is byte-identical
// to the one already on screen — the caller must not swap its image for that.
bool repaint(NativeView* v) {
    Session* s = S(v);
    if (!s) return false;
    s->scale = v->device;
    if (!s->render_rgba()) return false;
    const unsigned long long h = hash_frame(*s);
    const bool changed = !v->has_hash || h != v->frame_hash;
    v->frame_hash = h;
    v->has_hash = true;
    return changed;
}

bool input_done(NativeView* v) {
    Session* s = S(v);
    if (!s) return false;
    s->after_input();
    return repaint(v);
}

// An http(s) URL, or a local file that exists. Anything else (mailto:, tel:,
// javascript:) is left alone — this engine has no scheme handlers.
bool loadable(const std::string& url) {
    if (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0) return true;
    if (url.find("://") != std::string::npos) return false;
    FILE* f = std::fopen(url.c_str(), "rb");
    if (!f) return false;
    std::fclose(f);
    return true;
}

}  // namespace

NativeView* view_open_lazy(const std::string& url, int width, int height) {
    auto v = std::make_unique<NativeView>();
    v->s = std::make_unique<Session>();
    if (!v->s->load_shell(url, width, height)) {
        v->error = "cannot load " + url;
    }
    repaint(v.get());   // styled shell, before page scripts
    return v.release();
}

bool view_has_pending_scripts(const NativeView* v) {
    const Session* s = S(v);
    return s && s->has_pending_scripts();
}

NativeView* view_open(const std::string& url, int width, int height) {
    auto v = std::make_unique<NativeView>();
    v->s = std::make_unique<Session>();
    if (!v->s->load(url, width, height)) {
        v->error = "cannot load " + url;
        // Keep the handle usable: a blank page beats a null dereference in a GUI.
    }
    repaint(v.get());   // the first frame, so a host can draw immediately
    return v.release();
}

void view_close(NativeView* v) { delete v; }

const std::string& view_error(const NativeView* v) {
    static const std::string empty;
    return v ? v->error : empty;
}

const std::string& view_url(const NativeView* v) {
    static const std::string empty;
    const Session* s = S(v);
    return s ? s->url : empty;
}

const std::string& view_title(const NativeView* v) {
    static const std::string empty;
    const Session* s = S(v);
    return s ? s->title : empty;
}

void view_reload(NativeView* v, const std::string& url) {
    Session* s = S(v);
    if (!s) return;
    const int w = s->width, h = s->height;
    const std::string target = url;   // `url` may alias the session being replaced
    js_shutdown();
    auto fresh = std::make_unique<Session>();
    v->error.clear();
    if (!fresh->load(target, w, h)) v->error = "cannot load " + target;
    fresh->scale = v->device;
    v->s = std::move(fresh);
    v->hover = nullptr;
    repaint(v);
}

void view_size(const NativeView* v, int* width, int* height) {
    const Session* s = S(v);
    if (width) *width = s ? s->width : 0;
    if (height) *height = s ? s->height : 0;
}

void view_resize(NativeView* v, int width, int height) {
    Session* s = S(v);
    if (!s || width < 1 || height < 1) return;
    s->resize(width, height);
    repaint(v);
}

void view_set_scale(NativeView* v, float scale) {
    if (!v) return;
    v->device = scale < 0.5f ? 0.5f : (scale > 4.0f ? 4.0f : scale);
    if (Session* s = S(v)) s->scale = v->device;
}

bool view_tick(NativeView* v, float ms) {
    Session* s = S(v);
    if (!s) return false;
    // Deferred page scripts (progressive load) run on the first tick, so the
    // host has already presented the styled shell.
    if (s->has_pending_scripts()) {
        s->run_pending_scripts();
        return repaint(v);
    }
    const bool ran = s->tick(ms);
    if (!ran && !s->dirty) return false;
    return repaint(v);
}

bool view_render(NativeView* v) { return repaint(v); }

const unsigned char* view_pixels(const NativeView* v, int* pixels_w, int* pixels_h, int* stride) {
    const Session* s = S(v);
    if (!s || s->frame_rgba.empty()) return nullptr;
    const int d = static_cast<int>(std::lround(v->device));
    if (pixels_w) *pixels_w = s->frame_w * std::max(1, d);
    if (pixels_h) *pixels_h = s->frame_h * std::max(1, d);
    if (stride) *stride = s->frame_stride;
    return s->frame_rgba.data();
}

void view_frame_size(const NativeView* v, int* css_w, int* css_h) {
    const Session* s = S(v);
    if (css_w) *css_w = s ? s->frame_w : 0;
    if (css_h) *css_h = s ? s->frame_h : 0;
}

bool view_click(NativeView* v, float x, float y) {
    Session* s = S(v);
    if (!s || !s->layout || !s->layout->root) return false;
    if (const Box* hit = box_at_modal(s->layout->root, x, y, s->scroll_y)) {
        if (hit->node) {
            Node* target = const_cast<Node*>(hit->node);
            set_hover_node(target);
            js_dispatch(target, "mousemove", x, y);
            // The press/move/release sequence plus the activation behavior live
            // in the shim (see __nw_click): a host cannot see whether a handler
            // called preventDefault, and a browser only navigates/toggles when
            // it did not.
            js_click(target, x, y);
            const std::string nav = s->doc ? s->doc->get_attr("data-nw-nav") : std::string();
            if (!nav.empty()) {
                // Clear it on the outgoing document so a chain of redirects on
                // the same session cannot re-trigger the same link.
                s->doc->set_attr("data-nw-nav", "");
                std::string url = nav;
                if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0)
                    url = url_join(s->base_url, nav);
                if (loadable(url)) {
                    view_reload(v, url);
                    Session* now = S(v);
                    return now && !now->frame_rgba.empty();
                }
            }
        }
    }
    return input_done(v);
}

bool view_move(NativeView* v, float x, float y) {
    Session* s = S(v);
    if (!s || !s->layout || !s->layout->root) return false;
    const Box* hit = box_at_modal(s->layout->root, x, y, s->scroll_y);
    const Node* target = hit ? hit->node : nullptr;
    // Hover only repaints when the target really changed: a mousemove on a page
    // with :hover rules would otherwise repaint on every pixel of movement.
    if (target == v->hover) return false;
    v->hover = target;
    if (target) {
        Node* mutable_target = const_cast<Node*>(target);
        set_hover_node(mutable_target);
        js_dispatch(mutable_target, "mousemove", x, y);
    } else {
        set_hover_node(nullptr);
    }
    return input_done(v);
}

bool view_drag(NativeView* v, float x1, float y1, float x2, float y2) {
    Session* s = S(v);
    if (!s || !s->layout) return false;
    set_selection_points(x1, y1 + s->scroll_y, x2, y2 + s->scroll_y);
    publish_selection(s->doc, *s->layout);
    s->dirty = true;
    return input_done(v);
}

// Pointer shape under (x, y). Resolved fresh on every move: the answer depends
// on the box under the cursor, not on what was hovered last, and a page that
// changes the DOM under the pointer must not leave a stale hand.
int view_cursor(const NativeView* v, float x, float y) {
    const Session* s = S(v);
    if (!s || !s->layout) return kCursorDefault;
    return cursor_at(*s->layout, x, y, s->scroll_y);
}

bool view_scroll(NativeView* v, float dy) {
    Session* s = S(v);
    if (!s) return false;
    s->set_scroll(s->scroll_y + dy);
    return input_done(v);
}

bool view_scroll_to(NativeView* v, float y) {
    Session* s = S(v);
    if (!s) return false;
    s->set_scroll(y);
    return input_done(v);
}

bool view_key(NativeView* v, const std::string& key, int mods) {
    Session* s = S(v);
    if (!s) return false;
    js_key(key, key, mods);
    return input_done(v);
}

bool view_type(NativeView* v, const std::string& text) {
    Session* s = S(v);
    if (!s) return false;
    js_type_text(text);
    return input_done(v);
}

bool view_focus(NativeView* v, const std::string& selector) {
    Session* s = S(v);
    if (!s) return false;
    js_focus_selector(selector);
    return input_done(v);
}

std::string view_selection(const NativeView* v) {
    const Session* s = S(v);
    if (!s || !s->layout) return std::string();
    return selection_text(*s->layout);
}

float view_scroll_y(const NativeView* v) {
    const Session* s = S(v);
    return s ? s->scroll_y : 0.0f;
}

float view_document_height(const NativeView* v) {
    const Session* s = S(v);
    if (!s || !s->layout || !s->layout->root) return 0.0f;
    // The scrollable document, not the root box: `html{height:100%}` pins the
    // root to the viewport while the content runs on for thousands of pixels.
    return std::max(s->layout->root->height, s->layout->content_height);
}

float view_viewport_height(const NativeView* v) {
    const Session* s = S(v);
    return s ? static_cast<float>(s->height) : 0.0f;
}

}  // namespace nordwind
