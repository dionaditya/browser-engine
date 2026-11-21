#pragma once
#include <string>

namespace nordwind {

// A live page session: load once, keep the JS engine and the box tree alive, and
// re-render whenever input or a timer changed something. This is the difference
// between "render a page to a file" and "a browser tab".
struct ViewConfig {
    std::string url;              // page to open
    int width = 1024;
    int height = 768;             // viewport height (vh units, sticky, scroll)
    int port = 8091;
    float fps = 8.0f;             // repaint/pump rate used by the loop
};

// Serves the live view over HTTP until the process is killed:
//   GET /            the viewer (image + input forwarding)
//   GET /frame.png   the latest render
//   GET /state       JSON: page size, viewport, scroll, focus
//   POST /event      {"type":"key|type|click|focus|scroll", ...}
int run_view_server(const ViewConfig& cfg);

}  // namespace nordwind
