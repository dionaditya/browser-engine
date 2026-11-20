#include "css.h"
#include "css_color.h"
#include "dom.h"

#include <cmath>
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
    // calc(): products and quotients, which Bootstrap uses for gutters
    // (`calc(var(--bs-gutter-x) * .5)`) and negative row margins.
    {
        const Length a = parse_length("calc(3rem * .5)", 16.0f, 16.0f);
        check(a.valid && std::fabs(a.px - 24.0f) < 0.01f, "calc(3rem * .5) == 24px");
        const Length b = parse_length("calc(-.5 * 3rem)", 16.0f, 16.0f);
        check(b.valid && std::fabs(b.px + 24.0f) < 0.01f, "calc(-.5 * 3rem) == -24px");
        const Length c = parse_length("calc(-1 * 0rem)", 16.0f, 16.0f);
        check(c.valid && std::fabs(c.px) < 0.01f, "calc(-1 * 0rem) == 0px");
        const Length d = parse_length("calc(100% / 4)", 16.0f, 16.0f);
        check(d.valid && d.has_percent && std::fabs(d.percent - 25.0f) < 0.01f,
              "calc(100% / 4) keeps percent");
        const Length e = parse_length("calc(2 * 3rem + 1rem)", 16.0f, 16.0f);
        check(e.valid && std::fabs(e.px - 112.0f) < 0.01f, "calc(2 * 3rem + 1rem) == 112px");
        const Length f = parse_length("calc(1rem * 1rem)", 16.0f, 16.0f);
        check(!f.valid, "calc(unit * unit) is invalid");
    }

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
    // @media rules are kept (conditional group rules are filtered at cascade time).
    check(sheet.rules.size() == 6, "six rules parsed (media rule retained)");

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

    // A second apply_cascade() is a full restyle against sheet2 only: p has no
    // rule of its own there, so it inherits body's colour rather than keeping
    // the stale "blue" from the previous sheet.
    ComputedStyle pstyle = style_of(p);
    check(pstyle.color == "#333", "restyle inherits body colour, no stale value");
    check(pstyle.display == "block", "p defaults to block");

    // Re-applying the first sheet restores p's own rule.
    apply_cascade(doc.get(), sheet);
    check(p->computed_style["color"] == "blue", "p's own colour returns after restyle");
    check(p->computed_style["font-size"] == "16px", "stale font-size dropped on restyle");

    // Colour conversions (plan 2.1/2.2). Tolerances are 3/255: the matrices are
    // double-precision, so anything larger means a wrong formula, not rounding.
    {
        double r = 0, g = 0, b = 0, a = 0;
        bool ok = css_color("oklch(0.6 0.2 250)", r, g, b, a);
        check(ok, "oklch parses");
        if (ok) {
            // #0081f1: cross-checked against the reference Oklab matrices in
            // Python. (plan.md guessed #2f7ef7; that value is out of gamut and
            // too light on red, so the matrices, not the guess, are the source
            // of truth here.)
            check(std::abs(r - 0x00 / 255.0) < 0.012, "oklch(0.6 0.2 250) red channel");
            check(std::abs(g - 0x81 / 255.0) < 0.012, "oklch(0.6 0.2 250) green channel");
            check(std::abs(b - 0xf1 / 255.0) < 0.012, "oklch(0.6 0.2 250) blue channel");
        }
        // Premultiplied mixing: 50% red + transparent keeps red, alpha 0.5. A
        // naive (non-premultiplied) mix would give #800000 at alpha 0.5.
        ok = css_color("color-mix(in srgb, #ff0000 50%, transparent)", r, g, b, a);
        check(ok, "color-mix with transparent parses");
        if (ok) {
            check(r > 0.99, "color-mix keeps red hue");
            check(g < 0.01 && b < 0.01, "color-mix does not darken the other channels");
            check(std::abs(a - 0.5) < 0.01, "color-mix alpha is 0.5");
        }
        // Two opaque colours still average normally.
        ok = css_color("color-mix(in srgb, #000 50%, #fff)", r, g, b, a);
        check(ok && std::abs(r - 0.5) < 0.01 && std::abs(a - 1.0) < 0.01, "color-mix opaque average");
    }

    if (failures == 0) std::printf("test_css: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
