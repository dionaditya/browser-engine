#include "server.h"

#include "css.h"
#include "dom.h"
#include "js.h"
#include "layout.h"
#include "page.h"
#include "paint.h"

#include "selection.h"

#include <arpa/inet.h>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <memory>
#include <netinet/in.h>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#include <vector>
#include <functional>
#include <chrono>
#include <algorithm>

namespace nordwind {
namespace {

// ---------------------------------------------------------------------------
// A page session: the smallest thing that behaves like a browser tab. It owns
// the DOM, the stylesheet, the live QuickJS instance and the last paint, so
// input can be dispatched and the next frame reflects it.
// ---------------------------------------------------------------------------
struct Session {
    Node* doc = nullptr;
    std::string base_url;
    std::shared_ptr<StyleSheet> sheet;
    std::unique_ptr<Layout> layout;
    int width = 1024;
    int height = 768;
    float scroll_y = 0;
    float clock = 0;
    bool dirty = true;        // needs a repaint
    std::string frame_png;    // last encoded frame
    int frame_w = 0, frame_h = 0;
    std::string title, url;
    bool scroll_only = false;   // the last input was a scroll (no DOM change)

    void read_title() {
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

    bool load(const std::string& url_in, int w, int h) {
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

    bool relayout() {
        apply_cascade_incremental(doc, *sheet);
        auto l = compute_layout(doc, static_cast<float>(width), base_url);
        if (!l || !l->root) return false;
        layout = std::move(l);
        dirty = true;
        return true;
    }

    // One frame of page time. Timers/rAF run; if the DOM changed, the cascade and
    // layout re-run so the next paint is honest about what the page did.
    // Advances page time only when there is work queued (a timer, a frame
    // callback, observer records). A page that is idle costs nothing — that is
    // the difference between a preview and a space heater.
    bool tick(float ms) {
        if (!js_available()) return false;
        if (js_pending() == 0) return false;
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

    // One viewport-sized frame, scrolled to `scroll_y`. Painting the whole
    // document for a preview is what made the live view crawl: a 1120px page at
    // 8fps is 8x the pixels anyone can see, and a long page is thousands.
    bool render() {
        if (!layout || !layout->root) return false;
        const int page_h = static_cast<int>(std::ceil(layout->root->height));
        const float max_scroll = std::max(0.0f, layout->root->height - height);
        scroll_y = std::min(std::max(0.0f, scroll_y), max_scroll);
        if (doc) doc->scroll_y = scroll_y;
        const int view_h = std::max(1, std::min(height, page_h > 0 ? page_h : height));
        frame_w = width;
        frame_h = view_h;
        if (!paint_to_png_buffer(*layout, frame_png, width, frame_h, "#ffffff", scroll_y)) return false;
        dirty = false;
        return true;
    }

    // Anything input changed: deliver the effects, and re-lay out if the DOM or
    // the scroll offset moved (sticky boxes and scroll ports both depend on it).
    void after_input() {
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
        // A scroll changes no box's size, so it never needs a layout pass: move
        // the sticky boxes and repaint. This is the difference between ~1.2s and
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

    bool scroll_moved() {
        const float want = std::min(std::max(0.0f, scroll_y),
                                    std::max(0.0f, layout && layout->root ? layout->root->height - height : 0.0f));
        return std::fabs(want - layout->scroll_y) > 0.5f;
    }
};

// ---------------------------------------------------------------------------
// HTTP plumbing (one request at a time; the poll() in the loop keeps page time
// moving between requests, which is what makes timers and rAF advance).
// ---------------------------------------------------------------------------
std::string read_request(int fd, std::string& method, std::string& path) {
    std::string data;
    char buf[4096];
    size_t header_end = std::string::npos;
    while (header_end == std::string::npos) {
        const ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) return data;
        data.append(buf, static_cast<size_t>(n));
        header_end = data.find("\r\n\r\n");
        if (data.size() > 1u << 20) break;
    }
    if (header_end == std::string::npos) return data;
    const size_t line_end = data.find("\r\n");
    const std::string line = data.substr(0, line_end == std::string::npos ? data.size() : line_end);
    const size_t sp1 = line.find(' ');
    const size_t sp2 = line.find(' ', sp1 == std::string::npos ? 0 : sp1 + 1);
    if (sp1 != std::string::npos) {
        method = line.substr(0, sp1);
        path = line.substr(sp1 + 1, (sp2 == std::string::npos ? line.size() : sp2) - sp1 - 1);
    }
    // Content-Length body (or nothing for GET).
    size_t clen = 0;
    const std::string lower = data.substr(0, header_end);
    for (const char* key : {"content-length:", "Content-Length:"}) {
        const size_t at = lower.find(key);
        if (at != std::string::npos) {
            clen = static_cast<size_t>(std::atoi(lower.c_str() + at + std::strlen(key)));
            break;
        }
    }
    const std::string body_so_far = data.substr(header_end + 4);
    std::string body = body_so_far;
    while (clen > 0 && body.size() < clen) {
        const ssize_t n = recv(fd, buf, sizeof(buf), 0);
        if (n <= 0) break;
        body.append(buf, static_cast<size_t>(n));
    }
    return body;
}

void respond(int fd, const char* status, const char* type, const std::string& body) {
    char head[256];
    const int n = std::snprintf(head, sizeof(head),
                                "HTTP/1.1 %s\r\nContent-Type: %s\r\nContent-Length: %zu\r\n"
                                "Cache-Control: no-store\r\nConnection: close\r\n\r\n",
                                status, type, body.size());
    (void)!send(fd, head, static_cast<size_t>(n), 0);
    (void)!send(fd, body.data(), body.size(), 0);
}

// Minimal JSON field extraction: the events the viewer posts are flat objects
// with string/number values, so a scanner beats pulling in a JSON library.
bool json_field(const std::string& body, const std::string& key, std::string& out) {
    const std::string needle = "\"" + key + "\"";
    size_t at = body.find(needle);
    if (at == std::string::npos) return false;
    at = body.find(':', at + needle.size());
    if (at == std::string::npos) return false;
    ++at;
    while (at < body.size() && std::isspace(static_cast<unsigned char>(body[at]))) ++at;
    if (at >= body.size()) return false;
    if (body[at] == '"') {
        std::string v;
        for (size_t i = at + 1; i < body.size(); ++i) {
            char c = body[i];
            if (c == '\\' && i + 1 < body.size()) {
                const char e = body[++i];
                if (e == 'n') v += '\n';
                else if (e == 't') v += '\t';
                else if (e == 'u' && i + 4 < body.size()) {
                    // Only the ASCII range matters for keys; keep the low byte.
                    const int code = static_cast<int>(std::strtol(body.substr(i + 1, 4).c_str(), nullptr, 16));
                    if (code < 0x80) v += static_cast<char>(code);
                    i += 4;
                } else v += e;
                continue;
            }
            if (c == '"') break;
            v += c;
        }
        out = v;
        return true;
    }
    size_t end = at;
    while (end < body.size() && body[end] != ',' && body[end] != '}') ++end;
    out = body.substr(at, end - at);
    while (!out.empty() && std::isspace(static_cast<unsigned char>(out.back()))) out.pop_back();
    return true;
}

const char* kViewer = R"HTML(<!doctype html>
<html><head><meta charset="utf-8"><title>nordwind</title>
<style>
  :root { color-scheme: dark }
  html, body { margin: 0; height: 100%; background: #14161a; color: #cfd3dc;
               font: 13px/1.4 system-ui, sans-serif; overflow: hidden }
  #bar { display: flex; gap: 8px; align-items: center; padding: 6px 10px; background: #1c1f26;
         border-bottom: 1px solid #2a2f39; font-size: 12px }
  #bar input { flex: 1; background: #14161a; color: #dfe3ea; border: 1px solid #2a2f39;
               border-radius: 4px; padding: 4px 8px; font: inherit }
  #bar button { background: #2b3038; color: #dfe3ea; border: 1px solid #3a4150; border-radius: 4px;
                padding: 4px 10px; font: inherit; cursor: pointer }
  #stage { position: absolute; inset: 34px 0 0 0; overflow: hidden; background: #0f1115 }
  #frame { display: block; margin: 0 auto; cursor: text; image-rendering: auto }
  #hint { position: fixed; right: 10px; bottom: 8px; color: #555c68; font-size: 11px }
</style></head>
<body>
<div id="bar">
  <input id="url" value="" spellcheck="false">
  <button id="reload">reload</button>
  <span id="status">…</span>
</div>
<div id="stage"><img id="frame" alt="page" tabindex="0"></div>
<div id="hint">click the page to focus, then type — keys go to the engine</div>
<script>
  var img = document.getElementById('frame'), stage = document.getElementById('stage');
  // NB: not `status` — window.status is a string, so `var status = element` binds
  // to a primitive and every write silently does nothing.
  var statusEl = document.getElementById('status'), urlBox = document.getElementById('url');
  var focused = false, seq = 0, pageScroll = 0, lastFrame = -1;

