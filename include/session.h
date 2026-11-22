#pragma once
#include "css.h"
#include "layout.h"

#include <memory>
#include <string>
#include <vector>

namespace nordwind {

// A live page session: load once, keep the JS engine and the box tree alive, and
// re-render whenever input or a timer changed something. This is the difference
// between "render a page to a file" and "a browser tab".
//
// It is shared by the HTTP live view (server.cpp) and the native macOS window
// (macos_window.mm via host.cpp), so both hosts behave identically: a click on
// the native window takes the same path as a click posted to /event.
struct Session {
    Node* doc = nullptr;
    std::string base_url;
    std::shared_ptr<StyleSheet> sheet;
    std::unique_ptr<Layout> layout;
    int width = 1024;              // CSS px (the layout viewport)
    int height = 768;              // CSS px viewport height (vh, sticky, scroll)
    float scroll_y = 0;
    float clock = 0;
    bool dirty = true;             // needs a repaint
    std::string frame_png;         // last encoded frame (HTTP live view)
    std::vector<unsigned char> frame_rgba;   // last raw frame (native window)
    int frame_w = 0, frame_h = 0;  // frame size in CSS px
    int frame_stride = 0;          // bytes per row of frame_rgba
    float scale = 1.0f;            // device pixels per CSS px (Retina)
    std::string title, url;
    bool scroll_only = false;      // the last input was a scroll (no DOM change)
    // True when the page had no queued work after the last frame and no input
    // has run since. A page with nothing scheduled cannot schedule anything
    // without an event, so tick() can skip the (expensive) pending query
    // instead of paying for a guest eval 30 times a second.
    bool js_idle = false;
    // Scroll fast path: which layout/scroll/device the pixels in frame_rgba
    // belong to. A scroll that only moves the offset shifts those pixels and
    // repaints the band that came into view, instead of repainting the page.
    unsigned long long layout_epoch = 0;   // bumped by every re-layout
    unsigned long long frame_epoch = 0;
    float frame_scroll = 0;
    int frame_device = 1;
    bool frame_valid = false;
    // Whole-page layer. Scrolling then copies a slice instead of repainting the
    // viewport: exact by construction (same painter, same pixels) and ~2 ms per
    // notch instead of 130 ms at 1x / 500 ms at 2x.
    std::vector<unsigned char> layer_rgba;
    int layer_stride = 0, layer_h = 0, layer_w = 0, layer_device = 1;
    unsigned long long layer_epoch = 0;
    bool layer_valid = false;
    bool scripts_pending = false;

    void read_title();
    bool load(const std::string& url_in, int w, int h);
    // Progressive load: fetch/parse/cascade/layout only, so a host can present a
    // styled frame before page scripts run (they are what take seconds).
    bool load_shell(const std::string& url_in, int w, int h);
    bool has_pending_scripts() const { return scripts_pending; }
    // Runs the deferred scripts and re-lays out. Returns true when a frame
    // changed and the host should repaint.
    bool run_pending_scripts();
    bool relayout();
    void resize(int w, int h);
    // One frame of page time: timers/rAF run, and the cascade/layout re-run if
    // the DOM changed. Idle pages cost nothing.
    bool tick(float ms);
    // One viewport-sized PNG frame, scrolled to `scroll_y`.
    bool render();
    // The same frame as raw premultiplied ARGB32 (BGRA byte order on
    // little-endian), tightly packed at `width * scale` pixels wide.
    bool render_rgba();
    // Anything input changed: deliver the effects, re-lay out only if needed.
    void after_input();
    bool scroll_moved();
    void set_scroll(float y);
};

}  // namespace nordwind
