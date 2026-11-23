#include "js.h"

#include "css.h"
#include "layout.h"
#include "page.h"
#include "wasm.h"

#include <cctype>
#include <cstdio>
#include <fstream>
#include <cstdlib>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <string>
#include <unistd.h>
#include <unordered_map>
#include <unordered_set>
#include <thread>
#include <vector>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#include <cstdlib>
#endif

#include "wasm_export.h"

namespace nordwind {

// Page-facing DOM shim evaluated inside the sandbox (src/dom_shim.cpp).
extern const char* const kDomShim;

namespace {

// ---- host state -----------------------------------------------------------

// Everything the sandboxed script can reach, funneled through one state pointer:
// WAMR natives only get an exec_env, not our document.
struct Host {
    Node* doc = nullptr;
    std::string base_url;
    std::string logs;
    // Count of error lines in `logs`. Console output also lands in `logs`, so
    // size growth alone cannot tell "script threw" from "script printed".
    int errors = 0;
    WasmInstance* inst = nullptr;
    // Nodes addressed by integer handles. Detached nodes (created but not yet
    // inserted, or removed) stay alive here so their handles never dangle.
    std::vector<Node*> handles{nullptr};
    std::vector<std::unique_ptr<Node>> detached;
    std::unordered_map<const Node*, int> handle_of;
    // Script nodes that already executed. A page that sets innerHTML or appends
    // a <script> makes the shim rescan the document; without this set every
    // scan re-ran the page's whole script list *inside* an active guest call,
    // which invalidates the exec env and surfaces as "guest malloc failed".
    std::unordered_set<int32_t> ran_scripts;
    // Guest-eval nesting depth. A page script that appends a <script> asks the
    // host to evaluate it from inside a live guest call; doing that re-enters
    // wasm_runtime_call_wasm and invalidates the outer exec env ("guest malloc
    // failed", "invalid exec env"). Queue instead, drain at depth 0.
    int guest_depth = 0;
    struct PendingScript { std::string url; int is_module; int32_t handle; };
    std::vector<PendingScript> pending_scripts;
};

Host* g_host = nullptr;

// Subtree roots whose computed styles went stale. The cascade is the expensive
// stage (a framework-sized sheet matches hundreds of rules per node), so a
// mutation records *where* it happened instead of forcing a document-wide
// re-cascade. Nodes live as long as the page (the document owns them, removed
// ones are parked in Host::detached), so these pointers stay valid; the cascade
// drops any root that is no longer attached.
std::vector<Node*> g_dirty_nodes;

// Page extent published by the last layout pass (see layout.h content_height).
float g_doc_content_h = 0;

// The element the page considers focused. The shim owns focus (it is the one that
// routes keys), and paint needs the same answer to draw a caret; publishing it
// here keeps the two from disagreeing. Deliberately *not* an attribute on the
// node: an attribute write marks the subtree dirty and a focus change would cost
// a re-cascade.
Node* g_focus_node = nullptr;

// Script-phase attribution (printed by run_scripts under NW_DEBUG_TIME). The
// phase total on Main_Page was 6.9 s while evals summed to 2.1 s and network to
// 2.7 s; the missing seconds are here, not in QuickJS.
double g_eval_ms = 0;   // inside nw_js_eval, reflow included
double g_boot_ms = 0;   // wasm load + instantiate + nw_js_init + DOM shim
double g_timers_ms = 0; // __nw_run_timers evals
double g_raf_ms = 0;    // __nw_flush_raf evals
double g_ready_ms = 0;  // __nw_dom_ready

// Defined below (module blocklist); nat_fetch/nat_run_script both use it.
bool filter_load_php(const std::string& url, std::string& filtered_url, std::string& stub);
bool module_blocked(const std::string& name);

int intern(Node* n) {
    if (!n) return 0;
    auto it = g_host->handle_of.find(n);
    if (it != g_host->handle_of.end()) return it->second;
    g_host->handles.push_back(n);
    const int h = static_cast<int>(g_host->handles.size()) - 1;
    g_host->handle_of[n] = h;
    return h;
}

Node* node_for(int h) {
    if (!g_host || h < 0 || static_cast<size_t>(h) >= g_host->handles.size()) return nullptr;
    return g_host->handles[static_cast<size_t>(h)];
}

std::string text_of(const Node* n) {
    std::string out;
    for (const auto& c : n->children) {
        if (c->type == NodeType::Text) out += c->text;
        else out += text_of(c.get());
    }
    return out;
}

// ---- HTML serialization ---------------------------------------------------
//
// The shim used to answer innerHTML/outerHTML with text_of(), which drops every
// child element: `div.innerHTML = '<input>'` read back as "" and cloneNode()
// came back empty. jQuery's support probe does exactly that round trip
// (div.cloneNode(true).cloneNode(true).lastChild.checked) and threw a bare
// TypeError, which ResourceLoader swallowed -- that one throw is what kept
// mediawiki.base from ever executing.
bool is_void_tag(const std::string& tag) {
    static const char* const kVoid[] = {"area", "base", "br",  "col",   "embed", "hr",
                                        "img",  "input", "link", "meta", "param", "source",
                                        "track", "wbr"};
    for (const char* v : kVoid) if (tag == v) return true;
    return false;
}

void escape_text(const std::string& in, std::string& out) {
    for (char c : in) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            case '\0': break;
            default: out += c;
        }
    }
}

void escape_attr(const std::string& in, std::string& out) {
    for (char c : in) {
        switch (c) {
            case '&': out += "&amp;"; break;
            case '"': out += "&quot;"; break;
            case '<': out += "&lt;"; break;
            case '>': out += "&gt;"; break;
            default: out += c;
        }
    }
}

void serialize_children(const Node* n, std::string& out);

void serialize_node(const Node* n, bool outer, std::string& out) {
    switch (n->type) {
        case NodeType::Text: escape_text(n->text, out); break;
        case NodeType::Comment: out += "<!--"; out += n->text; out += "-->"; break;
        case NodeType::Doctype: out += "<!DOCTYPE "; out += n->tag.empty() ? "html" : n->tag; out += ">"; break;
        case NodeType::Document: serialize_children(n, out); break;
        case NodeType::Element: {
            const std::string& tag = n->tag;
            if (outer) {
                out += '<';
                out += tag;
                for (const auto& a : n->attrs) {
                    out += ' ';
                    out += a.first;
                    out += "=\"";
                    escape_attr(a.second, out);
                    out += '"';
                }
                out += '>';
            }
            if (!is_void_tag(tag) || !n->children.empty()) {
                serialize_children(n, out);
                if (outer) {
                    out += "</";
                    out += tag;
                    out += '>';
                }
            }
            break;
        }
    }
}

void serialize_children(const Node* n, std::string& out) {
    for (const auto& c : n->children) serialize_node(c.get(), true, out);
}

// Deep/shallow copy of a parsed-DOM subtree. Computed style is deliberately not
// copied: a clone is a new node and the cascade has to run for it.
std::unique_ptr<Node> clone_subtree(const Node* n, bool deep) {
    auto copy = std::make_unique<Node>();
    copy->type = n->type;
    copy->tag = n->tag;
    copy->text = n->text;
    copy->attrs = n->attrs;
    if (deep) {
        for (const auto& c : n->children) {
            auto child = clone_subtree(c.get(), true);
            child->parent = copy.get();
            copy->children.push_back(std::move(child));
        }
    }
    return copy;
}

void collect_scripts(Node* n, std::vector<Node*>& out) {
    if (n->type == NodeType::Element && n->tag == "script") out.push_back(n);
    for (auto& c : n->children) collect_scripts(c.get(), out);
}

