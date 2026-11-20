#include "js.h"

#include "page.h"
#include "wasm.h"

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unistd.h>
#include <vector>

#include "wasm_export.h"

namespace nordwind {

// Page-facing DOM shim evaluated inside the sandbox (src/dom_shim.cpp).
extern const char* const kDomShim;

namespace {

void collect_scripts(Node* n, std::vector<Node*>& out) {
    if (n->tag == "script") out.push_back(n);
    for (auto& c : n->children) collect_scripts(c.get(), out);
}

void collect_styles(Node* n, std::vector<Node*>& out) {
    if (n->tag == "style") out.push_back(n);
    for (auto& c : n->children) collect_styles(c.get(), out);
}

std::string text_of(const Node* n) {
    std::string out;
    for (const auto& c : n->children) {
        if (c->type == NodeType::Text) out += c->text;
        else out += text_of(c.get());
    }
    return out;
}

void set_text(Node* n, const std::string& value) {
    n->children.clear();
    auto t = std::make_unique<Node>();
    t->type = NodeType::Text;
    t->text = value;
    t->parent = n;
    n->children.push_back(std::move(t));
}

// A parsed fragment always comes back wrapped in html > body; hand back its body.
Node* body_of(Node* parsed) {
    Node* html = nullptr;
    for (auto& c : parsed->children) {
        if (c->type == NodeType::Element && c->tag == "html") html = c.get();
    }
    if (!html) return parsed;
    for (auto& c : html->children) {
        if (c->type == NodeType::Element && c->tag == "body") return c.get();
    }
    return html;
}

bool has_class(const Node* n, const std::string& cls) {
    const std::string classes = n->get_attr("class");
    size_t i = 0;
    while (i < classes.size()) {
        while (i < classes.size() && std::isspace(static_cast<unsigned char>(classes[i]))) ++i;
        const size_t start = i;
        while (i < classes.size() && !std::isspace(static_cast<unsigned char>(classes[i]))) ++i;
        if (classes.compare(start, i - start, cls) == 0) return true;
    }
    return false;
}

Node* find_tag(Node* n, const std::string& tag) {
    if (n->type == NodeType::Element && n->tag == tag) return n;
    for (auto& c : n->children) {
        if (Node* hit = find_tag(c.get(), tag)) return hit;
    }
    return nullptr;
}

// Supports "#id", ".class" (first match) and bare tag names.
Node* find_sel(Node* root, const std::string& sel) {
    if (!root || sel.empty()) return nullptr;
    if (sel[0] == '#') return root->find_by_id(sel.substr(1));
    if (sel[0] == '.') {
        Node* found = nullptr;
        std::function<void(Node*)> walk = [&](Node* n) {
            if (found) return;
            if (n->type == NodeType::Element && has_class(n, sel.substr(1))) {
                found = n;
                return;
            }
            for (auto& c : n->children) walk(c.get());
        };
        walk(root);
        return found;
    }
    return find_tag(root, sel);
}

bool js_type_is_classic(const std::string& type) {
    if (type.empty()) return true;
    return type.find("javascript") != std::string::npos ||
           type.find("ecmascript") != std::string::npos ||
           type.find("module") != std::string::npos;  // modules handled loosely
}

// Everything the sandboxed script can reach, funneled through one state pointer:
// WAMR natives only get an exec_env, not our document.
struct Host {
    Node* doc = nullptr;
    std::string base_url;
    std::string logs;
};

Host* g_host = nullptr;

Node* lookup(const char* sel) {
    if (!g_host || !g_host->doc || !sel) return nullptr;
    return find_sel(g_host->doc, sel);
}

int copy_out(const std::string& s, char* buf, int32_t max) {
    if (!buf || max <= 0) return 0;
    int n = static_cast<int>(s.size());
    if (n > max - 1) n = max - 1;
    std::memcpy(buf, s.data(), static_cast<size_t>(n));
    buf[n] = 0;
    return n;
}

// ---- host imports exposed to the QuickJS module as module "nw" ---------------

void nat_log(wasm_exec_env_t, char* msg) {
    if (!g_host || !msg) return;
    g_host->logs += msg;
    g_host->logs += '\n';
    if (std::getenv("NW_JS_TRACE")) std::fprintf(stderr, "[js] %s\n", msg);
}

int32_t nat_base_url(wasm_exec_env_t, char* buf, int32_t max) {
    return copy_out(g_host ? g_host->base_url : std::string(), buf, max);
}

void nat_set_text(wasm_exec_env_t, char* sel, char* val) {
    if (Node* n = lookup(sel)) set_text(n, val ? val : "");
}

int32_t nat_get_text(wasm_exec_env_t, char* sel, char* buf, int32_t max) {
    Node* n = lookup(sel);
    return copy_out(n ? text_of(n) : std::string(), buf, max);
}

void nat_set_html(wasm_exec_env_t, char* sel, char* html) {
    Node* n = lookup(sel);
    if (!n || !html) return;
    auto parsed = parse_html(html);
    Node* frag = body_of(parsed.get());
    std::vector<std::unique_ptr<Node>> moved;
    moved.swap(frag->children);
    n->children.clear();
    for (auto& child : moved) {
        if (child->type == NodeType::Text && child->text.empty()) continue;
        child->parent = n;
        n->children.push_back(std::move(child));
    }
}

void nat_set_attr(wasm_exec_env_t, char* sel, char* key, char* val) {
    Node* n = lookup(sel);
    if (!n || !key || !val) return;
    for (auto& a : n->attrs) {
        if (a.first == key) {
            a.second = val;
            return;
        }
    }
    n->attrs.emplace_back(key, val);
}

int32_t nat_get_attr(wasm_exec_env_t, char* sel, char* key, char* buf, int32_t max) {
    Node* n = lookup(sel);
    return copy_out(n && key ? n->get_attr(key) : std::string(), buf, max);
}

void nat_set_style(wasm_exec_env_t, char* sel, char* prop, char* val) {
    Node* n = lookup(sel);
    if (n && prop && val) n->style_override[prop] = val;
}

// Signature chars: '$' = NUL-terminated string arg, '*' = buffer, '~' = its
// length (so WAMR bounds-checks the write), 'i' = i32.
NativeSymbol kSymbols[] = {
    {"nw_log", reinterpret_cast<void*>(nat_log), "($)", nullptr},
    {"nw_base_url", reinterpret_cast<void*>(nat_base_url), "(*~)i", nullptr},
    {"nw_set_text", reinterpret_cast<void*>(nat_set_text), "($$)", nullptr},
    {"nw_get_text", reinterpret_cast<void*>(nat_get_text), "($*~)i", nullptr},
    {"nw_set_html", reinterpret_cast<void*>(nat_set_html), "($$)", nullptr},
    {"nw_set_attr", reinterpret_cast<void*>(nat_set_attr), "($$$)", nullptr},
    {"nw_get_attr", reinterpret_cast<void*>(nat_get_attr), "($$*~)i", nullptr},
    {"nw_set_style", reinterpret_cast<void*>(nat_set_style), "($$$)", nullptr},
};

bool register_natives(std::string& err) {
    static bool done = false;
    static bool ok = false;
    if (done) {
        if (!ok) err = "wasm natives already failed to register";
        return ok;
    }
    done = true;
    ok = wasm_runtime_register_natives("nw", kSymbols,
                                       sizeof(kSymbols) / sizeof(kSymbols[0]));
    if (!ok) err = "wasm_runtime_register_natives failed";
    return ok;
}

std::string engine_path() {
    if (const char* env = std::getenv("NW_QJS_WASM")) return env;
    char buf[4096];
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    std::string dir = ".";
    if (n > 0) {
        buf[n] = 0;
        const std::string exe(buf);
        const size_t slash = exe.find_last_of('/');
        if (slash != std::string::npos) dir = exe.substr(0, slash);
    }
    // The binary lives in nordwind/build or nordwind/build-dbg; the engine sits
    // next to the nordwind tree. Try a few roots so tests and the CLI both work.
    for (const std::string& cand : {dir + "/../../quickjs-wasm/nw_js.wasm",
                                    dir + "/../quickjs-wasm/nw_js.wasm",
                                    dir + "/quickjs-wasm/nw_js.wasm",
                                    std::string("quickjs-wasm/nw_js.wasm"),
                                    std::string("../quickjs-wasm/nw_js.wasm")}) {
        if (access(cand.c_str(), R_OK) == 0) return cand;
    }
    return dir + "/../../quickjs-wasm/nw_js.wasm";
}

// Pulls the guest's last exception message out of linear memory.
std::string last_error(WasmInstance* inst) {
    uint32_t addr = 0;
    uint32_t len = 0;
    std::string e;
    if (!inst->call("malloc", {4096}, addr, e) || !addr) return "";
    std::string out;
    if (inst->call("nw_js_last_error", {addr, 4096}, len, e) && len < 4096) {
        if (const char* p = static_cast<const char*>(inst->mem_ptr(addr))) out.assign(p, len);
    }
    uint32_t ignored = 0;
    inst->call("free", {addr}, ignored, e);
    return out;
}

bool eval_in_guest(WasmInstance* inst, const std::string& code, const std::string& label,
                   std::string& err) {
    uint32_t rc = 0;
    if (!inst->call_with_strings("nw_js_eval", code, label, rc, err)) return false;
    if (rc == 0) return true;
    const std::string msg = last_error(inst);
    err = msg.empty() ? "JS exception" : msg;
    return false;
}

// NW_JS_TRACE=1 prints a step-by-step trace; the sandbox failing quietly (a
// host abort inside WAMR, say) otherwise leaves nothing to go on.
void trace(const char* what) {
    static const bool on = std::getenv("NW_JS_TRACE") != nullptr;
    if (on) std::fprintf(stderr, "[js-trace] %s\n", what);
}

}  // namespace

bool run_js_file(const std::string& path, const std::string& engine_wasm, std::string& out,
                 std::string& err) {
    std::FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) {
        err = "cannot open " + path;
        return false;
    }
    std::string source;
    char chunk[8192];
    size_t n;
    while ((n = std::fread(chunk, 1, sizeof(chunk), f)) > 0) source.append(chunk, n);
    std::fclose(f);

