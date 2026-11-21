#include "dom.h"
#include "layout.h"

#include <cmath>
#include <cstdio>
#include <functional>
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

static void dump(Box* b, int depth) {
    std::printf("%*s%-10s y=%.1f h=%.1f w=%.1f texts=%zu\n", depth * 2, "",
                b->node ? b->node->tag.c_str() : "(anon)", b->y, b->height, b->width,
                b->textboxes.size());
    for (Box* c : b->children) dump(c, depth + 1);
}

// Text lines live on the anonymous block that owns them, so look at the subtree.
static void collect_text(Box* b, std::vector<const TextBox*>& out) {
    for (const TextBox& t : b->textboxes) out.push_back(&t);
    for (Box* c : b->children) collect_text(c, out);
}

int main() {
    std::ifstream in(std::string(SAMPLE_DIR) + "/layout-rich.html");
    if (!in) {
        std::printf("FAIL: cannot open sample\n");
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();
    auto doc = parse_html(ss.str());

    const float kWidth = 800;
    auto layout = compute_layout(doc.get(), kWidth);
    check(layout && layout->root, "layout produced a root box");
    if (!layout || !layout->root) return 1;

    Box* root = layout->root;
    dump(root, 0);
    check(root->width == kWidth, "root width equals viewport");
    check(root->height > 100, "root height grows with content");

    Box* h1 = nullptr;
    std::vector<Box*> todo{root};
    while (!todo.empty()) {
        Box* b = todo.back();
        todo.pop_back();
        if (b->node && b->node->tag == "h1" && !h1) h1 = b;
        for (Box* c : b->children) todo.push_back(c);
    }
    check(h1 != nullptr, "h1 box exists");
    if (h1) {
        std::vector<const TextBox*> lines;
        collect_text(h1, lines);
        check(h1->height > 20, "h1 has a non-zero height");
        check(lines.size() == 1, "h1 has one line of text");
        check(!lines.empty() && lines[0]->x >= 0, "text starts at a sane x");
        check(!lines.empty() && lines[0]->advance > 100, "headline measures wide");
    }

    // Children stack without overlapping and stay inside the root.
    for (Box* c : root->children) {
        check(c->y >= 0, "child y is non-negative");
        check(c->y + c->height <= root->height + 0.5f, "child stays inside root height");
    }
    float prev_bottom = -1;
    for (Box* c : root->children) {
        check(c->y >= prev_bottom - 0.5f, "block children do not overlap");
        prev_bottom = c->y + c->height;
    }

    // Wrapped text: the long paragraph must produce more than one line.
    Box* para = nullptr;
    todo.assign(root->children.begin(), root->children.end());
    while (!todo.empty()) {
        Box* b = todo.back();
        todo.pop_back();
        if (b->node && b->node->tag == "p") {
            std::vector<const TextBox*> lines;
            collect_text(b, lines);
            if (lines.size() >= 2) para = b;
        }
        for (Box* c : b->children) todo.push_back(c);
    }
    check(para != nullptr, "some paragraph wraps onto multiple lines");
    if (para) {
        std::vector<const TextBox*> lines;
        collect_text(para, lines);
        check(lines[1]->y > lines[0]->y, "second line sits below the first");
        check(lines[1]->x <= lines[0]->x + 0.5f, "second line starts at the left edge");
    }

    // ---- modern CSS geometry (fixed/relative/aspect-ratio/pseudo/srcset) ----
    {
        nordwind::g_viewport_height = 600.0f;
        const std::string html =
            "<html><body style=\"margin:0\">"
            "<div id=\"bar\" style=\"position:fixed;left:0;right:0;bottom:0;height:30px;background:#222\">x</div>"
            "<div id=\"rel\" style=\"position:relative;top:12px;left:8px;height:20px\">r</div>"
            "<div id=\"ar\" style=\"width:200px;aspect-ratio:16/9\">a</div>"
            "<div id=\"ell\" style=\"width:120px;white-space:nowrap;overflow:hidden;text-overflow:ellipsis\">"
            "a label that is far too long to fit</div>"
            "<h3 id=\"cnt\">counted</h3>"
            "<img id=\"ss\" src=\"small.png\" srcset=\"small.png 200w, mid.png 800w, big.png 1600w\">"
            "</body></html>";
        const std::string css =
            "#cnt::before { counter-increment: n; content: counter(n) \". \"; }\n"
            "#cnt { counter-reset: n; }\n";
        auto doc = parse_html(html);
        apply_cascade(doc.get(), StyleSheet::parse(css), 800.0f);
        auto lay = compute_layout(doc.get(), 800.0f, "");
        Box* bar = nullptr;
        Box* rel = nullptr;
        Box* ar = nullptr;
        Box* ellb = nullptr;
        Box* cnt = nullptr;
        std::function<void(Box*)> find = [&](Box* b) {
            if (b->node && b->node->type == NodeType::Element) {
                const std::string id = b->node->get_attr("id");
                if (id == "bar") bar = b;
                if (id == "rel") rel = b;
                if (id == "ar") ar = b;
                if (id == "ell") ellb = b;
                if (id == "cnt") cnt = b;
            }
            for (Box* c : b->children) find(c);
        };
        find(lay->root);
        check(bar && bar->x == 0 && std::fabs(bar->width - 800.0f) < 1.0f,
              "position:fixed with left:0/right:0 fills the viewport width");
        check(bar && std::fabs(bar->y + bar->height - 600.0f) < 1.0f,
              "position:fixed bottom:0 anchors to the viewport bottom");
        check(rel && rel->y >= 12.0f, "position:relative offsets the box by top");
        check(ar && std::fabs(ar->height - 112.5f) < 1.5f,
              "aspect-ratio 16/9 gives 200px -> 112.5px height");
        if (ellb) {
            std::vector<const TextBox*> lines;
            collect_text(ellb, lines);
            bool ell = false;
            for (const TextBox* t : lines)
                if (t->text.size() >= 3 && t->text.substr(t->text.size() - 3) == "\xe2\x80\xa6") ell = true;
            check(ell, "text-overflow:ellipsis truncates with a single-character ellipsis");
        } else {
            check(false, "ellipsis box found");
        }
        if (cnt) {
            std::vector<const TextBox*> lines;
            collect_text(cnt, lines);
            bool numbered = !lines.empty() && lines.front()->text.rfind("1.", 0) == 0;
            check(numbered, "::before with counter() generates the counter prefix");
        } else {
            check(false, "counter heading found");
        }
        Box* ss = nullptr;
        std::function<void(Box*)> find_ss = [&](Box* b) {
            if (b->node && b->node->get_attr("id") == "ss") ss = b;
            for (Box* c : b->children) find_ss(c);
        };
        find_ss(lay->root);
        check(ss && ss->image_url.find("mid.png") != std::string::npos,
              "srcset picks the smallest variant covering the 800px viewport");
    }

    if (failures == 0) std::printf("test_layout: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
