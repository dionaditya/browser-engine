#pragma once
#include "dom.h"

#include <functional>
#include <string>
#include <vector>

namespace nordwind {

struct JsReport {
    bool available = false;   // false when the wasm engine could not be loaded
    int scripts_seen = 0;
    int scripts_run = 0;
    int scripts_failed = 0;
    int scripts_skipped = 0;
    std::string first_error;
};

// Executes every <script> in the document, in document order, against a small
// DOM shim (document.getElementById / querySelector, textContent, innerHTML,
// style, console, setTimeout). Both the shim and the page scripts run inside a
// QuickJS module compiled to wasm (quickjs-wasm/nw_js.wasm) that the host drives
// through WAMR; scripts never execute as native code. External scripts are
// fetched when `base_url` is an http(s) URL.
JsReport run_scripts(Node* doc, const std::string& base_url);

// Host-side reflow: the shim calls geometry reads after mutations, and they ask
// this hook to re-cascade and re-lay-out before answering.
void set_reflow_hook(std::function<void()> fn);
// Attribution for the script phase: time spent in the reflow hook (incremental
// cascade + full relayout) *while page scripts run*. Those seconds are inside
// the eval that asked for geometry, so a phase total minus eval time hides them.
extern long long g_reflow_us;
extern long long g_reflow_count;
// Publishes the page extent from the last layout pass so the shim can answer
// document.scrollingElement.scrollHeight when `html{height:100%}` pins the root
// box to the viewport.
void note_page_height(float h);
// The focused element as the page's own focus state sees it (nullptr = none).
// Paint uses it for the caret; it is published by the shim on every focus change.
Node* focused_node();
void mark_layout_dirty();
// True when a script mutated the DOM since the last layout pass.
bool layout_dirty();
void clear_layout_dirty();

// Records that `root`'s subtree needs re-cascading because the DOM changed.
// `root` is the widest element whose *computed style* can be affected: the
// mutated element's parent when its attributes changed (sibling combinators,
// :nth-child), the container when children were inserted/removed, the element
// itself for text/innerHTML/inline-style changes.
void mark_node_dirty(Node* root);
// Hands the recorded roots to the cascade and clears the set. The cascade
// consumes it through apply_cascade_incremental(); exposed for tests.
std::vector<Node*> take_dirty_nodes();

// One animation frame of page time: runs timers due by `until_ms`, the
// requestAnimationFrame callbacks, and delivers MutationObserver records. The
// caller re-cascades and re-lays-out when layout_dirty() is set.
bool js_frame(float until_ms);
// Delivers microtasks + MutationObserver records without advancing the clock.
bool js_run_microtasks();
// Queued work in the page: timers, rAF callbacks, microtasks, observer records.
// An idle page returns 0, which is what lets the live view skip frames.
int js_pending();

// Input events: dispatch a DOM event at a node (the CLI hit-tests `--click`
// coordinates first). Available only while the engine is alive, i.e. after
// run_scripts and before js_shutdown.
bool js_available();
bool js_dispatch(Node* target, const std::string& type, float x, float y);
// A whole pointer click at page coordinates: focus follows the press (nearest
// focusable ancestor, before mousedown), then mousedown → mouseup → click, then
// the element's activation behavior (checkbox/radio toggle, label forwarding,
// details toggle, hyperlink) unless a handler canceled the click. A navigation
// target is published as `data-nw-nav` on the document; the *host* reloads it.
bool js_click(Node* target, float x, float y);

// Keyboard input at the focused element: one keystroke (`keydown` also sends
// `keypress`, the default action and `keyup`), or a whole string typed one
// character at a time. `mods` is a bitmask: 1 shift, 2 ctrl, 4 alt, 8 meta.
bool js_key(const std::string& key, const std::string& code, int mods);
bool js_type_text(const std::string& text);
// Focus the first element matching a CSS selector (`--focus "#q"`).
bool js_focus_selector(const std::string& selector);
// Console output and error lines collected while the engine was alive. Only
// meaningful before js_shutdown; used by NW_JS_DEBUG to see what a page logged
// (a panel that stays empty is usually a caught error, not silence).
std::string js_logs();
// Runs page JS and returns the log lines it produced (`--eval`). Used to probe
// live page state from the CLI instead of guessing at it.
std::string js_eval(const std::string& code);
void js_shutdown();

// Runs a standalone JS file inside the same wasm engine (`--run-js`).
// `engine_wasm` may be empty to use the default search path; collected
// print()/console output comes back in `out`.
bool run_js_file(const std::string& path, const std::string& engine_wasm, std::string& out,
                 std::string& err);

}  // namespace nordwind
