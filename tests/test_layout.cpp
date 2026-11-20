#include "dom.h"
#include "layout.h"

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

    if (failures == 0) std::printf("test_layout: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