  function post(ev) {
    return fetch('/event', { method: 'POST', headers: { 'Content-Type': 'application/json' },
                             body: JSON.stringify(ev) }).then(function (r) { return r.json(); });
  }
  function refresh() {
    img.src = '/frame.png?v=' + (++seq);
  }
  function pollState() {
    fetch('/state').then(function (r) { return r.json(); }).then(function (s) {
      urlBox.value = s.url || urlBox.value;
      statusEl.textContent = s.width + '×' + s.height + ' @' + Math.round(s.fps) + 'fps' +
                             (s.title ? ' — ' + s.title : '');
      document.title = (s.title ? s.title + ' — ' : '') + 'nordwind';
      if (s.scroll !== undefined && Math.abs(s.scroll - pageScroll) > 1 && !scrolling) pageScroll = s.scroll;
      // Refresh when the server has a NEW frame. Comparing against the image's
      // own cache-busting counter (`seq`) instead made every poll refresh, so the
      // viewer hammered /frame.png in a tight loop and starved the server —
      // clicks and wheel events were posted but never handled.
      if (s.frame !== lastFrame) { lastFrame = s.frame; refresh(); }
      setTimeout(pollState, 150);
    }).catch(function () { setTimeout(pollState, 500); });
  }
  // Pointer: map the image's on-screen box back to page pixels (the image may be
  // scaled to fit), then let the engine hit-test exactly as --click does.
  // Pointer: map the image's on-screen box back to page pixels (the image may be
  // scaled to fit), then let the engine hit-test exactly as --click does. A drag
  // becomes a selection; a press without movement is a click.
  var drag = null;
  function pageXY(e) {
    var r = img.getBoundingClientRect();
    return { x: (e.clientX - r.left) * (img.naturalWidth / r.width),
             y: (e.clientY - r.top) * (img.naturalHeight / r.height) };
  }
  img.addEventListener('mousedown', function (e) { drag = pageXY(e); });
  img.addEventListener('mouseup', function (e) {
    if (!drag) return;
    var up = pageXY(e), from = drag;
    drag = null;
    if (Math.abs(up.x - from.x) > 4 || Math.abs(up.y - from.y) > 4) {
      post({ type: 'select', x1: Math.round(from.x), y1: Math.round(from.y),
             x2: Math.round(up.x), y2: Math.round(up.y) });
    } else {
      post({ type: 'click', x: Math.round(up.x), y: Math.round(up.y) });
    }
  });
  // Wheel: the engine owns the scroll offset now, so a wheel notch is a scroll
  // event, not a CSS overflow. Frames arrive already scrolled.
  stage.addEventListener('wheel', function (e) {
    e.preventDefault();
    pageScroll = Math.max(0, pageScroll + e.deltaY);
    post({ type: 'scroll', y: Math.round(pageScroll) });
  }, { passive: false });

