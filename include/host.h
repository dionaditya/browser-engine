#pragma once
// Native-host API for nordwind.
//
// The HTTP live view (server.cpp) and the macOS window (macos_window.mm) both
// drive the same Session, so a click in a native window takes exactly the path
// a click posted to /event takes. This header is the small C++ surface the host
// layer is allowed to use: plain functions, one opaque handle, no engine types.
//
// Coordinates are CSS pixels with the origin at the top-left of the viewport
// (the frame as it is displayed, not the document). The engine adds the scroll
// offset itself, so a host never has to know about page coordinates.

#include <string>

#include "cursor.h"   // CursorKind: the pointer shapes view_cursor() answers with

namespace nordwind {

struct NativeView;   // opaque

// Load a page and prepare the first frame. Never returns null; check
// view_error() after opening (an unreadable URL leaves a blank view with the
// message set, rather than crashing a GUI).
NativeView* view_open(const std::string& url, int width, int height);
// Progressive variant: returns after the styled shell is laid out, with page
// scripts deferred to the next view_tick(). The host can present a frame in
// ~1s instead of waiting for bundles that take seconds.
NativeView* view_open_lazy(const std::string& url, int width, int height);
bool view_has_pending_scripts(const NativeView* v);
void view_close(NativeView* v);

const std::string& view_error(const NativeView* v);
const std::string& view_url(const NativeView* v);
const std::string& view_title(const NativeView* v);
void view_reload(NativeView* v, const std::string& url);

// Layout viewport in CSS px (the window's content size, not the backing store).
void view_size(const NativeView* v, int* width, int* height);
// Resize the layout viewport (media queries re-fire; the page re-flows).
void view_resize(NativeView* v, int width, int height);
// Set the backing scale (2.0 on Retina) — the frame is painted at width*scale
// device pixels, layout stays in CSS px.
void view_set_scale(NativeView* v, float scale);

// Page time: run timers/rAF and re-cascade if the DOM changed. `ms` is the
// elapsed wall time since the last call. Returns true when the frame must be
// repainted. Idle pages return false and cost nothing — call it from a timer.
bool view_tick(NativeView* v, float ms);

// Paint the current viewport. Returns false only if layout has not happened.
bool view_render(NativeView* v);

// The last frame: premultiplied ARGB32 (BGRA bytes on little-endian), tightly
// packed, `pixels_w` x `pixels_h` device pixels, `stride` bytes per row. The
// pointer is invalidated by the next view_render/view_* input call.
const unsigned char* view_pixels(const NativeView* v, int* pixels_w, int* pixels_h, int* stride);

// The same frame's size in CSS px (what a host draws it into, in points). A page
// shorter than the viewport produces a frame shorter than the window.
void view_frame_size(const NativeView* v, int* css_w, int* css_h);

// Input. Each of these delivers the event, re-lays out if the page responded,
// repaints, and returns true when the frame changed (so the host can redraw).
bool view_click(NativeView* v, float x, float y);
bool view_move(NativeView* v, float x, float y);                 // hover
bool view_drag(NativeView* v, float x1, float y1, float x2, float y2);   // selection
bool view_scroll(NativeView* v, float dy);                       // relative
bool view_scroll_to(NativeView* v, float y);
// The CSS `cursor` under a point, for a native window's mouse pointer. Values
// match the `cursor` property's common keywords so a host can map them
// straight to NSPointingHandCursor etc.; 0 is the plain arrow. Links and
// buttons answer `pointer` from the UA defaults even when the page declares
// nothing — a browser shows a hand over them and a window that never changes
// the pointer reads as "hover is broken". The kinds live in cursor.h, which the
// live view shares.
int view_cursor(const NativeView* v, float x, float y);
const char* cursor_name(int cursor);   // browser-style name: "pointer", "text", …
bool view_key(NativeView* v, const std::string& key, int mods);  // mods: 1 shift, 2 ctrl, 4 alt, 8 meta
bool view_type(NativeView* v, const std::string& text);          // printable text
bool view_focus(NativeView* v, const std::string& selector);

// The current selection's text (empty when nothing is selected) — what a host
// puts on the clipboard for Cmd+C.
std::string view_selection(const NativeView* v);

// Viewport state, for the host's scroll handling and window title.
float view_scroll_y(const NativeView* v);
float view_document_height(const NativeView* v);
float view_viewport_height(const NativeView* v);

}  // namespace nordwind
