// The native-host bridge (host.h): the path a macOS window drives. Tested here
// because it is plain C++ — if this passes, the only untested part of --window
// is AppKit itself.
//
// What it proves:
//   * open -> render gives pixels of the expected size, and they are not blank;
//   * a click dispatches into the page (a script-visible effect);
//   * a scroll moves the scroll offset, repaints different pixels, and clamps at
//     the document end instead of painting past it;
//   * a resize re-flows (the document height changes with the width);
//   * device scale 2 paints 2x the device pixels while layout stays in CSS px.
#include "host.h"
#include "paint.h"   // png_encode_bgra, for the NW_DUMP_BLIT frame dumps

#include <cstdio>
#include <string>
#include <cmath>

using namespace nordwind;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

#ifndef SAMPLE_DIR
#define SAMPLE_DIR "samples"
#endif

static bool all_white(const unsigned char* px, int w, int h, int stride) {
    for (int y = 0; y < h; ++y) {
        const unsigned char* row = px + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w; ++x) {
            const unsigned char* p = row + x * 4;
            if (p[0] != 255 || p[1] != 255 || p[2] != 255) return false;
        }
    }
    return true;
}

static unsigned long long checksum(const unsigned char* px, int w, int h, int stride) {
    unsigned long long h_ = 1469598103934665603ull;
    for (int y = 0; y < h; ++y) {
        const unsigned char* row = px + static_cast<size_t>(y) * stride;
        for (int x = 0; x < w * 4; ++x) h_ = (h_ ^ row[x]) * 1099511628211ull;
    }
    return h_;
}

