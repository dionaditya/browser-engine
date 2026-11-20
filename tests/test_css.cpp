#include "css.h"
#include "dom.h"

#include <cstdio>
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

int main() {
    // Specificity
    check(selector_specificity("h1") == 1, "specificity h1 == 1");
    check(selector_specificity(".note") == 100, "specificity .note == 100");
    check(selector_specificity("#output") == 10000, "specificity #output == 10000");
    check(selector_specificity("body p") == 2, "specificity body p == 2");
    check(selector_specificity(".a.b") == 200, "specificity .a.b == 200");
    check(selector_specificity("div > p.note") == 102, "specificity div > p.note == 0,1,2");

    // Parsing
    const std::string css =
        "/* comment */\n"
        "p, .note { color: blue; margin: 4px; }\n"
        "h1 { color: #c00; font-size: 32px; }\n"
        "#output { color: green; }\n"
        "body p { padding: 2px; }\n"
        "head > title { color: purple; }\n"
        "@media screen { body { color: red; } }\n";
    StyleSheet sheet = StyleSheet::parse(css);
    std::printf("parsed %zu rules\n", sheet.rules.size());
    check(sheet.rules.size() == 5, "five style rules parsed (at-rule skipped)");

    std::ifstream in(std::string(SAMPLE_DIR) + "/mini.html");
    if (!in) {
        std::printf("FAIL: cannot open sample\n");
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    auto doc = parse_html(ss.str());
    apply_cascade(doc.get(), sheet);

    Node* out = doc->find_by_id("output");
    check(out != nullptr, "output node found");
    if (out) {
        // h1{color:#c00} vs #output{color:green}: id wins.
        check(out->computed_style["color"] == "green", "#output beats h1");
        check(out->computed_style["font-size"] == "32px", "font-size from h1 rule");
        check(out->computed_style["padding"].empty(), "body p does not match h1");
    }

    Node* title = doc->find_by_id("title");
    check(title != nullptr, "title node found");
    if (title) check(title->computed_style["color"] == "purple", "child combinator head > title");

    // Inheritance: body font-size reaches a nested paragraph.
    StyleSheet sheet2 = StyleSheet::parse("body { color: #333; font-size: 20px; }");
    apply_cascade(doc.get(), sheet2);
    Node* p = nullptr;
    std::vector<Node*> todo{doc.get()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->tag == "p") p = n;
        for (auto& c : n->children) todo.push_back(c.get());
    }
    check(p != nullptr, "paragraph exists");
    if (p) check(p->computed_style["font-size"] == "20px", "font-size inherited by p");

    ComputedStyle pstyle = style_of(p);
    check(pstyle.color == "blue", "style_of reports p's own color");
    check(pstyle.display == "block", "p defaults to block");

    if (failures == 0) std::printf("test_css: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
