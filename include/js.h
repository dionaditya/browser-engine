#pragma once
#include "dom.h"

#include <functional>
#include <string>

namespace nordwind {

struct JsReport {
    bool available = false;   // false when the wasm engine could not be loaded
    int scripts_seen = 0;
    int scripts_run = 0;
    int scripts_failed = 0;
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
void mark_layout_dirty();

// Input events: dispatch a DOM event at a node (the CLI hit-tests `--click`
// coordinates first). Available only while the engine is alive, i.e. after
// run_scripts and before js_shutdown.
bool js_available();
bool js_dispatch(Node* target, const std::string& type, float x, float y);
void js_shutdown();

// Runs a standalone JS file inside the same wasm engine (`--run-js`).
// `engine_wasm` may be empty to use the default search path; collected
// print()/console output comes back in `out`.
bool run_js_file(const std::string& path, const std::string& engine_wasm, std::string& out,
                 std::string& err);

}  // namespace nordwind
