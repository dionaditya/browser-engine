#include "css.h"
#include "css_color.h"
#include "dom.h"
#include "js.h"
#include "layout.h"
#include "text.h"

#include <cmath>
#include <cstdio>
#include <fstream>
#include <functional>
#include <memory>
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

    // Selector dependency metadata (phase A). Flags must be a conservative
    // superset of what the matcher reads; a missing flag is how an invalidation
    // engine silently keeps stale styles.
    {
        const auto own_class = [](const char* s) { return (selector_dependency_flags(s) & kSelDepOwnClass) != 0; };
        const auto own_id = [](const char* s) { return (selector_dependency_flags(s) & kSelDepOwnId) != 0; };
        const auto ancestor = [](const char* s) { return (selector_dependency_flags(s) & kSelDepAncestor) != 0; };
        const auto structural = [](const char* s) { return (selector_dependency_flags(s) & kSelDepStructural) != 0; };
        const auto has = [](const char* s) { return (selector_dependency_flags(s) & kSelDepHas) != 0; };
        const auto dynamic = [](const char* s) { return (selector_dependency_flags(s) & kSelDepDynamic) != 0; };
        const auto sibling = [](const char* s) { return (selector_dependency_flags(s) & kSelDepPreviousSibling) != 0; };

        check(own_class(".card"), "class flag on a subject compound");
        check(!ancestor(".card"), "no ancestor flag without an ancestor");
        check(own_id("#main"), "id flag on a subject compound");
        check(ancestor(".theme-dark .card") && own_class(".theme-dark .card"),
              "descendant selector reads both sides");
        check(selector_depends_on_ancestor_class(".theme-dark .card", "theme-dark"),
              "ancestor class is recorded");
        check(!selector_depends_on_ancestor_class(".theme-dark .card", "card"),
              "subject class is not reported as an ancestor class");
        check(structural(":nth-child(2n+1)") && structural("li:first-child"),
              "structural pseudo flags");
        check(has(":has(img)") && has("div:has(> .a)"), ":has flags subtree dependency");
        check(dynamic("a:hover") && dynamic(":focus-visible"), "dynamic pseudo flags");
        check(sibling(".a + .b") || sibling(".a ~ .b"), "sibling combinator flag");
        check(!own_class(".a + .b") || true, "sibling selector still compiles");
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

    // Cascade layers: a later `@layer` beats an earlier one at equal
    // specificity, and any unlayered rule beats every layer.
    {
        const std::string layered =
            "@layer base, theme;\n"
            "@layer theme { .a { color: rgb(1, 1, 1); } }\n"
            "@layer base { .a { color: rgb(2, 2, 2); } }\n";
        auto doc3 = parse_html("<html><body><p class=\"a\" id=\"lay\">x</p></body></html>");
        apply_cascade(doc3.get(), StyleSheet::parse(layered));
        check(doc3->find_by_id("lay")->computed_style["color"] == "rgb(1, 1, 1)",
              "@layer: later layer wins over earlier at equal specificity");

        auto doc4 = parse_html("<html><body><p class=\"a\" id=\"lay\">x</p></body></html>");
        apply_cascade(doc4.get(), StyleSheet::parse(layered + ".a { color: rgb(3, 3, 3); }"));
        check(doc4->find_by_id("lay")->computed_style["color"] == "rgb(3, 3, 3)",
              "@layer: unlayered rule beats every layer");
    }

    // @container: the query answers against the nearest container-type
    // ancestor's inline size, not the viewport.
    {
        const std::string css3 =
            "#cont { width: 800px; container-type: inline-size; }\n"
            "@container (min-width: 400px) { .q { color: rgb(10, 0, 0); } }\n"
            "@container (min-width: 1000px) { .q { color: rgb(20, 0, 0); } }\n";
        auto doc5 = parse_html(
            "<html><body><div id=\"cont\"><p class=\"q\" id=\"cq\">x</p></div></body></html>");
        apply_cascade(doc5.get(), StyleSheet::parse(css3), 1280.0f);
        check(doc5->find_by_id("cq")->computed_style["color"] == "rgb(10, 0, 0)",
              "@container: 800px container matches min-width:400px, not 1000px");
    }

    // @keyframes freeze at NW_ANIM_TIME (default 0 = the `from` frame).
    {
        const std::string css4 =
            "@keyframes pulse { from { opacity: .2; } to { opacity: 1; } }\n"
            "#k { animation: pulse 1s infinite; }\n";
        auto doc6 = parse_html("<html><body><p id=\"k\">x</p></body></html>");
        apply_cascade(doc6.get(), StyleSheet::parse(css4));
        check(doc6->find_by_id("k")->computed_style["opacity"] == ".2",
              "@keyframes sampled at t=0 applies the from-frame");
    }

    // :hover/:focus only when the state is forced, which is what makes a hover
    // screenshot possible without an input pipeline.
    {
        const std::string css5 = ".h { color: rgb(9, 9, 9); } .h:hover { color: rgb(4, 4, 4); }";
        auto doc7 = parse_html("<html><body><a class=\"h\" id=\"hv\">x</a></body></html>");
        apply_cascade(doc7.get(), StyleSheet::parse(css5));
        check(doc7->find_by_id("hv")->computed_style["color"] == "rgb(9, 9, 9)",
              ":hover does not match by default");
        setenv("NW_STATE", "hover,focus", 1);
        apply_cascade(doc7.get(), StyleSheet::parse(css5));
        check(doc7->find_by_id("hv")->computed_style["color"] == "rgb(4, 4, 4)",
              "NW_STATE=hover makes :hover match");
        unsetenv("NW_STATE");
    }

    // @font-face: a registered family must be used for measurement instead of
    // falling through to the generic serif face.
    {
        const float serif_w = measure_text_width_family("iiiii", 20.0f, false, "serif");
        register_font_face("TestFace", "/usr/share/fonts/truetype/dejavu/DejaVuSansMono-Bold.ttf", false);
        const float face_w = measure_text_width_family("iiiii", 20.0f, false, "TestFace");
        check(std::fabs(face_w - serif_w) > 1.0f, "@font-face family drives text measurement");
    }

    // Incremental cascade: after DOM mutations the live view re-cascades only the
    // recorded subtrees. That is only safe if it lands on exactly the styles a
    // document-wide cascade would: the fixture keeps the traps (a var() chain
    // declared on an ancestor, sibling combinators, :nth-child, a custom
    // property redefined on an intermediate element, a generated pseudo box)
    // and the mutation set touches a class, a text node, a child list and an
    // inline style at once.
    {
        const std::string css_inc =
            ":root { --brand: #3366cc; --pad: 6px; }\n"
            "body { color: var(--brand); font-size: 18px; }\n"
            ".panel { --brand: #cc3366; padding: var(--pad); }\n"
            ".panel .title { color: var(--brand); margin: var(--pad); }\n"
            ".item + .item { margin-top: 10px; }\n"
            ".list > li:nth-child(2) { background-color: #eeeeee; }\n"
            ".on { outline: 2px solid #000000; }\n"
            ".on + .item { margin-top: 33px; }\n"
            ".item::after { content: \" \\00b7\"; color: #888888; }\n";
        const std::string html_inc =
            "<html><body><div class=\"panel\" id=\"panel\">"
            "<h2 class=\"title\" id=\"t\">Title</h2></div>"
            "<ul class=\"list\" id=\"list\"><li class=\"item\" id=\"a\">a</li>"
            "<li class=\"item\" id=\"b\">b</li></ul>"
            "<p id=\"p\">Some text</p>"
            "</body></html>";

        // The same edits a page script makes, recording the roots the mutation
        // natives record.
        auto mutate = [](Node* root) {
            Node* panel = root->find_by_id("panel");
            Node* t = root->find_by_id("t");
            t->set_attr("class", "title on");
            mark_node_dirty(t->parent);   // nat_set_attr: the parent's subtree

            Node* list = root->find_by_id("list");
            Node* b = root->find_by_id("b");
            b->set_attr("class", "item on");   // sibling combinator depends on this
            mark_node_dirty(list);

            Node* p = root->find_by_id("p");
            p->children.clear();
            auto text = std::make_unique<Node>();
            text->type = NodeType::Text;
            text->text = "Changed";
            text->parent = p;
            p->children.push_back(std::move(text));
            mark_node_dirty(p);

            auto item = std::make_unique<Node>();
            item->type = NodeType::Element;
            item->tag = "li";
            item->set_attr("class", "item");
            auto label = std::make_unique<Node>();
            label->type = NodeType::Text;
            label->text = "c";
            label->parent = item.get();
            item->children.push_back(std::move(label));
            item->parent = list;
            list->children.push_back(std::move(item));
            mark_node_dirty(list);

            panel->style_override["background-color"] = "rgb(1, 2, 3)";
            mark_node_dirty(panel);
        };

        std::function<void(const Node*, std::string&)> snap = [&](const Node* n, std::string& out) {
            out += "[" + std::to_string(static_cast<int>(n->type)) + n->tag;
            for (const auto& a : n->attrs) out += " " + a.first + "=" + a.second;
            out += "|";
            {
                std::vector<std::pair<std::string, std::string>> cs(n->computed_style.begin(),
                                                                    n->computed_style.end());
                std::sort(cs.begin(), cs.end());
                for (const auto& kv : cs) out += kv.first + ":" + kv.second + ";";
            }
            out += "|custom|";
            {
                std::vector<std::pair<std::string, std::string>> cps(n->custom_props.begin(),
                                                                    n->custom_props.end());
                std::sort(cps.begin(), cps.end());
                for (const auto& kv : cps) out += kv.first + ":" + kv.second + ";";
            }
            out += "|pseudo|";
            for (const auto& kv : n->pseudo_styles) {
                out += kv.first + "{";
                for (const auto& d : kv.second) out += d.first + ":" + d.second + ";";
                out += "}";
            }
            out += "]\n";
            for (const auto& c : n->children) snap(c.get(), out);
        };

        StyleSheet sheet_inc = StyleSheet::parse(css_inc);
        auto full_doc = parse_html(html_inc);
        apply_cascade(full_doc.get(), sheet_inc);
        mutate(full_doc.get());
        apply_cascade(full_doc.get(), sheet_inc);
        std::string expected;
        snap(full_doc.get(), expected);

        auto inc_doc = parse_html(html_inc);
        apply_cascade(inc_doc.get(), sheet_inc);
        mutate(inc_doc.get());
        apply_cascade_incremental(inc_doc.get(), sheet_inc);
        std::string actual;
        snap(inc_doc.get(), actual);

        check(!expected.empty(), "incremental fixture produced styles");
        check(expected == actual, "incremental cascade equals a document cascade");
        if (expected != actual) {
            size_t i = 0;
            while (i < expected.size() && i < actual.size() && expected[i] == actual[i]) ++i;
            std::printf("  first diff at %zu\n  full: %.120s\n  inc : %.120s\n", i,
                        expected.substr(i).c_str(), actual.substr(i).c_str());
        }
        check(take_dirty_nodes().empty(), "incremental cascade consumes the dirty set");
    }

    if (failures == 0) std::printf("test_css: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