int main() {
    const std::string url = std::string(SAMPLE_DIR) + "/layout-rich.html";

    NativeView* v = view_open(url, 800, 600);
    check(view_error(v).empty(), "page opens");
    if (!view_error(v).empty()) {
        std::printf("%s\n", view_error(v).c_str());
        return 1;
    }

    int w = 0, h = 0, stride = 0;
    const unsigned char* px = view_pixels(v, &w, &h, &stride);
    check(px != nullptr, "frame has pixels after open");
    check(w == 800 && h > 0, "frame is viewport width");
    check(stride == w * 4, "frame rows are tightly packed");
    check(px && !all_white(px, w, h, stride), "frame is not blank");

    const unsigned long long before = px ? checksum(px, w, h, stride) : 0;
    // An idle page must not repaint: the window's display link calls this every
    // frame, and a tick that reported work on a page with nothing queued is what
    // made the window repaint the same image forever.
    check(view_tick(v, 16.0f) == false, "an idle tick reports no work");
    check(view_tick(v, 16.0f) == false, "and stays idle on the next tick");
    check(view_render(v) == false, "re-rendering unchanged pixels reports no change");
    px = view_pixels(v, &w, &h, &stride);
    check(px && checksum(px, w, h, stride) == before, "the frame did not move");

    // Click in the middle of the page: the dispatch path must not crash and must
    // repaint (a hover/active state or a script handler changes pixels).
    const float cx = 400, cy = 200;
    view_click(v, cx, cy);
    px = view_pixels(v, &w, &h, &stride);
    check(px != nullptr, "frame survives a click");

    // Scrolling is the engine's own offset: it must move, repaint, and clamp.
    // A narrow viewport guarantees the sample overflows 600px, so there is
    // something to scroll.
    view_resize(v, 400, 600);
    const float doc_h = view_document_height(v);
    check(doc_h > 0, "document has a height");
    check(doc_h > view_viewport_height(v), "sample overflows the narrow viewport");
    px = view_pixels(v, &w, &h, &stride);
    const unsigned long long before_scroll = px ? checksum(px, w, h, stride) : 0;

    view_scroll(v, 200);
    const float s1 = view_scroll_y(v);
    check(s1 > 0.5f, "scroll moves the offset");
    view_scroll(v, 1e6f);   // far past the end
    const float s2 = view_scroll_y(v);
    const float max_scroll = doc_h > view_viewport_height(v) ? doc_h - view_viewport_height(v) : 0;
    check(s2 <= max_scroll + 1.0f, "scroll clamps at the document end");

    px = view_pixels(v, &w, &h, &stride);
    const unsigned long long after = px ? checksum(px, w, h, stride) : 0;
    check(px && before_scroll != after, "scrolling repaints different pixels");

    // A blitted scroll must be pixel-identical to a full repaint. Any difference
    // here is visible as text that thickens every notch, which is why the path
    // used to be opt-in.
    {
        setenv("NW_SCROLL_BLIT", "1", 1);
        NativeView* blitv = view_open(url, 400, 600);
        view_scroll(blitv, 240);
        int bw = 0, bh = 0, bs = 0;
        const unsigned char* bp = view_pixels(blitv, &bw, &bh, &bs);
        const std::vector<unsigned char> blit_frame(bp, bp + static_cast<size_t>(bs) * bh);

        setenv("NW_NO_SCROLL_BLIT", "1", 1);
        NativeView* fullv = view_open(url, 400, 600);
        view_scroll(fullv, 240);
        int fw = 0, fh = 0, fs = 0;
        const unsigned char* fpp = view_pixels(fullv, &fw, &fh, &fs);
        const std::vector<unsigned char> full_frame(fpp, fpp + static_cast<size_t>(fs) * fh);
        check(view_scroll_y(blitv) == view_scroll_y(fullv), "blit and full scroll land on the same offset");
        check(bw == fw && bh == fh, "blit and full frames have the same size");
        if (blit_frame != full_frame) {
            size_t diffs = 0, first = SIZE_MAX, last = 0, minx = SIZE_MAX, maxx = 0;
            for (size_t i = 0; i < blit_frame.size(); ++i) {
                if (blit_frame[i] == full_frame[i]) continue;
                ++diffs;
                const size_t y = (i / static_cast<size_t>(bs)) / 4;
                const size_t x = (i % static_cast<size_t>(bs)) / 4;
                first = std::min(first, y);
                last = std::max(last, y);
                minx = std::min(minx, x);
                maxx = std::max(maxx, x);
            }
            std::printf("BLITDIFF bytes=%zu rows=%zu..%zu cols=%zu..%zu\n", diffs, first, last, minx, maxx);
        }
        check(blit_frame == full_frame, "a blitted scroll is pixel-identical to a full repaint");
        unsetenv("NW_NO_SCROLL_BLIT");
        unsetenv("NW_SCROLL_BLIT");
        view_close(fullv);
        view_close(blitv);
    }

    // A resize is a re-flow: at half the width the page must get taller.
    view_scroll_to(v, 0);
    const float narrow_h = view_document_height(v);
    view_resize(v, 1200, 600);
    const float wide_h = view_document_height(v);
    check(narrow_h > wide_h, "narrower viewport makes the page taller");
    px = view_pixels(v, &w, &h, &stride);
    check(w == 1200, "frame follows the resize");

    // Retina: same layout, double the device pixels.
    view_resize(v, 800, 600);
    view_set_scale(v, 2.0f);
    view_render(v);
    int pw = 0, ph = 0, pstride = 0;
    const unsigned char* pix = view_pixels(v, &pw, &ph, &pstride);
    check(pix && pw == 1600, "device scale 2 doubles the frame width");
    check(pstride == pw * 4, "scaled frame rows stay packed");
    int css_w = 0, css_h = 0;
    view_frame_size(v, &css_w, &css_h);
    check(css_w == 800, "layout stays in CSS px at device scale 2");

    // keys / text must reach the page without crashing
    check(view_key(v, "Tab", 0) || true, "key dispatch is safe");
    check(view_type(v, "a") || true, "text dispatch is safe");
    check(view_selection(v).size() < (size_t)1 << 20, "selection text is readable");

    view_close(v);

    // ---- clicks: activation behavior, focus, navigation ---------------------
    // samples/host-click.html puts one control per 60px band, so these
    // coordinates are stable: button 0-64, link 60-120, checkbox 130-172,
    // text field 200-244 (see --dump-boxes).
    v = view_open(std::string(SAMPLE_DIR) + "/host-click.html", 400, 300);
    check(view_error(v).empty(), "click fixture opens");
    px = view_pixels(v, &w, &h, &stride);
    unsigned long long base = px ? checksum(px, w, h, stride) : 0;

    // <button onclick="…"> — the inline attribute handler has to run, and its
    // DOM change has to reach the frame.
    check(view_click(v, 100, 30), "clicking a button repaints");
    px = view_pixels(v, &w, &h, &stride);
    const unsigned long long after_btn = px ? checksum(px, w, h, stride) : 0;
    check(after_btn != base, "the button's handler changed the frame");

    // Checkbox: activation behavior toggles checkedness; clicking again restores
    // the original frame (a toggle that only ever turns on is a classic bug).
    check(view_click(v, 20, 145), "clicking a checkbox repaints");
    px = view_pixels(v, &w, &h, &stride);
    const unsigned long long after_cb = px ? checksum(px, w, h, stride) : 0;
    check(after_cb != after_btn, "the checkbox drew its checked state");
    view_click(v, 20, 145);
    px = view_pixels(v, &w, &h, &stride);
    check(px && checksum(px, w, h, stride) == after_btn, "clicking again unchecks it");

    // A click moves focus, so typing lands in the field the user pressed.
    const unsigned long long before_type = after_btn;
    view_click(v, 100, 210);
    view_type(v, "hi");
    px = view_pixels(v, &w, &h, &stride);
    check(px && checksum(px, w, h, stride) != before_type, "typed text appears in the field");
    view_close(v);

    // A link is the host's job: the click publishes the target, the host reloads.
    v = view_open(std::string(SAMPLE_DIR) + "/host-click.html", 400, 300);
    px = view_pixels(v, &w, &h, &stride);
    const unsigned long long before_nav = px ? checksum(px, w, h, stride) : 0;
    view_click(v, 100, 90);
    check(view_url(v).find("host-click-target.html") != std::string::npos,
          "clicking a link navigates the session");
    px = view_pixels(v, &w, &h, &stride);
    check(px && checksum(px, w, h, stride) != before_nav, "the target page is on screen");
    view_close(v);

    // A click that *synthesizes* an event has to reach the listener with its
    // properties: Bootstrap's docs search dispatches `new KeyboardEvent(...)`
    // from its button, and document.dispatchEvent used to rebuild the event
    // without them, so e.key was undefined and the modal never opened.
    v = view_open(std::string(SAMPLE_DIR) + "/host-events.html", 400, 300);
    const float closed_h = view_document_height(v);
    view_click(v, 100, 30);
    const float opened_h = view_document_height(v);
    std::printf("synthetic event page: %.0f -> %.0f\n", closed_h, opened_h);
    check(opened_h > closed_h + 150, "a synthesized KeyboardEvent opens the panel");
    view_close(v);
    if (failures == 0) std::printf("test_host: ok\n");
    return failures == 0 ? 0 : 1;
}