  // Keyboard: printable keys travel as text (with the engine synthesising the
  // keydown/keypress/input/keyup sequence), named keys as keys.
  var NAMED = { Enter:1, Tab:1, Escape:1, Backspace:1, Delete:1, ArrowUp:1, ArrowDown:1,
                ArrowLeft:1, ArrowRight:1, Home:1, End:1, ' ':1 };
  document.addEventListener('keydown', function (e) {
    if (e.target === urlBox) return;
    var mods = (e.shiftKey?1:0)|(e.ctrlKey?2:0)|(e.altKey?4:0)|(e.metaKey?8:0);
    if (NAMED[e.key]) {
      e.preventDefault();
      post({ type:'key', key: e.key, mods: mods });
    } else if (e.key.length === 1 && !e.ctrlKey && !e.metaKey) {
      e.preventDefault();
      post({ type:'type', text: e.key });
    }
  });
  document.getElementById('reload').onclick = function () {
    post({ type: 'reload', url: urlBox.value });
  };
  pollState();
</script>
</body></html>)HTML";

std::string state_json(const Session& s, long frame_no) {
    char buf[1024];
    std::snprintf(buf, sizeof(buf),
                  "{\"url\":\"%s\",\"width\":%d,\"height\":%d,\"viewport\":%d,\"scroll\":%.0f,"
                  "\"fps\":%.0f,\"frame\":%ld,\"title\":\"%s\"}",
                  s.url.c_str(), s.frame_w, s.frame_h, s.height, s.scroll_y, 8.0,
                  frame_no, s.title.c_str());
    return buf;
}

}  // namespace

int run_view_server(const ViewConfig& cfg) {
    Session session;
    if (!session.load(cfg.url, cfg.width, cfg.height)) return 1;
    session.render();

    const int fd = socket(AF_INET, SOCK_STREAM, 0);
    if (fd < 0) {
        std::fprintf(stderr, "nordwind: socket: %s\n", std::strerror(errno));
        return 1;
    }
    int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_ANY);
    addr.sin_port = htons(static_cast<uint16_t>(cfg.port));
    if (bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0 || listen(fd, 16) != 0) {
        std::fprintf(stderr, "nordwind: bind %d: %s\n", cfg.port, std::strerror(errno));
        close(fd);
        return 1;
    }
    std::printf("nordwind: live view on http://127.0.0.1:%d/  (%s, %dx%d)\n", cfg.port,
                cfg.url.c_str(), cfg.width, cfg.height);
    std::fflush(stdout);

