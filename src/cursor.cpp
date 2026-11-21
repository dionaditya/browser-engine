#include "cursor.h"

#include <cctype>
#include <cstring>

#include "dom.h"

namespace nordwind {
namespace {

std::string lowered(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (char c : s) out.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    return out;
}

// A `cursor` value may be a list (`pointer, auto`) and may be `url(...), auto`.
// The first valid keyword wins; a url() pointer is not supported by either host,
// so it degrades to the keyword that follows it.
int parse_cursor(const std::string& raw) {
    const std::string v = lowered(raw);
    struct Entry { const char* name; int kind; };
    static const Entry kNames[] = {
        {"default", kCursorDefault}, {"auto", kCursorDefault}, {"pointer", kCursorPointer},
        {"text", kCursorText},       {"move", kCursorMove},   {"crosshair", kCursorCrosshair},
        {"not-allowed", kCursorNotAllowed}, {"no-drop", kCursorNotAllowed},
        {"grab", kCursorGrab},       {"grabbing", kCursorGrabbing}, {"help", kCursorHelp},
        {"wait", kCursorWait},       {"progress", kCursorProgress},
        {"zoom-in", kCursorZoomIn},  {"zoom-out", kCursorZoomOut},
        {"cell", kCursorCell},       {"vertical-text", kCursorVerticalText},
        {"col-resize", kCursorColResize}, {"e-resize", kCursorColResize},
        {"w-resize", kCursorColResize}, {"ew-resize", kCursorColResize},
        {"row-resize", kCursorRowResize}, {"n-resize", kCursorRowResize},
        {"s-resize", kCursorRowResize}, {"ns-resize", kCursorRowResize},
    };
    size_t start = 0;
    while (start <= v.size()) {
        size_t comma = v.find(',', start);
        std::string piece = v.substr(start, comma == std::string::npos ? std::string::npos : comma - start);
        const size_t b = piece.find_first_not_of(" \t");
        const size_t e = piece.find_last_not_of(" \t");
        piece = b == std::string::npos ? std::string() : piece.substr(b, e - b + 1);
        if (!piece.empty()) {
            for (const Entry& en : kNames)
                if (piece == en.name) return en.kind;
        }
        if (comma == std::string::npos) break;
        start = comma + 1;
    }
    return kCursorDefault;
}

// Chromium's UA sheet: `a:-webkit-any-link { cursor: pointer }`, text fields and
// `contenteditable` answer `text`. Buttons deliberately do NOT: Chrome shows the
// arrow over a <button>, and sites that want a hand say so themselves.
int ua_cursor_for(const Node* n) {
    if (!n || n->type != NodeType::Element) return kCursorDefault;
    const std::string tag = lowered(n->tag);
    auto attr = [&](const char* name) { return n->get_attr(name); };
    if (tag == "a" || tag == "area") return attr("href").empty() ? kCursorDefault : kCursorPointer;
    if (tag == "summary" && n->parent && lowered(n->parent->tag) == "details") return kCursorPointer;
    if (tag == "textarea") return kCursorText;
    if (tag == "input") {
        const std::string type = lowered(attr("type"));
        if (type.empty() || type == "text" || type == "search" || type == "email" ||
            type == "url" || type == "tel" || type == "password" || type == "number" ||
            type == "date" || type == "time" || type == "datetime-local" || type == "month" ||
            type == "week")
            return kCursorText;
        return kCursorDefault;
    }
    if (!lowered(attr("contenteditable")).empty() && lowered(attr("contenteditable")) != "false")
        return kCursorText;
    return kCursorDefault;
}

}  // namespace

int cursor_at(const Layout& layout, float x, float y, float scroll_y) {
    if (!layout.root) return kCursorDefault;
    const Box* hit = box_at(layout.root, x, y, scroll_y);
    const Node* node = hit ? hit->node : nullptr;
    // A declared cursor on any ancestor applies (cursor inherits, so the nearest
    // declaration wins — walking up in document order gives exactly that).
    for (const Node* n = node; n; n = n->parent) {
        if (n->type != NodeType::Element) continue;
        const auto it = n->computed_style.find("cursor");
        if (it == n->computed_style.end()) continue;
        if (it->second.empty() || lowered(it->second) == "auto") continue;
        return parse_cursor(it->second);
    }
    return ua_cursor_for(node);
}

const char* cursor_name(int cursor) {
    switch (cursor) {
        case kCursorPointer: return "pointer";
        case kCursorText: return "text";
        case kCursorMove: return "move";
        case kCursorCrosshair: return "crosshair";
        case kCursorNotAllowed: return "not-allowed";
        case kCursorGrab: return "grab";
        case kCursorGrabbing: return "grabbing";
        case kCursorHelp: return "help";
        case kCursorWait: return "wait";
        case kCursorProgress: return "progress";
        case kCursorZoomIn: return "zoom-in";
        case kCursorZoomOut: return "zoom-out";
        case kCursorCell: return "cell";
        case kCursorVerticalText: return "vertical-text";
        case kCursorColResize: return "col-resize";
        case kCursorRowResize: return "row-resize";
        default: return "default";
    }
}

}  // namespace nordwind