void collect_styles(Node* n, std::vector<Node*>& out) {
    if (n->type == NodeType::Element && n->tag == "style") out.push_back(n);
    for (auto& c : n->children) collect_styles(c.get(), out);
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

void content_only_append(Node* parent, std::unique_ptr<Node> child) {
    if (child->type == NodeType::Text && child->text.empty()) return;
    child->parent = parent;
    parent->children.push_back(std::move(child));
}

// ---- selector queries -----------------------------------------------------

std::vector<Node*> query_all(Node* root, const std::string& selector) {
    std::vector<Node*> out;
    if (!root || selector.empty()) return out;
    // `a, b` is one selector list, not one complex selector: ComplexSelector::matches
    // parses a single chain, so a comma list matched nothing and every
    // querySelectorAll('input,button') came back empty (Tab traversal, framework
    // form code). Split at top-level commas and keep document order across all
    // of them.
    std::vector<ComplexSelector> sels;
    int depth = 0;
    std::string cur;
    for (char c : selector) {
        if (c == '(' || c == '[') ++depth;
        if (c == ')' || c == ']') --depth;
        if (c == ',' && depth == 0) {
            if (!cur.empty()) {
                ComplexSelector s;
                s.text = cur;
                sels.push_back(std::move(s));
                cur.clear();
            }
            continue;
        }
        cur += c;
    }
    if (!cur.empty()) {
        ComplexSelector s;
        size_t a = cur.find_first_not_of(" \t\n\r");
        size_t b = cur.find_last_not_of(" \t\n\r");
        s.text = (a == std::string::npos) ? std::string() : cur.substr(a, b - a + 1);
        if (!s.text.empty()) sels.push_back(std::move(s));
    }
    std::vector<Node*> stack{root};
    // Pre-order so results come back in document order.
    std::vector<Node*> order;
    while (!stack.empty()) {
        Node* n = stack.back();
        stack.pop_back();
        if (n->type == NodeType::Element) order.push_back(n);
        for (auto it = n->children.rbegin(); it != n->children.rend(); ++it) stack.push_back(it->get());
    }
    for (Node* n : order) {
        for (const ComplexSelector& sel : sels) {
            if (sel.matches(n)) {
                out.push_back(n);
                break;
            }
        }
    }
    return out;
}

// Puts `node` back under `parent`, moving it out of wherever it lives now.
void attach(Node* parent, Node* node) {
    if (!parent || !node || parent == node) return;
    if (node->parent == parent) return;
    // Already in the tree: move it out of its old parent.
    std::function<std::unique_ptr<Node>(Node*)> extract = [&](Node* p) -> std::unique_ptr<Node> {
        for (auto it = p->children.begin(); it != p->children.end(); ++it) {
            if (it->get() == node) {
                std::unique_ptr<Node> owned = std::move(*it);
                p->children.erase(it);
                return owned;
            }
            if (auto deep = extract(it->get())) return deep;
        }
        return nullptr;
    };
    if (node->parent) {
        if (auto owned = extract(node->parent)) {
            owned->parent = parent;
            parent->children.push_back(std::move(owned));
            return;
        }
    }
    for (auto it = g_host->detached.begin(); it != g_host->detached.end(); ++it) {
        if (it->get() == node) {
            std::unique_ptr<Node> owned = std::move(*it);
            g_host->detached.erase(it);
            owned->parent = parent;
            parent->children.push_back(std::move(owned));
            return;
        }
    }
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

int32_t nat_fetch(wasm_exec_env_t, char* url, char* buf, int32_t max) {
    if (!url || !buf || max <= 1) return -1;
    std::string body;
    std::string err;
    // The shim fetches script sources through this call too (XMLHttpRequest and
    // its own loader), so the module filter has to apply here as well.
    std::string stub;
    std::string filtered;
    if (!filter_load_php(url, filtered, stub)) {
        if (std::getenv("NW_DEBUG_TIME")) std::fprintf(stderr, "blocked %s\n", url);
        return copy_out(stub, buf, max);
    }
    if (std::getenv("NW_DEBUG_NET")) std::fprintf(stderr, "fetch %.120s\n", url);
    if (!fetch_url(filtered, body, err)) {
        if (g_host) g_host->logs += std::string("fetch failed ") + url + ": " + err + "\n";
        return -1;
    }
    return copy_out(body, buf, max);
}

int32_t nat_query_count(wasm_exec_env_t, char* sel) {
    if (!g_host || !sel) return 0;
    return static_cast<int32_t>(query_all(g_host->doc, sel).size());
}

int32_t nat_query_at(wasm_exec_env_t, char* sel, int32_t index) {
    if (!g_host || !sel || index < 0) return 0;
    const std::vector<Node*> all = query_all(g_host->doc, sel);
    if (static_cast<size_t>(index) >= all.size()) return 0;
    return intern(all[static_cast<size_t>(index)]);
}

// Scoped queries. query_all() already takes a root, but the shim used to call
// the document-wide natives for element.querySelector too, so
// `#vector-appearance.querySelectorAll('div')` returned every div on the page.
// Vector's clientPreferences resolves its containers with element-scoped
// selectors, found nothing consistent and built no controls.
int32_t nat_query_count_within(wasm_exec_env_t, int32_t h, char* sel) {
    Node* root = h ? node_for(h) : (g_host ? g_host->doc : nullptr);
    if (!root || !sel) return 0;
    return static_cast<int32_t>(query_all(root, sel).size());
}

int32_t nat_query_at_within(wasm_exec_env_t, int32_t h, char* sel, int32_t index) {
    Node* root = h ? node_for(h) : (g_host ? g_host->doc : nullptr);
    if (!root || !sel || index < 0) return 0;
    const std::vector<Node*> all = query_all(root, sel);
    if (static_cast<size_t>(index) >= all.size()) return 0;
    return intern(all[static_cast<size_t>(index)]);
}

// Element.matches(): the node itself against a complex selector. Testing via
// the parent's descendant list keeps one matcher for both paths.
int32_t nat_matches(wasm_exec_env_t, int32_t h, char* sel) {
    Node* n = node_for(h);
    if (!n || !sel) return 0;
    if (!n->parent) {
        const std::vector<Node*> all = query_all(n, sel);
        for (Node* m : all) if (m == n) return 1;
        return 0;
    }
    const std::vector<Node*> all = query_all(n->parent, sel);
    for (Node* m : all) if (m == n) return 1;
    return 0;
}

int32_t nat_tag(wasm_exec_env_t, int32_t h, char* buf, int32_t max) {
    Node* n = node_for(h);
    if (!n) return copy_out("#document", buf, max);
    return copy_out(n->tag, buf, max);
}

int32_t nat_parent(wasm_exec_env_t, int32_t h) {
    Node* n = node_for(h);
    if (!n || !n->parent) return 0;
    Node* p = n->parent;
    while (p && p->type != NodeType::Element && p->parent) p = p->parent;
    return intern(p);
}

int32_t nat_child_count(wasm_exec_env_t, int32_t h) {
    Node* n = node_for(h);
    if (!n) return 0;
    int count = 0;
    for (const auto& c : n->children)
        if (c->type == NodeType::Element) ++count;
    return count;
}

// Child enumeration over *all* node types (childNodes / firstChild), as
// opposed to nw_child_count/nw_child, which only count elements (children).
int32_t nat_node_count(wasm_exec_env_t, int32_t h) {
    Node* n = node_for(h);
    return n ? static_cast<int32_t>(n->children.size()) : 0;
}

int32_t nat_node_at(wasm_exec_env_t, int32_t h, int32_t index) {
    Node* n = node_for(h);
    if (!n || index < 0 || static_cast<size_t>(index) >= n->children.size()) return 0;
    return intern(n->children[static_cast<size_t>(index)].get());
}

int32_t nat_node_type(wasm_exec_env_t, int32_t h) {
    Node* n = node_for(h);
    if (!n) return 0;
    switch (n->type) {
        case NodeType::Document: return 9;
        case NodeType::Element: return 1;
        case NodeType::Text: return 3;
        case NodeType::Comment: return 8;
        case NodeType::Doctype: return 10;
    }
    return 0;
}

int32_t nat_child(wasm_exec_env_t, int32_t h, int32_t index) {
    Node* n = node_for(h);
    if (!n || index < 0) return 0;
    int seen = 0;
    for (const auto& c : n->children) {
        if (c->type != NodeType::Element) continue;
        if (seen++ == index) return intern(c.get());
    }
    return 0;
}

int32_t nat_create(wasm_exec_env_t, int32_t parent_h, char* tag) {
    if (!g_host || !tag) return 0;
    auto node = std::make_unique<Node>();
    // Two sentinel tags let the shim mint node types createElement cannot name:
    // text nodes (createTextNode) and document fragments (fragments are
    // child-only containers, which is exactly what a Document node serializes
    // as). Without them `document.createTextNode(x)` produced a plain JS object
    // that no native call understood, so jQuery's fragment building silently
    // appended nothing.
    if (std::strcmp(tag, "#text") == 0) {
        node->type = NodeType::Text;
    } else if (std::strcmp(tag, "#fragment") == 0) {
        // Child-only container: a Document node serializes as its children.
        // The tag stays set so the shim can tell it apart from the real
        // document (whose tag is empty).
        node->type = NodeType::Document;
        node->tag = tag;
    } else {
        node->type = NodeType::Element;
        node->tag = tag;
    }
    Node* raw = node.get();
    g_host->detached.push_back(std::move(node));
    (void)parent_h;
    return intern(raw);
}

int32_t nat_append(wasm_exec_env_t, int32_t parent_h, int32_t child_h) {
    Node* p = node_for(parent_h);
    Node* c = node_for(child_h);
    if (!p || !c || p == c) return 0;
    attach(p, c);
    mark_node_dirty(p);
    mark_layout_dirty();
    return 1;
}

// insertBefore with a real position. The shim used to route insertBefore to
// appendChild, so `parent.insertBefore(newNode, refNode)` put the node at the
// end of its siblings; `after()`/`replaceWith()` (used by Vector's portlet and
// client-preference builders) need the ordered version.
int32_t nat_insert(wasm_exec_env_t, int32_t parent_h, int32_t child_h, int32_t ref_h) {
    Node* p = node_for(parent_h);
    Node* c = node_for(child_h);
    if (!p || !c || p == c) return 0;
    Node* ref = node_for(ref_h);
    if (!ref || ref->parent != p) {
        attach(p, c);
        mark_node_dirty(p);
        mark_layout_dirty();
        return 1;
    }
    // Detach first so the node can move within the same parent.
    std::function<std::unique_ptr<Node>(Node*)> extract = [&](Node* from) -> std::unique_ptr<Node> {
        for (auto it = from->children.begin(); it != from->children.end(); ++it) {
            if (it->get() == c) {
                std::unique_ptr<Node> owned = std::move(*it);
                from->children.erase(it);
                return owned;
            }
            if (auto deep = extract(it->get())) return deep;
        }
        return nullptr;
    };
    std::unique_ptr<Node> owned = c->parent ? extract(c->parent) : nullptr;
    if (!owned) {
        for (auto it = g_host->detached.begin(); it != g_host->detached.end(); ++it) {
            if (it->get() == c) {
                owned = std::move(*it);
                g_host->detached.erase(it);
                break;
            }
        }
    }
    if (!owned) return 0;
    owned->parent = p;
    for (auto it = p->children.begin(); it != p->children.end(); ++it) {
        if (it->get() == ref) {
            p->children.insert(it, std::move(owned));
            mark_node_dirty(p);
            mark_layout_dirty();
            return 1;
        }
    }
    p->children.push_back(std::move(owned));
    mark_node_dirty(p);
    mark_layout_dirty();
    return 1;
}

void nat_remove(wasm_exec_env_t, int32_t h) {
    Node* n = node_for(h);
    if (!n || !n->parent) return;
    mark_layout_dirty();
    // The container's child list changed: that is the subtree whose styles can
    // differ (its own :empty/:first-child, its remaining children's :nth-child).
    mark_node_dirty(n->parent);
    std::function<void(Node*)> detach_from = [&](Node* p) {
        for (auto it = p->children.begin(); it != p->children.end(); ++it) {
            if (it->get() == n) {
                std::unique_ptr<Node> owned = std::move(*it);
                p->children.erase(it);
                owned->parent = nullptr;
                g_host->detached.push_back(std::move(owned));
                return;
            }
            detach_from(it->get());
        }
    };
    detach_from(n->parent);
}

int32_t nat_has_attr(wasm_exec_env_t, int32_t h, char* key) {
    Node* n = node_for(h);
    if (!n || !key) return 0;
    for (const auto& a : n->attrs)
        if (a.first == key) return 1;
    return 0;
}

int32_t nat_get_attr(wasm_exec_env_t, int32_t h, char* key, char* buf, int32_t max) {
    Node* n = node_for(h);
    return copy_out(n && key ? n->get_attr(key) : std::string(), buf, max);
}

void nat_set_attr(wasm_exec_env_t, int32_t h, char* key, char* val) {
    Node* n = node_for(h);
    if (!n || !key) return;
    mark_layout_dirty();
    // Attributes drive selectors, so the element's *siblings* can change matches
    // too (`+`, `~`, `:nth-child`); the parent's subtree is the safe unit.
    mark_node_dirty(n->parent ? n->parent : n);
    const char* value = val ? val : "";
    if (std::strcmp(key, "class") == 0 || true) {
        for (auto& a : n->attrs) {
            if (a.first == key) {
                a.second = value;
                return;
            }
        }
        n->attrs.emplace_back(key, value);
    }
}

void nat_remove_attr(wasm_exec_env_t, int32_t h, char* key) {
    Node* n = node_for(h);
    if (!n || !key) return;
    mark_layout_dirty();
    mark_node_dirty(n->parent ? n->parent : n);
    for (auto it = n->attrs.begin(); it != n->attrs.end(); ++it) {
        if (it->first == key) {
            n->attrs.erase(it);
            break;
        }
    }
}

int32_t nat_get_text(wasm_exec_env_t, int32_t h, char* buf, int32_t max) {
    Node* n = node_for(h);
    return copy_out(n ? text_of(n) : std::string(), buf, max);
}

void nat_set_text(wasm_exec_env_t, int32_t h, char* val) {
    Node* n = node_for(h);
    if (!n) return;
    mark_layout_dirty();
    mark_node_dirty(n);
    n->children.clear();
    auto t = std::make_unique<Node>();
    t->type = NodeType::Text;
    t->text = val ? val : "";
    t->parent = n;
    n->children.push_back(std::move(t));
}

int32_t nat_get_html(wasm_exec_env_t, int32_t h, int32_t outer, char* buf, int32_t max) {
    Node* n = node_for(h);
    if (!n) return copy_out(std::string(), buf, max);
    std::string out;
    // innerHTML on the document is the whole document; outerHTML on it is "",
    // matching a browser (the document has no start tag).
    serialize_node(n, outer != 0, out);
    return copy_out(out, buf, max);
}

// cloneNode(deep): the new subtree is detached, so it lives in Host::detached
// until the page appends it somewhere.
int32_t nat_clone(wasm_exec_env_t, int32_t h, int32_t deep) {
    Node* n = node_for(h);
    if (!n) return 0;
    auto copy = clone_subtree(n, deep != 0);
    Node* raw = copy.get();
    g_host->detached.push_back(std::move(copy));
    return intern(raw);
}

void nat_set_html(wasm_exec_env_t, int32_t h, char* html) {
    Node* n = node_for(h);
    if (!n || !html) return;
    mark_layout_dirty();
    mark_node_dirty(n);
    auto parsed = parse_html(html);
    // A fragment that *starts* with <style> is placed under the implied <head>
    // by the tree builder, so taking only body children dropped it. Carbon's ad
    // markup is exactly that shape (a <style> block followed by the ad) and its
    // CSS is what makes the ad a flex row, so take head children first.
    std::vector<std::unique_ptr<Node>> moved;
    std::function<void(Node*)> harvest = [&](Node* parent) {
        for (auto& c : parent->children) {
            if (c->type == NodeType::Element && (c->tag == "head" || c->tag == "body" || c->tag == "html")) {
                harvest(c.get());
            } else {
                moved.push_back(std::move(c));
            }
        }
        parent->children.clear();
    };
    harvest(parsed.get());
    n->children.clear();
    for (auto& child : moved) {
        if (child->type == NodeType::Element) {
            child->parent = n;
            n->children.push_back(std::move(child));
        } else if (child->type == NodeType::Text && !child->text.empty()) {
            child->parent = n;
            n->children.push_back(std::move(child));
        }
    }
}

// ---- reflow plumbing -----------------------------------------------------
// Layout is expensive and the DOM may change many times while scripts run, so a
// mutation only marks the document dirty. The next geometry read (or the final
// paint) asks the host to re-cascade and re-lay-out, which is the same
// forced-synchronous-layout contract a browser gives a script.
namespace {
std::function<void()> g_reflow;
bool g_layout_dirty = false;
void flush_layout() {
    if (!g_layout_dirty || !g_reflow) return;
    g_layout_dirty = false;   // clear first: the hook must not re-enter
    g_reflow();
}
}  // namespace


void nat_set_style(wasm_exec_env_t, int32_t h, char* prop, char* val) {
    Node* n = node_for(h);
    if (n && prop && val) {
        // `scrollTop = n`: the offset lives on the node so it survives the
        // re-cascade, and the next layout clamps it to the scrollable extent.
        if (std::strcmp(prop, "__nw_scroll_top") == 0 || std::strcmp(prop, "__nw_scroll_left") == 0) {
            const float v = static_cast<float>(std::atof(val));
            if (std::strcmp(prop, "__nw_scroll_top") == 0) n->scroll_y = v;
            else n->scroll_x = v;
            mark_layout_dirty();
            return;
        }
        n->style_override[prop] = val;
        mark_node_dirty(n);
        mark_layout_dirty();
    }
}

int32_t nat_get_style(wasm_exec_env_t, int32_t h, char* prop, char* buf, int32_t max) {
    Node* n = node_for(h);
    if (!n || !prop) return copy_out("", buf, max);
    // `__nw_rect` is the geometry channel: "x,y,w,h" from the last layout pass,
    // laying out first if a mutation is pending. It rides the existing
    // style-get native so the wasm guest needs no new import.
    // `__nw_scroll` is "scrollTop,scrollHeight,clientWidth,clientHeight" for the
    // element's own scroll port; for the document it reports the page extent, so
    // documentElement.scrollHeight is the real page length even when
    // `html{height:100%}` pins the root box to the viewport.
    if (std::strcmp(prop, "__nw_scroll") == 0) {
        flush_layout();
        char out[96];
        float scroll_h = n->scroll_h > 0 ? n->scroll_h : n->box_h;
        float client_h = n->client_h > 0 ? n->client_h : n->box_h;
        // The document element and <body> both report the page extent (the
        // document node itself is their parent, so compare by structure, not by
        // a null parent pointer).
        const bool page_level =
            n->parent == nullptr || n->parent->type == NodeType::Document ||
            (n->parent->parent && n->parent->parent->type == NodeType::Document);
        if (page_level) {
            if (g_doc_content_h > 0) scroll_h = std::max(scroll_h, g_doc_content_h);
            client_h = static_cast<float>(g_viewport_height);
        }
        std::snprintf(out, sizeof(out), "%.2f,%.2f,%.2f,%.2f", n->scroll_y, scroll_h,
                      n->client_w > 0 ? n->client_w : n->box_w, client_h);
        return copy_out(out, buf, max);
    }
    if (std::strcmp(prop, "__nw_rect") == 0) {
        flush_layout();
        char out[96];
        std::snprintf(out, sizeof(out), "%.2f,%.2f,%.2f,%.2f", n->box_x, n->box_y, n->box_w,
                      n->box_h);
        return copy_out(out, buf, max);
    }
    // Scroll geometry rides the same native: scrollTop, scrollHeight,
    // clientWidth, clientHeight. Layout fills these, so a script sees the extent
    // it can scroll and the visible size, not zeros.
    if (std::strcmp(prop, "__nw_scroll") == 0) {
        flush_layout();
        char out[128];
        std::snprintf(out, sizeof(out), "%.2f,%.2f,%.2f,%.2f", n->scroll_y, n->scroll_h,
                      n->client_w, n->client_h);
        return copy_out(out, buf, max);
    }
    auto it = n->computed_style.find(prop);
    if (it != n->computed_style.end()) return copy_out(it->second, buf, max);
    auto ov = n->style_override.find(prop);
    if (ov != n->style_override.end()) return copy_out(ov->second, buf, max);
    return copy_out("", buf, max);
}

std::string guest_error() {
    if (!g_host || !g_host->inst) return "no js engine";
    uint32_t addr = 0;
    uint32_t len = 0;
    std::string e;
    if (!g_host->inst->call("malloc", {4096}, addr, e) || !addr) return "js error";
    std::string out;
    if (g_host->inst->call("nw_js_last_error", {addr, 4096}, len, e) && len < 4096) {
        if (const char* p = static_cast<const char*>(g_host->inst->mem_ptr(addr))) out.assign(p, len);
    }
    uint32_t ignored = 0;
    g_host->inst->call("free", {addr}, ignored, e);
    return out;
}

bool eval_classic_impl(const std::string& code, const std::string& label);

bool eval_classic(const std::string& src, const std::string& label) {
    // Module blocklist, applied at the last gate: whichever path fetched the
    // payload (script element, drain queue, XHR), a load.php bundle whose modules
    // are all blocked is replaced by a ready-state stub instead of being
    // executed. ext.centralNotice alone is 722 KB and 2.2 s of eval here.
    std::string blocked_stub;
    std::string unused_filtered;
    if (label.find("load.php") != std::string::npos &&
        !filter_load_php(label, unused_filtered, blocked_stub) && !blocked_stub.empty()) {
        if (std::getenv("NW_DEBUG_TIME")) std::fprintf(stderr, "skipped eval %s\n", label.substr(0, 100).c_str());
        return eval_classic_impl(blocked_stub, "<blocked-modules>");
    }
    return eval_classic_impl(src, label);
}

bool eval_classic_impl(const std::string& code, const std::string& label) {
    const auto t0 = std::chrono::steady_clock::now();
    struct EvalTimer {
        std::chrono::steady_clock::time_point t0;
        const std::string& label;
        size_t bytes;
        ~EvalTimer() {
            const auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                std::chrono::steady_clock::now() - t0).count();
            g_eval_ms += static_cast<double>(ms);
            if (!std::getenv("NW_DEBUG_PHASE")) return;
            if (std::getenv("NW_DEBUG_PHASE_ALL") || ms >= 20)
                std::fprintf(stderr, "eval-time %5lld ms  %7zu B  %s\n", (long long)ms, bytes,
                             label.substr(0, 80).c_str());
        }
    } eval_timer{t0, label, code.size()};
    if (std::getenv("NW_DEBUG_PHASE"))
        std::fprintf(stderr, "eval %zu %s\n", code.size(), label.substr(0, 100).c_str());
    if (!g_host || !g_host->inst) return false;
    uint32_t rc = 0;
    std::string err;
    if (std::getenv("NW_JS_DEBUG")) {
        static int script_no = 0;
        std::fprintf(stderr, "nordwind: eval start label=%s len=%zu head=%.80s\n", label.c_str(),
                     code.size(), code.c_str());
        char path[64];
        std::snprintf(path, sizeof(path), "/tmp/nw_script_%03d.js", script_no++);
        std::ofstream out(path, std::ios::binary);
        out.write(code.data(), static_cast<std::streamsize>(code.size()));
    }
    ++g_host->guest_depth;
    const bool called = g_host->inst->call_with_strings("nw_js_eval", code, label, rc, err);
    --g_host->guest_depth;
    if (!called) {
        g_host->logs += "eval failed: " + err + "\n";
        ++g_host->errors;
        return false;
    }
    if (rc == 0) return true;
    if (std::getenv("NW_JS_DEBUG"))
        std::fprintf(stderr, "nordwind: eval failed label=%s len=%zu head=%.200s\n", label.c_str(),
                     code.size(), code.c_str());
    g_host->logs += "script error (" + label + "): " + guest_error() + "\n";
    ++g_host->errors;
    return false;
}

// Every eval the host issues itself counts as an active guest call. Without
// this, a <script> the page appends (or a fetch the loader starts) from inside
// that eval looks like a depth-0 call and nat_run_script re-enters wasm, which
// WAMR rejects with "guest malloc failed" and "invalid exec env". That is what
// left ResourceLoader modules stuck in 'executing'/'loading'.
bool eval_from_host(WasmInstance* inst, const std::string& code, const std::string& label,
                    uint32_t& rc, std::string& err) {
    if (!inst) return false;
    if (g_host) ++g_host->guest_depth;
    const bool ok = inst->call_with_strings("nw_js_eval", code, label, rc, err);
    if (g_host) --g_host->guest_depth;
    return ok;
}

bool eval_module(const std::string& code, const std::string& label) {
    if (std::getenv("NW_DEBUG_PHASE"))
        std::fprintf(stderr, "eval-mod %zu %s\n", code.size(), label.substr(0, 100).c_str());
    if (!g_host || !g_host->inst) return false;
    if (!g_host->inst->has_function("nw_js_eval_module")) {
        g_host->logs += "module support missing from js engine build\n";
        ++g_host->errors;
        return false;
    }
    uint32_t rc = 0;
    std::string err;
    ++g_host->guest_depth;
    const bool called = g_host->inst->call_with_strings("nw_js_eval_module", code, label, rc, err);
    --g_host->guest_depth;
    if (!called) {
        g_host->logs += "module eval failed: " + err + "\n";
        ++g_host->errors;
        return false;
    }
    if (rc == 0) return true;
    if (std::getenv("NW_JS_DEBUG"))
        std::fprintf(stderr, "nordwind: module failed label=%s len=%zu head=%.200s\n", label.c_str(),
                     code.size(), code.c_str());
    g_host->logs += "module error (" + label + "): " + guest_error() + "\n";
    ++g_host->errors;
    return false;
}

// Script element inserted by page code (webpack chunk loading, analytics, ...).
int32_t nat_viewport(wasm_exec_env_t, int32_t which) {
    return which == 1 ? static_cast<int32_t>(g_viewport_height)
                      : static_cast<int32_t>(g_viewport_width);
}

// Host-level diagnostics from page JS: prints immediately to stderr so an
// initialisation failure is visible even when the page never paints. This is the
// Phase 0 channel; console.log stays in host.logs.
// ---- page WebAssembly ---------------------------------------------------
// Instances created by `WebAssembly.instantiate` in the shim, addressed by a
// small integer id. Bytes never cross the guest boundary as bytes: the shim
// hands over a latin-1 string (one char per byte) and reads memory back the same
// way, because QuickJS strings are the only channel the sandbox exposes.
std::vector<std::unique_ptr<PageModule>>& page_modules() {
    static std::vector<std::unique_ptr<PageModule>> v;
    return v;
}

// Bytes a page hands to `WebAssembly.instantiate` arrive one at a time (the
// sandbox has no way to expose a JS typed array's storage), so they collect in a
// host blob and the module is loaded from it in one call.
std::vector<std::string>& wasm_blobs() {
    static std::vector<std::string> v;
    return v;
}

// Binary fetch: a Response's arrayBuffer() needs bytes, and the text channel
// (JS strings) cannot carry them. The body lands in a blob and the shim pulls it
// a byte at a time.
int32_t nat_fetch_blob(wasm_exec_env_t, char* url) {
    if (!url) return -1;
    std::string body, err, stub, filtered;
    if (!filter_load_php(url, filtered, stub)) return -1;
    if (std::getenv("NW_DEBUG_NET")) std::fprintf(stderr, "fetch-bin %s\n", url);
    if (!fetch_url(filtered, body, err)) {
        if (g_host) g_host->logs += std::string("fetch failed ") + url + ": " + err + "\n";
        return -1;
    }
    wasm_blobs().emplace_back(std::move(body));
    return static_cast<int32_t>(wasm_blobs().size()) - 1;
}

int32_t nat_blob_len(wasm_exec_env_t, int32_t id) {
    if (id < 0 || static_cast<size_t>(id) >= wasm_blobs().size()) return -1;
    return static_cast<int32_t>(wasm_blobs()[static_cast<size_t>(id)].size());
}

int32_t nat_blob_u8(wasm_exec_env_t, int32_t id, int32_t off) {
    if (id < 0 || static_cast<size_t>(id) >= wasm_blobs().size()) return -1;
    const std::string& b = wasm_blobs()[static_cast<size_t>(id)];
    if (off < 0 || static_cast<size_t>(off) >= b.size()) return -1;
    return static_cast<unsigned char>(b[static_cast<size_t>(off)]);
}

int32_t nat_blob_new(wasm_exec_env_t, int32_t len) {
    if (len < 0 || len > (64 << 20)) return -1;
    wasm_blobs().emplace_back(std::string(static_cast<size_t>(len), '\0'));
    return static_cast<int32_t>(wasm_blobs().size()) - 1;
}

int32_t nat_blob_set(wasm_exec_env_t, int32_t id, int32_t off, int32_t byte) {
    if (id < 0 || static_cast<size_t>(id) >= wasm_blobs().size()) return -1;
    std::string& b = wasm_blobs()[static_cast<size_t>(id)];
    if (off < 0 || static_cast<size_t>(off) >= b.size()) return -1;
    b[static_cast<size_t>(off)] = static_cast<char>(byte & 0xff);
    return 1;
}

int32_t nat_wasm_load(wasm_exec_env_t, int32_t blob, char* errbuf, int32_t errmax) {
    std::string err;
    if (blob < 0 || static_cast<size_t>(blob) >= wasm_blobs().size()) return -1;
    auto mod = PageModule::load(wasm_blobs()[static_cast<size_t>(blob)], err);
    wasm_blobs()[static_cast<size_t>(blob)].clear();
    if (!mod) {
        if (g_host) g_host->logs += "wasm: " + err + "\n";
        copy_out(err, errbuf, errmax);
        return -1;
    }
    page_modules().push_back(std::move(mod));
    return static_cast<int32_t>(page_modules().size()) - 1;
}

PageModule* page_module(int32_t id) {
    if (id < 0 || static_cast<size_t>(id) >= page_modules().size()) return nullptr;
    return page_modules()[static_cast<size_t>(id)].get();
}

int32_t nat_wasm_has(wasm_exec_env_t, int32_t id, char* name) {
    PageModule* m = page_module(id);
    return m && name ? (m->has_function(name) ? 1 : 0) : 0;
}

int32_t nat_wasm_mem_size(wasm_exec_env_t, int32_t id) {
    PageModule* m = page_module(id);
    return m ? static_cast<int32_t>(m->mem_size()) : 0;
}

// One byte at a time, because that is all a JS Proxy needs: the page's glue
// touches memory in small windows (a query, a JSON result), and syncing whole
// megabytes per access would cost more than the per-byte calls do.
int32_t nat_wasm_mem_u8(wasm_exec_env_t, int32_t id, int32_t addr) {
    PageModule* m = page_module(id);
    if (!m || addr < 0) return -1;
    unsigned char b = 0;
    return m->mem_read(static_cast<uint32_t>(addr), &b, 1) ? static_cast<int32_t>(b) : -1;
}

int32_t nat_wasm_mem_set_u8(wasm_exec_env_t, int32_t id, int32_t addr, int32_t v) {
    PageModule* m = page_module(id);
    if (!m || addr < 0) return -1;
    const unsigned char b = static_cast<unsigned char>(v & 0xff);
    return m->mem_write(static_cast<uint32_t>(addr), &b, 1) ? 1 : -1;
}

int32_t nat_wasm_call(wasm_exec_env_t, int32_t id, char* name, int32_t a0, int32_t a1,
                      int32_t a2, int32_t a3, int32_t a4, int32_t a5) {
    PageModule* m = page_module(id);
    if (!m || !name) return 0;
    const uint32_t args[6] = {static_cast<uint32_t>(a0), static_cast<uint32_t>(a1),
                              static_cast<uint32_t>(a2), static_cast<uint32_t>(a3),
                              static_cast<uint32_t>(a4), static_cast<uint32_t>(a5)};
    uint32_t result = 0;
    std::string err;
    // WAMR keeps exactly one exec env per thread (its hardware-bound-check path
    // stores it in TLS and refuses a second one), so calling a page module from
    // inside the JS module's native would trap with "invalid exec env". Hand the
    // call to a worker thread: the TLS there is empty, the JS thread is blocked
    // for the duration, and nothing runs concurrently.
    // Always on a worker thread: this native only ever runs from inside the guest
    // JS call, where WAMR already owns the thread's exec env.
    bool ok = false;
    std::thread t([&] {
        // The hardware-bound-check path needs this thread's signal environment;
        // a fresh thread has none and WAMR answers "thread signal env not inited".
        const bool env_ok = wasm_runtime_init_thread_env();
        ok = m->call(name, args, 6, result, err);
        if (env_ok) wasm_runtime_destroy_thread_env();
    });
    t.join();
    if (std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "wasm-call %s ok=%d result=%u a0=%u a1=%u %s\n", name, (int)ok, result,
                     args[0], args[1], err.c_str());
    if (!ok) {
        if (g_host) g_host->logs += std::string("wasm call ") + name + ": " + err + "\n";
        return 0;
    }
    return static_cast<int32_t>(result);
}

int32_t nat_focus_mark(wasm_exec_env_t, int32_t h) {
    g_focus_node = node_for(h);
    return 0;
}

int32_t nat_diag(wasm_exec_env_t, char* msg) {
    if (msg) std::fprintf(stderr, "[js] %s\n", msg);
    return 0;
}

// ---- module blocklist -----------------------------------------------------
// NW_BLOCK_MODULES="ext.centralNotice.*,ext.visualEditor.*" drops modules from
// ResourceLoader requests before they are fetched. Vector loads feature bundles
// that never reach the page -- ext.centralNotice alone is 790 KB and 2.6 s of
// eval on Main_Page (65% of all script time) -- which is what a browser with
// those features disabled also skips. Blocked modules answer with a ready-state
// stub so dependents resolve instead of hanging.
bool module_blocked(const std::string& name) {
    static const std::string pats = [] {
        const char* e = std::getenv("NW_BLOCK_MODULES");
        return std::string(e ? e : "");
    }();
    if (pats.empty()) return false;
    size_t i = 0;
    while (i <= pats.size()) {
        size_t comma = pats.find(',', i);
        std::string pat = pats.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
        while (!pat.empty() && pat.front() == ' ') pat.erase(pat.begin());
        while (!pat.empty() && pat.back() == ' ') pat.pop_back();
        if (!pat.empty()) {
            if (pat.back() == '*') {
                if (name.compare(0, pat.size() - 1, pat, 0, pat.size() - 1) == 0) return true;
            } else if (name == pat) {
                return true;
            }
        }
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    return false;
}

// Rewrites a load.php request to the allowed modules. Returns false when every
// requested module is blocked, after filling `stub` with a ready-state payload.
bool filter_load_php(const std::string& url, std::string& filtered_url, std::string& stub) {
    // The contract is "filtered_url is what to fetch". Leaving it empty on the
    // pass-through path made every *nested module import* fetch "" and fail
    // with curl's URL_MALFORMAT ("bad/illegal format or missing URL"): a page's
    // top-level scripts loaded, then the first `import` threw and the whole
    // module graph was dead — Bootstrap's docs ran with no JS at all, so its
    // dialogs and tabs never initialised.
    filtered_url = url;
    if (url.find("load.php") == std::string::npos) return true;
    const size_t m = url.find("modules=");
    if (m == std::string::npos) return true;
    size_t end = url.find('&', m);
    if (end == std::string::npos) end = url.size();
    std::string raw = url.substr(m + 8, end - (m + 8));

    // Decode the few separators ResourceLoader uses, then split on '|' groups.
    std::string dec;
    for (size_t i = 0; i < raw.size(); ++i) {
        if (raw[i] == '%' && i + 2 < raw.size()) {
            const std::string hex = raw.substr(i + 1, 2);
            const int v = std::stoi(hex, nullptr, 16);
            dec.push_back(static_cast<char>(v));
            i += 2;
        } else if (raw[i] == '+') {
            dec.push_back(' ');
        } else {
            dec.push_back(raw[i]);
        }
    }
    std::vector<std::string> kept;
    std::vector<std::string> blocked_names;
    size_t pos = 0;
    while (pos <= dec.size()) {
        const size_t bar = dec.find('|', pos);
        const std::string group = dec.substr(pos, bar == std::string::npos ? std::string::npos : bar - pos);
        if (!group.empty()) {
            // ResourceLoader writes a group as `prefix.first,second,...` where the
            // first entry carries the whole module name and the rest are relative
            // to the prefix up to its last dot: `ext.centralNotice.display,
            // geoIP,...` means ext.centralNotice.display and
            // ext.centralNotice.geoIP. Splitting at the *first* dot ("ext.") made
            // every blocked pattern miss.
            std::vector<std::string> names;
            size_t np = 0;
            while (np <= group.size()) {
                const size_t comma = group.find(',', np);
                names.push_back(group.substr(np, comma == std::string::npos ? std::string::npos : comma - np));
                if (comma == std::string::npos) break;
                np = comma + 1;
            }
            std::string prefix;
            if (!names.empty()) {
                const size_t dot = names[0].rfind('.');
                if (dot != std::string::npos) prefix = names[0].substr(0, dot + 1);
            }
            std::vector<std::string> keep_full;
            for (size_t i = 0; i < names.size(); ++i) {
                if (names[i].empty()) continue;
                const std::string full = i == 0 ? names[i] : prefix + names[i];
                if (module_blocked(full)) blocked_names.push_back(full);
                else keep_full.push_back(full);
            }
            if (!keep_full.empty()) {
                std::string g = keep_full[0];
                for (size_t i = 1; i < keep_full.size(); ++i) {
                    g += ',';
                    g += (prefix.size() && keep_full[i].compare(0, prefix.size(), prefix) == 0)
                             ? keep_full[i].substr(prefix.size())
                             : keep_full[i];
                }
                kept.push_back(g);
            }
        }
        if (bar == std::string::npos) break;
        pos = bar + 1;
    }

    std::string enc;
    for (size_t i = 0; i < kept.size(); ++i) {
        const std::string& g = kept[i];
        if (i) enc += "%7C";
        std::string part;
        for (char c : g) {
            if (c == ',') part += "%2C";
            else part += c;
        }
        enc += part;
    }
    filtered_url = url.substr(0, m + 8) + enc + url.substr(end);
    return true;
}

int32_t nat_run_script(wasm_exec_env_t, char* url, int32_t is_module, int32_t handle) {
    if (!g_host || !url) return -1;
    if (handle && g_host->ran_scripts.count(handle)) return 0;
    if (handle) g_host->ran_scripts.insert(handle);
    if (g_host->guest_depth > 0) {
        // Queued, not evaluated: see Host::guest_depth.
        g_host->pending_scripts.push_back({url, static_cast<int>(is_module), handle});
        return 0;
    }
    std::string body;
    std::string err;
    std::string stub;
    std::string filtered;
    if (!filter_load_php(url, filtered, stub)) {
        if (std::getenv("NW_DEBUG_TIME")) std::fprintf(stderr, "blocked %s\n", url);
        const bool ok = eval_classic(stub, "<blocked-modules>");
        return ok ? 0 : 1;
    }
    const std::string& target = filtered;
    if (target != url && std::getenv("NW_DEBUG_TIME"))
        std::fprintf(stderr, "filtered %s -> %s\n", url, target.c_str());
    if (!fetch_url(target, body, err)) {
        g_host->logs += std::string("fetch failed ") + url + ": " + err + "\n";
        return -1;
    }
    const bool ok = is_module ? eval_module(body, url) : eval_classic(body, url);
    return ok ? 0 : 1;
}

// Signature chars: '$' = NUL-terminated string arg, '*' = buffer, '~' = its
// length (so WAMR bounds-checks the write), 'i' = i32.
NativeSymbol kSymbols[] = {
    {"nw_log", reinterpret_cast<void*>(nat_log), "($)", nullptr},
    {"nw_focus_mark", reinterpret_cast<void*>(nat_focus_mark), "(i)i", nullptr},
    {"nw_blob_new", reinterpret_cast<void*>(nat_blob_new), "(i)i", nullptr},
    {"nw_fetch_blob", reinterpret_cast<void*>(nat_fetch_blob), "($)i", nullptr},
    {"nw_blob_len", reinterpret_cast<void*>(nat_blob_len), "(i)i", nullptr},
    {"nw_blob_u8", reinterpret_cast<void*>(nat_blob_u8), "(ii)i", nullptr},
    {"nw_blob_set", reinterpret_cast<void*>(nat_blob_set), "(iii)i", nullptr},
    {"nw_wasm_load", reinterpret_cast<void*>(nat_wasm_load), "(i*~)i", nullptr},
    {"nw_wasm_has", reinterpret_cast<void*>(nat_wasm_has), "(i$)i", nullptr},
    {"nw_wasm_mem_size", reinterpret_cast<void*>(nat_wasm_mem_size), "(i)i", nullptr},
    {"nw_wasm_mem_u8", reinterpret_cast<void*>(nat_wasm_mem_u8), "(ii)i", nullptr},
    {"nw_wasm_mem_set_u8", reinterpret_cast<void*>(nat_wasm_mem_set_u8), "(iii)i", nullptr},
    {"nw_wasm_call", reinterpret_cast<void*>(nat_wasm_call), "(i$iiiiii)i", nullptr},
    {"nw_base_url", reinterpret_cast<void*>(nat_base_url), "(*~)i", nullptr},
    {"nw_fetch", reinterpret_cast<void*>(nat_fetch), "($*~)i", nullptr},
    {"nw_query_count", reinterpret_cast<void*>(nat_query_count), "($)i", nullptr},
    {"nw_query_at", reinterpret_cast<void*>(nat_query_at), "($i)i", nullptr},
    {"nw_qcount_within", reinterpret_cast<void*>(nat_query_count_within), "(i$)i", nullptr},
    {"nw_qat_within", reinterpret_cast<void*>(nat_query_at_within), "(i$i)i", nullptr},
    {"nw_matches", reinterpret_cast<void*>(nat_matches), "(i$)i", nullptr},
    {"nw_tag", reinterpret_cast<void*>(nat_tag), "(i*~)i", nullptr},
    {"nw_parent", reinterpret_cast<void*>(nat_parent), "(i)i", nullptr},
    {"nw_child_count", reinterpret_cast<void*>(nat_child_count), "(i)i", nullptr},
    {"nw_child", reinterpret_cast<void*>(nat_child), "(ii)i", nullptr},
    {"nw_node_count", reinterpret_cast<void*>(nat_node_count), "(i)i", nullptr},
    {"nw_node_at", reinterpret_cast<void*>(nat_node_at), "(ii)i", nullptr},
    {"nw_node_type", reinterpret_cast<void*>(nat_node_type), "(i)i", nullptr},
    {"nw_create", reinterpret_cast<void*>(nat_create), "(i$)i", nullptr},
    {"nw_append", reinterpret_cast<void*>(nat_append), "(ii)i", nullptr},
    {"nw_insert", reinterpret_cast<void*>(nat_insert), "(iii)i", nullptr},
    {"nw_remove", reinterpret_cast<void*>(nat_remove), "(i)", nullptr},
    {"nw_has_attr", reinterpret_cast<void*>(nat_has_attr), "(i$)i", nullptr},
    {"nw_attr", reinterpret_cast<void*>(nat_get_attr), "(i$*~)i", nullptr},
    {"nw_attr_set", reinterpret_cast<void*>(nat_set_attr), "(i$$)", nullptr},
    {"nw_attr_remove", reinterpret_cast<void*>(nat_remove_attr), "(i$)", nullptr},
    {"nw_text", reinterpret_cast<void*>(nat_get_text), "(i*~)i", nullptr},
    {"nw_text_set", reinterpret_cast<void*>(nat_set_text), "(i$)", nullptr},
    {"nw_html_set", reinterpret_cast<void*>(nat_set_html), "(i$)", nullptr},
    {"nw_html", reinterpret_cast<void*>(nat_get_html), "(ii*~)i", nullptr},
    {"nw_clone", reinterpret_cast<void*>(nat_clone), "(ii)i", nullptr},
    {"nw_style_set", reinterpret_cast<void*>(nat_set_style), "(i$$)", nullptr},
    {"nw_style_get", reinterpret_cast<void*>(nat_get_style), "(i$*~)i", nullptr},
    {"nw_run_script", reinterpret_cast<void*>(nat_run_script), "($ii)i", nullptr},
    {"nw_viewport", reinterpret_cast<void*>(nat_viewport), "(i)i", nullptr},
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
    std::string dir = ".";
#ifdef __APPLE__
    // /proc/self/exe does not exist on macOS; _NSGetExecutablePath writes the
    // path of the running binary (possibly with .. components, hence realpath).
    uint32_t size = sizeof(buf);
    if (_NSGetExecutablePath(buf, &size) == 0) {
        char resolved[4096];
        const char* exe = realpath(buf, resolved) ? resolved : buf;
        const std::string exe_str(exe);
        const size_t slash = exe_str.find_last_of('/');
        if (slash != std::string::npos) dir = exe_str.substr(0, slash);
    }
#else
    const ssize_t n = readlink("/proc/self/exe", buf, sizeof(buf) - 1);
    if (n > 0) {
        buf[n] = 0;
        const std::string exe(buf);
        const size_t slash = exe.find_last_of('/');
        if (slash != std::string::npos) dir = exe.substr(0, slash);
    }
#endif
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
    if (!eval_from_host(inst, code, label, rc, err)) return false;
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

// type="" / text/javascript is classic; "module" is ESM; anything else
// (speculationrules, application/json, ...) is data, not code.
enum class ScriptKind { Classic, Module, Data };

ScriptKind script_kind(const std::string& type_raw) {
    std::string type;
    for (char c : type_raw) type.push_back(static_cast<char>(std::tolower(static_cast<unsigned char>(c))));
    if (type.empty()) return ScriptKind::Classic;
    if (type.find("module") != std::string::npos) return ScriptKind::Module;
    if (type.find("javascript") != std::string::npos || type.find("ecmascript") != std::string::npos)
        return ScriptKind::Classic;
    return ScriptKind::Data;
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
    host.inst = inst.get();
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

// Runs scripts the page asked for while a guest call was still active (a
// <script> appended from JS). Each entry is evaluated at top level, one at a
// time, and may itself queue more.
static void drain_pending_scripts(Host& host, JsReport& report) {
    // Only at depth 0: draining evaluates wasm, so doing it inside a live guest
    // call is the re-entry that WAMR rejects. Every caller sits in a host-side
    // eval after the outer call returned.
    if (host.guest_depth != 0) return;
    int guard = 0;
    while (!host.pending_scripts.empty() && ++guard < 64) {
        auto item = std::move(host.pending_scripts.front());
        host.pending_scripts.erase(host.pending_scripts.begin());
        std::string body;
        std::string err;
        std::string stub;
        std::string filtered;
        if (!filter_load_php(item.url, filtered, stub)) {
            if (std::getenv("NW_DEBUG_TIME")) std::fprintf(stderr, "blocked %s\n", item.url.c_str());
            eval_classic(stub, "<blocked-modules>");
            continue;
        }
        if (!fetch_url(filtered, body, err)) {
            host.logs += "fetch failed " + item.url + ": " + err + "\n";
            ++report.scripts_failed;
            continue;
        }
        const size_t before = host.logs.size();
        const int before_err = host.errors;
        ++report.scripts_seen;
        const bool ok = item.is_module ? eval_module(body, item.url) : eval_classic(body, item.url);
        if (ok && host.errors == before_err) {
            ++report.scripts_run;
        } else {
            ++report.scripts_failed;
            if (report.first_error.empty()) report.first_error = host.logs.substr(before, 200);
        }
    }
}

std::unique_ptr<WasmInstance> g_live_inst;
std::unique_ptr<Host> g_host_owner;

JsReport run_scripts(Node* doc, const std::string& base_url) {
    JsReport report;
    const auto t_total0 = std::chrono::steady_clock::now();
    const long long net0 = g_fetch_us;
    g_eval_ms = g_boot_ms = g_timers_ms = g_raf_ms = g_ready_ms = 0;
    const long long reflow0 = g_reflow_us;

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
    // Some bundles never return under the wasm interpreter (Wikipedia's
    // ResourceLoader startup is one). `--no-js` keeps the DOM shim — so clicks
    // and hover still work — but does not execute page scripts.
    const bool skip_page_js = std::getenv("NW_NO_JS") != nullptr;
    // No early return for a page without scripts: the shim is what implements
    // hover, click activation (a checkbox, a link, `<details>`) and text entry,
    // so a static page needs it just as much as a scripted one. Without this,
    // js_available() was false and *every* click on a plain HTML page was dead.

    g_host_owner = std::make_unique<Host>();
    Host& host = *g_host_owner;
    host.doc = doc;
    host.base_url = base_url;
    host.inst = inst.get();
    g_host = &host;
    // The document is handle 0 by contract (the shim maps 0 to `document`), so
    // install it there instead of interning it: intern() would hand it handle 1
    // and every `__nw_*` call on the document silently targeted nothing —
    // window.scrollTo() and document.documentElement.scrollTop included.
    host.handles[0] = doc;
    host.handle_of[doc] = 0;

    // The shim is host-side text: bake the dialog policy into it rather than
    // adding a wasm import (the guest's import list is fixed).
    std::string shim_src = kDomShim;
    {
        const char* policy = std::getenv("NW_DIALOGS");
        const std::string repl = policy ? policy : "dismiss";
        const size_t at = shim_src.find("@NW_DIALOG_POLICY@");
        if (at != std::string::npos) shim_src.replace(at, std::strlen("@NW_DIALOG_POLICY@"), repl);
    }
    if (!eval_in_guest(inst.get(), shim_src.c_str(), "<nordwind-shim>", err)) {
        // A shim that throws halfway leaves the page with half a DOM API; say so
        // instead of letting every script fail with a confusing later error.
        std::fprintf(stderr, "nordwind: DOM shim failed: %s\n", err.c_str());
        report.first_error = "DOM shim: " + err;
    }
    g_boot_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_total0).count();

    // NW_PRE_JS_URL evaluates a probe *before* the page's own scripts, so it can
    // wrap APIs (mw.util.addPortlet, mw.message) before a skin module calls them.
    // NW_EXTRA_JS_URL runs after the load drain and can only read state.
    if (const char* pre = std::getenv("NW_PRE_JS_URL")) {
        std::string body;
        std::string fetch_err;
        if (fetch_url(pre, body, fetch_err)) {
            if (std::getenv("NW_DEBUG_PHASE")) std::fprintf(stderr, "pre-js %s (%zu bytes)\n", pre, body.size());
            eval_classic(body, pre);
        } else {
            std::fprintf(stderr, "NW_PRE_JS_URL fetch failed: %s\n", fetch_err.c_str());
        }
        drain_pending_scripts(host, report);
    }

    std::vector<Node*> initial = scripts;
    for (Node* script : initial) {
        if (skip_page_js) break;
        const ScriptKind kind = script_kind(script->get_attr("type"));
        if (kind == ScriptKind::Data) continue;

        std::string code = text_of(script);
        const std::string src = script->get_attr("src");
        std::string label = "<inline>";
        if (!src.empty()) {
            const std::string url = url_join(base_url, src);
            label = src;
            std::string body;
            std::string fetch_err;
            const bool local = url.rfind("file://", 0) == 0 || (!url.empty() && url[0] == '/');
            if (!url.empty() && (url.rfind("http", 0) == 0 || local) &&
                fetch_url(url, body, fetch_err)) {
                code = body;
            } else if (code.empty()) {
                ++report.scripts_failed;
                if (report.first_error.empty()) report.first_error = "fetch " + url + ": " + fetch_err;
                std::fprintf(stderr, "nordwind: script fetch failed (%s): %s\n", url.c_str(),
                             fetch_err.c_str());
                continue;
            }
            label = url;
        }
        if (code.empty()) continue;
        // MediaWiki's ResourceLoader bootstrap never returns under this wasm
        // interpreter (it loops in its module registry). The article itself is
        // server-rendered, so skipping the loader leaves a working page with the
        // shim's own interaction handlers still in place.
        // MediaWiki's ResourceLoader startup used to be skipped here because it
        // appeared to hang. With connection reuse it completes and is what builds
        // the search button and the Appearance panel, so it runs by default.
        // Heavy pages pay for it (Cairo: minutes of module fetching), so
        // NW_NO_RL_STARTUP=1 skips it for a fast, static render.

        // Mark it before evaluating: a script may itself append a <script> that
        // makes the shim rescan, and that rescan must not run this node again.
        host.ran_scripts.insert(intern(script));
        const size_t before = host.logs.size();
        const int before_err = host.errors;
        if (label.find("modules=startup") != std::string::npos &&
            std::getenv("NW_NO_RL_STARTUP") != nullptr) {
            ++report.scripts_skipped;
            continue;
        }
        const bool ok = kind == ScriptKind::Module ? eval_module(code, label) : eval_classic(code, label);
        if (std::getenv("NW_PROBE_LOADER")) {
            uint32_t prc = 0;
            std::string perr;
            const size_t plog0 = host.logs.size();
            g_host->inst->call_with_strings(
                "nw_js_eval",
                "console.log('loader using=' + (typeof mw !== 'undefined' && mw.loader ? typeof mw.loader.using : 'nomw'))",
                "<probe-eval>", prc, perr);
            if (host.logs.size() > plog0)
                std::fprintf(stderr, "[script %s] %s", label.substr(0, 60).c_str(),
                             host.logs.substr(plog0).c_str());
        }
        // Only an error counter counts as a failure: console.log output grows
        // `logs` too, and a script that merely prints is not a failed script.
        const bool threw = host.errors != before_err;
        if (ok && !threw) {
            ++report.scripts_run;
        } else {
            ++report.scripts_failed;
            if (report.first_error.empty()) report.first_error = host.logs.substr(before);
            std::string detail = host.logs.substr(before);
            if (detail.size() > 1200) detail = detail.substr(detail.size() - 1200);
            std::fprintf(stderr, "nordwind: script error (%s): %s\n", label.c_str(), detail.c_str());
            if (std::getenv("NW_JS_DEBUG")) {
                std::fprintf(stderr, "nordwind: failing script len=%zu head=%.300s\n",
                             code.size(), code.c_str());
            }
        }
    }

    drain_pending_scripts(host, report);

    // Module blocklist. MediaWiki loads feature bundles (central banners,
    // visual editor, popups) that never contribute to the rendered page, and
    // they cost more than everything else together: ext.centralNotice alone is
    // 790 KB and 2.6 s of eval on Main_Page -- 65% of all script time. Dropping
    // their requests is what a browser does when those features are disabled.
    if (const char* blocked = std::getenv("NW_BLOCK_MODULES")) {
        std::string js = "window.__nwBlocked = '" + std::string(blocked) + "';(function(){";
        js += "function list(s){return (s||'').split(',').map(function(x){return x.trim();}).filter(Boolean);}";
        js += "var pats=list(window.__nwBlocked);";
        js += "function hit(m){for(var i=0;i<pats.length;i++){var p=pats[i];"
              "if(p.slice(-2)==='*'?String(m).indexOf(p.slice(0,-1))===0:String(m)===p)return true;}return false;}";
        js += "function patch(){if(typeof mw==='undefined'||!mw.loader)return;var L=mw.loader;if(L.__nwPatched)return;"
              "L.__nwPatched=true;['using','load'].forEach(function(fn){var orig=L[fn];if(typeof orig!=='function')return;"
              "L[fn]=function(mods){if(typeof mods==='string'||Array.isArray(mods)){var a=Array.isArray(mods)?mods:[mods];"
              "var keep=a.filter(function(m){return !hit(m);});"
              "if(!keep.length){for(var i=0;i<a.length;i++){try{L.register&&L.register(a[i]);}catch(e){}}return {then:function(cb){if(cb)cb();return this;},catch:function(){return this;}};}"
              "mods=Array.isArray(mods)?keep:keep[0];}return orig.apply(this,arguments);};});}";
        js += "patch();setInterval(patch,50);})();";
        uint32_t prc = 0;
        std::string perr;
        eval_from_host(inst.get(), js, "<module-blocklist>", prc, perr);
        if (std::getenv("NW_DEBUG_TIME")) std::fprintf(stderr, "blocked modules: %s\n", blocked);
    }

    // Fire DOMContentLoaded + load (deferred scripts and RLQ run here), then
    // drain whatever they queued.
    uint32_t ready_rc = 0;
    std::string ready_err;
    const auto t_ready0 = std::chrono::steady_clock::now();
    eval_from_host(inst.get(), "typeof __nw_dom_ready === 'function' && __nw_dom_ready()", "<ready>",
                   ready_rc, ready_err);
    g_ready_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_ready0).count();
    drain_pending_scripts(host, report);

    if (std::getenv("NW_PROBE_LOADER")) {
        const char* probe_unused = nullptr;
        (void)probe_unused;
        const char* probe =
            "try{var st=(typeof mw!=='undefined'&&mw.loader)?mw.loader.state(['skins.vector.js']):null;"
            "var d=document.createElement('div');d.id='nwprobe';"
            "d.textContent='RLQ '+(window.RLQ?(window.RLQ.length!==undefined?window.RLQ.length:'obj'):'none')"
            "+' LOAD '+(typeof mw!=='undefined'&&mw.loader&&typeof mw.loader.load==='function'?'fn':'no')"
            "+' READY '+JSON.stringify(typeof mw!=='undefined'&&mw.loader?mw.loader.state(['mediawiki.page.ready']):null)"
            "+' REG '+(typeof mw!=='undefined'&&mw.loader?Object.keys(mw.loader.moduleRegistry||{}).length:-1)"
            "+' KEYS '+JSON.stringify(Object.keys((mw.loader.moduleRegistry||{})).slice(0,6))"
            "+' API reg='+(typeof mw.loader.register)+' impl='+(typeof mw.loader.impl)+' using='+(typeof mw.loader.using)"
            "+' LEN '+(mw.loader.moduleRegistry&&mw.loader.moduleRegistry.length)"
            "+' LOG '+JSON.stringify(window.__nw_using_log||[]);"
            "throw new Error('PROBE '+d.textContent);}catch(e){throw e;}";
        uint32_t rc = 0;
        std::string err;
        (void)rc; (void)err;
        eval_classic(probe, "<probe>");
    }

    // Page code schedules work from timers and promise jobs; drain them so the
    // DOM it builds is present when layout runs. ResourceLoader turns this into
    // a treadmill: each pass runs the 0 ms job timers those jobs scheduled, and
    // three passes on Wikipedia/Cairo cost 4.4 + 12.2 + 8.6 s. A wall-clock
    // budget hands the rest to the live tick instead of blocking the first
    // frame; the article is server-rendered, so what is skipped is widget
    // chrome that can appear after the page is already readable.
    const char* drain_budget_env = std::getenv("NW_JS_DRAIN_MS");
    // 3 s is enough for jQuery + mediawiki + the skin bundle to register; what
    // is left is module chrome, which the live tick still runs.
    const double drain_budget = drain_budget_env ? std::atof(drain_budget_env) : 3000.0;
    const auto drain_clock0 = std::chrono::steady_clock::now();
    for (int i = 0; i < 12; ++i) {
        if (drain_budget > 0 && i > 0) {
            const double spent = std::chrono::duration<double, std::milli>(
                                     std::chrono::steady_clock::now() - drain_clock0)
                                     .count();
            if (spent > drain_budget) {
                if (std::getenv("NW_DEBUG_PHASE"))
                    std::fprintf(stderr, "timers-drain: budget %.0fms spent %.0fms at pass %d\n",
                                 drain_budget, spent, i);
                break;
            }
        }
        uint32_t rc = 0;
        std::string terr;
        const auto t_timers0 = std::chrono::steady_clock::now();
        if (!eval_from_host(inst.get(), "typeof __nw_run_timers === 'function' && __nw_run_timers()",
                            "<timers>", rc, terr))
            break;
        g_timers_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_timers0).count();
        if (std::getenv("NW_DEBUG_PHASE"))
            std::fprintf(stderr, "timers-pass %d: %.0fms\n", i,
                         std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_timers0).count());
        drain_pending_scripts(host, report);
        // Flush queued frame callbacks without moving the clock. ResourceLoader
        // buffers embedded module CSS and flushes it from a requestAnimationFrame
        // callback, so without a frame those modules sit in 'executing' forever
        // and everything that depends on them (skins.vector.js,
        // mediawiki.page.ready) never runs. The clock is left alone: it has to
        // start where the first real paint says it does.
        const auto t_raf0 = std::chrono::steady_clock::now();
        eval_from_host(inst.get(), "typeof __nw_flush_raf === 'function' && __nw_flush_raf()", "<raf>",
                       rc, terr);
        g_raf_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t_raf0).count();
        drain_pending_scripts(host, report);
        if (!host.logs.empty() && host.logs.size() > 4000000) break;
    }
    if (const char* extra = std::getenv("NW_EXTRA_JS_URL")) {
        std::string body;
        std::string err;
        if (fetch_url(extra, body, err)) {
            const size_t lg0 = host.logs.size();
            const bool exok = eval_classic(body, extra);
            uint32_t rc2 = 0;
            std::string e2;
            eval_from_host(
                g_host->inst,
                "console.log('after-extra using=' + (typeof mw !== 'undefined' && mw.loader ? typeof mw.loader.using : 'nomw'))",
                "<extra-probe>", rc2, e2);
            std::fprintf(stderr, "EXTRA %s ok=%d using-log=%s\n", extra, exok ? 1 : 0,
                         host.logs.substr(lg0).c_str());
            if (!exok) std::fprintf(stderr, "EXTRA error: %s\n", guest_error().c_str());
        }
        else std::fprintf(stderr, "NW_EXTRA_JS_URL fetch failed: %s\n", err.c_str());
        drain_pending_scripts(host, report);
    }

    // Page console output is only kept for the first script error; this dumps
    // the tail of it (mw.trackError and friends land here) for debugging.
    if (std::getenv("NW_DUMP_LOGS")) {
        const size_t cap = 8000;
        const std::string tail = host.logs.size() > cap ? host.logs.substr(host.logs.size() - cap) : host.logs;
        std::fprintf(stderr, "PAGE LOGS (tail %zu of %zu bytes):\n%s\n", tail.size(), host.logs.size(),
                     tail.c_str());
    }

    std::vector<Node*> styles;
    collect_styles(doc, styles);
    (void)styles;

    // Page console output is kept in host.logs for the first script error only;
    // a full dump is not a supported switch.
    // The instance stays alive so the CLI can dispatch input events (--click /
    // --hover) after layout; js_shutdown() releases it.
    g_live_inst = std::move(inst);

    if (std::getenv("NW_DEBUG_TIME")) {
        const double total = std::chrono::duration<double, std::milli>(
                                 std::chrono::steady_clock::now() - t_total0).count();
        const double net = (g_fetch_us - net0) / 1000.0;
        const double accounted = g_boot_ms + g_eval_ms + g_timers_ms + g_raf_ms + g_ready_ms + net;
        std::fprintf(stderr,
                     "js-detail: boot %.0f | eval %.0f (reflow %.0f in %lld) | timers %.0f | "
                     "raf %.0f | ready %.0f | network %.0f | other %.0f = %.0f\n",
                     g_boot_ms, g_eval_ms, (g_reflow_us - reflow0) / 1000.0, g_reflow_count,
                     g_timers_ms, g_raf_ms, g_ready_ms, net, total - accounted, total);
    }
    return report;
}