    long frame_no = 1;
    const int step_ms = static_cast<int>(1000.0f / (cfg.fps > 0 ? cfg.fps : 8.0f));
    // Wall-clock pacing for the page clock. Requests are accepted *before* each
    // frame's work, so a heavy page delays the next frame, never the click.
    auto now_ms = [] {
        using namespace std::chrono;
        return static_cast<long long>(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
    };
    long long last_tick = now_ms();
    for (;;) {
        pollfd pfd{fd, POLLIN, 0};
        const int ready = poll(&pfd, 1, 20);
        if (ready <= 0) {
            const long long now = now_ms();
            const bool idle = js_pending() == 0 && !session.dirty;
            if (idle) continue;   // nothing queued: no timers, nothing to paint
            if (now - last_tick < step_ms && !session.dirty) continue;
            last_tick = now;
            session.tick(static_cast<float>(step_ms));
            if (session.dirty && session.render()) ++frame_no;
            continue;
        }

        const int client = accept(fd, nullptr, nullptr);
        if (client < 0) continue;
        // A browser can hold a connection open with nothing more to send; a
        // blocking recv() on that socket froze the whole server (the preview
        // stopped answering until the tab was closed).
        timeval tv{0, 200000};
        setsockopt(client, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
        std::string method, path;
        const std::string body = read_request(client, method, path);
        if (method == "GET" && (path == "/" || path.rfind("/index.html", 0) == 0)) {
            respond(client, "200 OK", "text/html; charset=utf-8", kViewer);
        } else if (method == "GET" && path.rfind("/frame.png", 0) == 0) {
            respond(client, "200 OK", "image/png", session.frame_png);
        } else if (method == "GET" && path.rfind("/state", 0) == 0) {
            respond(client, "200 OK", "application/json", state_json(session, frame_no));
        } else if (method == "POST" && path.rfind("/event", 0) == 0) {
            std::string type, key, text, url, x, y;
            json_field(body, "type", type);
            if (type == "key") {
                json_field(body, "key", key);
                int mods = 0;
                json_field(body, "mods", x) ? mods = std::atoi(x.c_str()) : 0;
                js_key(key, key, mods);
            } else if (type == "type") {
                json_field(body, "text", text);
                js_type_text(text);
            } else if (type == "click") {
                json_field(body, "x", x);
                json_field(body, "y", y);
                const float cx = static_cast<float>(std::atof(x.c_str()));
                const float cy = static_cast<float>(std::atof(y.c_str()));
                if (const Box* hit = box_at(session.layout->root, cx, cy, session.scroll_y)) {
                    if (hit->node) {
                        Node* target = const_cast<Node*>(hit->node);
                        set_hover_node(target);
                        js_dispatch(target, "mousemove", cx, cy);
                        js_dispatch(target, "mousedown", cx, cy);
                        js_dispatch(target, "mouseup", cx, cy);
                        js_dispatch(target, "click", cx, cy);
                    }
                }
            } else if (type == "select") {
                // Drag selection: two page-space points; the engine hit-tests the
                // glyphs and publishes the text for getSelection().
                std::string x1v, y1v, x2v, y2v;
                json_field(body, "x1", x1v);
                json_field(body, "y1", y1v);
                json_field(body, "x2", x2v);
                json_field(body, "y2", y2v);
                set_selection_points(static_cast<float>(std::atof(x1v.c_str())),
                                     static_cast<float>(std::atof(y1v.c_str())) + session.scroll_y,
                                     static_cast<float>(std::atof(x2v.c_str())),
                                     static_cast<float>(std::atof(y2v.c_str())) + session.scroll_y);
                if (session.layout) publish_selection(session.doc, *session.layout);
                session.dirty = true;
            } else if (type == "scroll") {
                json_field(body, "y", y);
                const float want = static_cast<float>(std::atof(y.c_str()));
                session.scroll_y = want;
                session.scroll_only = true;
                if (session.doc) session.doc->scroll_y = want;
            } else if (type == "focus") {
                json_field(body, "selector", key);
                js_focus_selector(key);
            } else if (type == "reload") {
                json_field(body, "url", url);
                if (!url.empty()) {
                    js_shutdown();
                    session = Session();
                    session.load(url, cfg.width, cfg.height);
                }
            }
            const auto t0 = std::chrono::steady_clock::now();
            session.after_input();
            const auto t1 = std::chrono::steady_clock::now();
            session.render();
            const auto t2 = std::chrono::steady_clock::now();
            if (std::getenv("NW_DEBUG_TIME"))
                std::fprintf(stderr, "event %s: input %lldms render %lldms\n", type.c_str(),
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t1 - t0).count()),
                             static_cast<long long>(std::chrono::duration_cast<std::chrono::milliseconds>(t2 - t1).count()));
            ++frame_no;
            respond(client, "200 OK", "application/json", "{\"ok\":true}");
        } else {
            respond(client, "404 Not Found", "text/plain", "not found");
        }
        close(client);
    }
    return 0;
}

}  // namespace nordwind
