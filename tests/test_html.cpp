#include "dom.h"
#include "html_tokenizer.h"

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
    std::ifstream in(std::string(SAMPLE_DIR) + "/mini.html");
    if (!in) {
        std::printf("FAIL: cannot open %s/mini.html\n", SAMPLE_DIR);
        return 1;
    }
    std::stringstream ss;
    ss << in.rdbuf();

    auto doc = parse_html(ss.str());
    check(doc != nullptr, "document parsed");
    check(doc->type == NodeType::Document, "root is a document");

    Node* title = doc->find_by_id("title");
    check(title != nullptr, "find_by_id(\"title\") returns a node");
    if (title) {
        check(title->tag == "title", "title node is a <title>");
        check(title->get_attr("id") == "title", "title carries id attribute");
    }

    Node* output = doc->find_by_id("output");
    check(output != nullptr, "find_by_id(\"output\") returns a node");
    if (output) check(output->tag == "h1", "output node is an <h1>");
    check(doc->find_by_id("missing") == nullptr, "missing id returns null");

    check(is_void_tag("br") && is_void_tag("img") && !is_void_tag("div"), "void tag table");

    // Raw text: <style> and <script> bodies must not be parsed as tags.
    Node* script = nullptr;
    for (auto& child : doc->children) {
        (void)child;
    }
    std::vector<Node*> todo{doc.get()};
    while (!todo.empty()) {
        Node* n = todo.back();
        todo.pop_back();
        if (n->tag == "script") script = n;
        for (auto& c : n->children) todo.push_back(c.get());
    }
    check(script != nullptr, "script element exists");
    if (script && !script->children.empty()) {
        check(script->children[0]->type == NodeType::Text, "script content is one text node");
        check(script->children[0]->text.find("console.log") != std::string::npos,
              "script source kept verbatim");
    }

    if (failures == 0) std::printf("test_html: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
