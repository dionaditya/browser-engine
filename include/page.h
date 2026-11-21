#pragma once
#include "css.h"
#include "dom.h"

#include <string>

namespace nordwind {

// One page, however it was obtained: local file or http(s).
struct LoadedPage {
    std::string html;
    std::string base_url;   // "" for local files, else the absolute URL
    bool from_network = false;
    std::string error;
};

// Loads `arg`: an http(s) URL is fetched over the network, anything else is
// read from disk. Relative paths are resolved against the process CWD.
LoadedPage load_page(const std::string& arg);

// Fetches one URL (http/https, follows redirects, gzip aware).
bool fetch_url(const std::string& url, std::string& body, std::string& error);

// Resolves `ref` against `base` (both may be relative for base == "").
std::string url_join(const std::string& base, const std::string& ref);

// Downloads (or reads) every @font-face src and registers the family with the
// text stack. Called before the cascade so measurement sees the real metrics;
// a face FreeType cannot open is skipped rather than registered, so text never
// disappears behind a bad download.
void load_font_faces(const std::vector<FontFace>& faces, const std::string& base_url);

// Concatenates every stylesheet the document references, in document order:
// <style> content plus <link rel="stylesheet" href> fetched from `base_url`.
std::string collect_css(const Node* doc, const std::string& base_url);

}  // namespace nordwind