// Public reflow counters: defined outside the anonymous namespace above so the
// host's reflow hook (main.cpp) accumulates into the same object.
long long g_reflow_us = 0;
long long g_reflow_count = 0;

// Public reflow API (outside the anonymous namespace so the CLI can register it).
void set_reflow_hook(std::function<void()> fn) { g_reflow = std::move(fn); }
void mark_layout_dirty() { g_layout_dirty = true; }
bool layout_dirty() { return g_layout_dirty; }
void clear_layout_dirty() { g_layout_dirty = false; }

void mark_node_dirty(Node* root) {
    if (!root) return;
    // A pathological script can mutate thousands of nodes in one task; past a
    // few hundred subtrees a document cascade is cheaper than the bookkeeping,
    // so the list is capped and the cascade falls back to full.
    if (g_dirty_nodes.size() >= 512) return;
    g_dirty_nodes.push_back(root);
}

std::vector<Node*> take_dirty_nodes() {
    std::vector<Node*> out;
    out.swap(g_dirty_nodes);
    return out;
}

// One frame of page time: advance the shim's clock, run the timers that are due,
// then the requestAnimationFrame callbacks registered before this frame. The DOM
// may change; `layout_dirty()` says whether the caller has to re-cascade and
// re-lay-out before anything reads geometry or paints.
// One frame of page time: run everything the page had scheduled until `until_ms`
// on the shim's clock (due timers, then the requestAnimationFrame callbacks), and
// deliver MutationObserver records. The DOM may change; `layout_dirty()` says
// whether the caller has to re-cascade and re-lay-out before anything reads
// geometry or paints.
bool js_frame(float until_ms) {
    if (!js_available()) return false;
    const bool dbg = std::getenv("NW_DEBUG_TIME") != nullptr;
    if (dbg) {
        uint32_t rrc = 0;
        std::string rerr;
        eval_from_host(g_live_inst.get(), "__nw_stats_reset && __nw_stats_reset()", "<stats-reset>", rrc, rerr);
    }
    char code[64];
    std::snprintf(code, sizeof(code), "__nw_frame(%g)", static_cast<double>(until_ms));
    uint32_t rc = 0;
    std::string err;
    if (!eval_from_host(g_live_inst.get(), code, "<frame>", rc, err)) return false;
    if (rc != 0) {
        g_host->logs += "frame: " + guest_error() + "\n";
        ++g_host->errors;
        return false;
    }
    if (dbg) std::fprintf(stderr, "frame-work %s\n", js_eval("__nw_stats()").c_str());
    return true;
}