    if (!WasmInstance::init_runtime(err) || !register_natives(err)) return false;
    auto inst = WasmInstance::load_file(engine_wasm.empty() ? engine_path() : engine_wasm, err);
    if (!inst) return false;

    WasmInstance::WasiConfig cfg;
    cfg.argv = {"nordwind-js"};
    if (!inst->instantiate(cfg, err)) return false;

    uint32_t rc = 0;
    if (!inst->call("nw_js_init", {}, rc, err) || rc != 0) {
        if (err.empty()) err = last_error(inst.get());
        return false;
    }

    Host host;
    g_host = &host;
    std::string label = path;
    const size_t slash = label.find_last_of('/');
    if (slash != std::string::npos) label = label.substr(slash + 1);

    bool ok = true;
    if (!eval_in_guest(inst.get(), source, label, err)) {
        ok = false;
        if (err.empty()) err = "script failed";
    }
    out = host.logs;
    g_host = nullptr;
    return ok;
}

JsReport run_scripts(Node* doc, const std::string& base_url) {
    JsReport report;

    std::vector<Node*> scripts;
    collect_scripts(doc, scripts);
    report.scripts_seen = static_cast<int>(scripts.size());

    std::string err;
    // Order matters: WAMR links a module's imports at load time, so the runtime
    // must be up and our natives registered before the engine module is loaded.
    if (!WasmInstance::init_runtime(err) || !register_natives(err)) {
        report.first_error = err;
        return report;
    }
    const std::string path = engine_path();
    trace("loading engine");
    auto inst = WasmInstance::load_file(path, err);
    if (!inst) {
        report.first_error = "js engine: " + err;
        return report;
    }
    trace("instantiating");
    // wasi-libc's environ setup dereferences argv[0]; an empty argv makes the
    // guest abort during instantiation, so always pass a program name.
    WasmInstance::WasiConfig cfg;
    cfg.argv = {"nordwind-js"};
    if (!inst->instantiate(cfg, err)) {
        report.first_error = "js engine: " + err;
        return report;
    }
    trace("js runtime init");
    uint32_t init_rc = 0;
    if (!inst->call("nw_js_init", {}, init_rc, err) || init_rc != 0) {
        report.first_error = "js engine: " + (err.empty() ? last_error(inst.get()) : err);
        return report;
    }
    trace("engine ready");
    report.available = true;
    if (scripts.empty()) return report;

    Host host;
    host.doc = doc;
    host.base_url = base_url;
    g_host = &host;

    eval_in_guest(inst.get(), kDomShim, "<nordwind-shim>", err);

    for (Node* script : scripts) {
        const std::string type = script->get_attr("type");
        if (!js_type_is_classic(type)) continue;

        std::string code = text_of(script);
        const std::string src = script->get_attr("src");
        if (!src.empty()) {
            const std::string url = url_join(base_url, src);
            std::string body;
            std::string fetch_err;
            if (!url.empty() && url.rfind("http", 0) == 0 && fetch_url(url, body, fetch_err)) {
                code = body;
            } else if (!code.empty()) {
                // keep inline fallback
            } else {
                ++report.scripts_failed;
                if (report.first_error.empty()) {
                    report.first_error = "fetch " + url + ": " + fetch_err;
                }
                continue;
            }
        }
        if (code.empty()) continue;

        err.clear();
        if (eval_in_guest(inst.get(), code, src.empty() ? "<inline>" : src, err)) {
            ++report.scripts_run;
        } else {
            ++report.scripts_failed;
            if (report.first_error.empty()) report.first_error = err;
            std::fprintf(stderr, "nordwind: script error (%s): %s\n",
                         src.empty() ? "inline" : src.c_str(), err.c_str());
        }
    }

    std::vector<Node*> styles;
    collect_styles(doc, styles);
    if (!styles.empty()) {
        std::fprintf(stderr, "nordwind: %zu <style> element(s) present after scripts\n",
                     styles.size());
    }

    g_host = nullptr;
    return report;
}

}  // namespace nordwind
