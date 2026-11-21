#include "dom.h"
#include "js.h"

#include <fstream>
#include <sstream>
#include <string>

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

static std::string text_of(const Node* n) {
    std::string out;
    for (const auto& c : n->children) {
        if (c->type == NodeType::Text) out += c->text;
        else out += text_of(c.get());
    }
    return out;
}

int main() {
    std::ifstream in(std::string(SAMPLE_DIR) + "/js-demo.html");
    if (!in) {
        std::printf("FAIL: cannot open js-demo.html\n");
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    auto doc = parse_html(ss.str());

    const JsReport report = run_scripts(doc.get(), "");
    check(report.available, "wasm JS engine (quickjs-wasm/nw_js.wasm) loaded");
    check(report.scripts_seen == 3, "three <script> elements were found");
    check(report.scripts_run == 3, "all three scripts executed");
    check(report.scripts_failed == 0, "no script failed");

    Node* title = doc->find_by_id("title");
    check(title && text_of(title) == "Hello from QuickJS",
          "textContent from a plain script reached the DOM");

    Node* calc = doc->find_by_id("calc");
    const std::string calc_text = calc ? text_of(calc) : "";
    check(calc_text.find("19 + 23 = 42") != std::string::npos,
          "the webpack-style bundle ran its module graph");

    Node* panel = doc->find_by_id("panel");
    check(panel && text_of(panel).find("alpha | beta | gamma") != std::string::npos,
          "innerHTML parsed a fragment into the DOM");

    Node* output = doc->find_by_id("output");
    check(output && output->style_override.count("color") &&
              output->style_override.at("color") == "#a8410f",
          "style.setProperty landed in the override map");

    std::printf("calc: %s\n", calc_text.c_str());

    // ---- mutation → observer → reflow, and the frame clock -----------------
    // A second document exercises the newer half of the host: MutationObserver
    // records must be delivered, the observer's insertion must be in the DOM,
    // and requestAnimationFrame must run once per `js_frame` with the page's own
    // virtual clock as its timestamp.
    js_shutdown();
    std::ifstream in2(std::string(SAMPLE_DIR) + "/mutation.html");
    if (!in2) {
        std::printf("FAIL: cannot open mutation.html\n");
        return 1;
    }
    std::stringstream ss2;
    ss2 << in2.rdbuf();
    auto doc2 = parse_html(ss2.str());
    const JsReport r2 = run_scripts(doc2.get(), "");
    check(r2.available, "engine reloaded for the mutation sample");
    check(r2.scripts_failed == 0, "mutation sample script did not fail");

    Node* observer_node = doc2->find_by_id("from-observer");
    check(observer_node != nullptr, "MutationObserver callback inserted a node");
    Node* log_node = doc2->find_by_id("log");
    check(log_node && text_of(log_node).find("records ") == 0,
          "MutationObserver delivered records");

    js_frame(16.0f);
    js_frame(48.0f);
    Node* raf = doc2->find_by_id("raf");
    const std::string raf_text = raf ? text_of(raf) : "";
    check(raf_text.find("frame 2") != std::string::npos,
          "requestAnimationFrame ran once per frame");
    check(raf_text.find("t=48") != std::string::npos, "rAF timestamp followed the clock");
    check(raf_text.find("clock=48") != std::string::npos,
          "performance.now() follows the engine's virtual clock");
    js_shutdown();

    std::printf("raf: %s\n", raf_text.c_str());

    // ---- synthetic keyboard -------------------------------------------------
    // A third document: typing must reach the focused field through the full
    // keydown → keypress → input → keyup path, Tab must move focus, and Enter on
    // a focused button must activate it (the default action).
    std::ifstream in3(std::string(SAMPLE_DIR) + "/keyboard.html");
    if (!in3) {
        std::printf("FAIL: cannot open keyboard.html\n");
        return 1;
    }
    std::stringstream ss3;
    ss3 << in3.rdbuf();
    auto doc3 = parse_html(ss3.str());
    const JsReport r3 = run_scripts(doc3.get(), "");
    check(r3.scripts_failed == 0, "keyboard sample script did not fail");

    check(js_focus_selector("#q"), "focus moved to the text field");
    check(js_type_text("hi"), "typing ran without an error");
    Node* field = doc3->find_by_id("q");
    check(field && field->get_attr("value") == "hi", "typed characters land in the field's value");
    Node* klog = doc3->find_by_id("log");
    const std::string key_log = klog ? text_of(klog) : "";
    check(key_log.find("down h/72") != std::string::npos, "keydown carries key and keyCode");
    check(key_log.find("input hi") != std::string::npos, "input event fired after typing");
    check(key_log.find("up i") != std::string::npos, "keyup fired after each key");
    js_key("Enter", "Enter", 0);
    check(js_focus_selector("#go"), "focus moved to the button");
    js_key("Enter", "Enter", 0);
    const std::string after_enter = klog ? text_of(klog) : "";
    check(after_enter.find("CLICK button") != std::string::npos,
          "Enter on a focused button activates it");
    js_key("Tab", "Tab", 0);
    js_shutdown();

    if (failures == 0) std::printf("test_js: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