int js_pending() {
    if (!js_available()) return 0;
    uint32_t rc = 0;
    std::string err;
    if (!g_live_inst->call_with_strings(
            "nw_js_eval", "typeof __nw_pending === 'function' ? __nw_pending() : 1", "<pending>", rc,
            err))
        return 0;
    return static_cast<int>(rc);
}

// Drains microtasks + MutationObserver records without moving the clock (end of
// a task, before the next layout read).
bool js_run_microtasks() {
    if (!js_available()) return false;
    uint32_t rc = 0;
    std::string err;
    if (!eval_from_host(g_live_inst.get(),
                        "typeof __nw_run_microtasks === 'function' && __nw_run_microtasks()",
                        "<microtasks>", rc, err))
        return false;
    return rc == 0;
}

bool js_available() { return g_live_inst != nullptr && g_host != nullptr; }

namespace {
// A JS string literal: the CLI passes user text (selectors, typed characters),
// which can contain quotes, backslashes or newlines.
std::string js_literal(const std::string& s) {
    std::string out = "\"";
    for (char c : s) {
        switch (c) {
            case '"': out += "\\\""; break;
            case '\\': out += "\\\\"; break;
            case '\n': out += "\\n"; break;
            case '\r': out += "\\r"; break;
            case '\t': out += "\\t"; break;
            default:
                if (static_cast<unsigned char>(c) < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                    out += buf;
                } else {
                    out += c;
                }
        }
    }
    out += '"';
    return out;
}

bool eval_guest_ok(const std::string& code, const char* label) {
    if (!js_available()) return false;
    uint32_t rc = 0;
    std::string err;
    if (!eval_from_host(g_live_inst.get(), code, label, rc, err)) return false;
    if (rc != 0) {
        g_host->logs += std::string(label) + ": " + guest_error() + "\n";
        ++g_host->errors;
        return false;
    }
    return true;
}
}  // namespace

