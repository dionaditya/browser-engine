#pragma once
// Cursor resolution: which CSS `cursor` value applies under a point.
//
// Shared by the native window (NSCursor) and the HTTP live view (so the browser
// viewer's pointer over the page image changes too). Both ask the same question
// of the same box tree, so a host cannot drift from the engine's own hit
// testing.

#include <string>

#include "layout.h"

namespace nordwind {

enum CursorKind {
    kCursorDefault = 0, kCursorPointer, kCursorText, kCursorMove, kCursorCrosshair,
    kCursorNotAllowed, kCursorGrab, kCursorGrabbing, kCursorHelp, kCursorWait,
    kCursorProgress, kCursorZoomIn, kCursorZoomOut, kCursorCell, kCursorVerticalText,
    kCursorColResize, kCursorRowResize
};

// The cursor wanted at viewport point (x, y), with the document scrolled by
// scroll_y. Never returns something a host cannot map: an unknown value falls
// back to kCursorDefault.
int cursor_at(const Layout& layout, float x, float y, float scroll_y);

// Browser-style name ("pointer", "text", …) for a CursorKind — what the live
// view puts in `img.style.cursor`.
const char* cursor_name(int cursor);

}  // namespace nordwind
