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

// Network accounting (NW_DEBUG_TIME): total requests and microseconds spent
// fetching. Defined in page.cpp.
extern long long g_fetch_count;
extern long long g_fetch_us;

// Resolves `ref` against `base` (both may be relative for base == "").
std::string url_join(const std::string& base, const std::string& ref);

// Downloads (or reads) every @font-face src and registers the family with the
// text stack. Called before the cascade so measurement sees the real metrics;
// a face FreeType cannot open is skipped rather than registered, so text never
// disappears behind a bad download.
void load_font_faces(const std::vector<FontFace>& faces, const std::string& base_url);
std::vector<std::string> collect_image_urls(const Node* doc, const std::string& base_url);

// Concatenates every stylesheet the document references, in document order:
// <style> content plus <link rel="stylesheet" href> fetched from `base_url`.
// Raw sheet text is cached per URL for the life of the process, so the
// post-script re-collect costs no network.
std::string collect_css(const Node* doc, const std::string& base_url);

// Per-process CSS fetch counters, for the NW_DEBUG_TIME "css-cache:" line.
struct CssCacheCounters {
    size_t hits = 0;
    size_t fetches = 0;
    size_t bytes = 0;
};
CssCacheCounters css_cache_counters();

// Drop the stylesheet cache. Call once per top-level load (reload included) so
// a page that changed its CSS is not served the previous bytes.
void clear_css_cache();

}  // namespace nordwind