bool js_key(const std::string& key, const std::string& code, int mods) {
    return eval_guest_ok("__nw_key('keydown', " + js_literal(key) + ", " + js_literal(code) + ", " +
                             std::to_string(mods) + ")",
                         "<key>");
}

bool js_type_text(const std::string& text) {
    return eval_guest_ok("__nw_type(" + js_literal(text) + ")", "<type>");
}

// Runs arbitrary page JS and returns whatever it logs, so a probe can read a
// value back out of the sandbox (`--eval "location.href"`). The result goes
// through console.log because the guest has no string channel to the host; the
// wrapper turns an exception into a logged string too, which is otherwise
// invisible when the error branch only appends to host.logs.
std::string js_eval(const std::string& code) {
    if (!js_available()) return "<no js engine>";
    const size_t before = g_host->logs.size();
    // `code` is an *expression*: a bare statement is a function body and would
    // always read back undefined, which looks like "the page has no such value".
    const std::string wrapped =
        "__nw_log('EVAL ' + (function(){try{var __r=(" + code +
        ");return (__r&&typeof __r==='object')?JSON.stringify(__r):String(__r);}"
        "catch(e){return 'THREW '+e;}})())";
    eval_guest_ok(wrapped, "<eval>");
    return g_host->logs.substr(before);
}

