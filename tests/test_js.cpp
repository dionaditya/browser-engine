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
    if (failures == 0) std::printf("test_js: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