bool js_focus_selector(const std::string& selector) {
    return eval_guest_ok("__nw_focus(__nw_qat(" + js_literal(selector) + ", 0))", "<focus>");
}

namespace {
// Timers and observers queued by an input handler: run them now so the DOM the
// next layout sees is the one the handler built.
void drain_input_tasks() {
    if (!js_available()) return;
    for (int i = 0; i < 2; ++i) {
        uint32_t tret = 0;
        std::string terr;
        if (!g_live_inst->call_with_strings(
                "nw_js_eval", "typeof __nw_run_timers === 'function' && __nw_run_timers()",
                "<timers>", tret, terr))
            break;
    }
}
}  // namespace

bool js_dispatch(Node* target, const std::string& type, float x, float y) {
    if (!js_available() || !target) return false;
    const int h = intern(target);
    const std::string code = "__nw_dispatch(" + std::to_string(h) + ", \"" + type + "\", {x:" +
                             std::to_string(static_cast<int>(x)) + ",y:" +
                             std::to_string(static_cast<int>(y)) + "})";
    uint32_t rc = 0;
    std::string err;
    if (!eval_from_host(g_live_inst.get(), code, "<input>", rc, err)) {
        std::fprintf(stderr, "nordwind: dispatch %s failed: %s\n", type.c_str(), err.c_str());
        return false;
    }
    // Handlers schedule work (state updates, timers); drain it so the DOM it
    // builds is what the next layout sees.
    drain_input_tasks();
    return true;
}

bool js_click(Node* target, float x, float y) {
    if (!js_available() || !target) return false;
    const int h = intern(target);
    const std::string code = "__nw_click(" + std::to_string(h) + ", " +
                             std::to_string(static_cast<int>(x)) + ", " +
                             std::to_string(static_cast<int>(y)) + ")";
    uint32_t rc = 0;
    std::string err;
    if (!eval_from_host(g_live_inst.get(), code, "<click>", rc, err)) {
        std::fprintf(stderr, "nordwind: click failed: %s\n", err.c_str());
        return false;
    }
    drain_input_tasks();
    return true;
}

Node* focused_node() { return g_focus_node; }

std::string js_logs() { return g_host ? g_host->logs : std::string(); }

void js_shutdown() {
    g_live_inst.reset();
    g_host = nullptr;
    g_host_owner.reset();
    // The document those nodes belong to dies with the host; a later page must
    // not inherit roots from the previous one.
    g_dirty_nodes.clear();
}

// Publish the page extent to the shim (declared in js.h). Outside the anonymous
// namespaces above: a definition inside one has internal linkage and the
// session/CLI objects could not link against it.
void note_page_height(float h) { g_doc_content_h = h; }

}  // namespace nordwind
