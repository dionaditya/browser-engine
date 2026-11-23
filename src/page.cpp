#include "page.h"

#include "text.h"

#include <curl/curl.h>

#include <cctype>
#include <chrono>
#include <cstring>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace nordwind {

// Network accounting for NW_DEBUG_TIME: request count and time spent fetching.
// Outside the anonymous namespace so main.cpp can report them.
long long g_fetch_count = 0;
long long g_fetch_us = 0;

namespace {

size_t write_cb(char* data, size_t size, size_t nmemb, void* user) {
    auto* out = static_cast<std::string*>(user);
    out->append(data, size * nmemb);
    return size * nmemb;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

bool is_http(const std::string& s) {
    return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0;
}

// scheme://host[:port] portion of an absolute URL.
std::string origin_of(const std::string& url) {
    const size_t scheme = url.find("://");
    if (scheme == std::string::npos) return {};
    const size_t slash = url.find('/', scheme + 3);
    return slash == std::string::npos ? url : url.substr(0, slash);
}

std::string lowercase(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string strip_quotes(std::string v) {
    while (!v.empty() && (v.front() == ' ' || v.front() == '"' || v.front() == '\'')) v.erase(v.begin());
    while (!v.empty() && (v.back() == ' ' || v.back() == '"' || v.back() == '\'')) v.pop_back();
    return v;
}

bool wants_stylesheet(const Node* n) {
    if (n->tag != "link") return false;
    std::string rel = lowercase(n->get_attr("rel"));
    return rel.find("stylesheet") != std::string::npos && !n->get_attr("href").empty();
}

// Raw stylesheet text by absolute URL, process-wide. A load collects the sheets
// twice — once before scripts, once after they run — and that second pass used
// to re-download every sheet (423-452ms of a 780-860ms "cascade" line). Same
// URL, same bytes, so the second pass is a map lookup. Cleared per top-level
// load (clear_css_cache) so a reload picks up changed CSS.
std::map<std::string, std::string>& sheet_cache() {
    static std::map<std::string, std::string> cache;
    return cache;
}

CssCacheCounters& cache_counters() {
    static CssCacheCounters counters;
    return counters;
}

void walk_css(const Node* n, const std::string& base_url, std::string& out) {
    if (n->tag == "style" && !n->children.empty()) {
        std::string css;
        for (const auto& c : n->children) {
            if (c->type == NodeType::Text) css += c->text;
        }
        out += css;
        out += "\n";
    } else if (wants_stylesheet(n)) {
        const std::string url = url_join(base_url, n->get_attr("href"));
        auto& cache = sheet_cache();
        auto it = cache.find(url);
        if (it == cache.end()) {
            std::string body, err;
            ++cache_counters().fetches;
            if (is_http(url) && fetch_url(url, body, err)) {
                cache_counters().bytes += body.size();
                it = cache.emplace(url, body).first;
            } else {
                it = cache.emplace(url, std::string()).first;
                std::fprintf(stderr, "nordwind: stylesheet skipped: %s (%s)\n", url.c_str(),
                             err.c_str());
            }
        } else {
            ++cache_counters().hits;
        }
        out += it->second;
        out += "\n";
    }
    for (const auto& c : n->children) walk_css(c.get(), base_url, out);
}

}  // namespace

bool fetch_url(const std::string& url, std::string& body, std::string& error) {
    struct FetchTimer {
        std::chrono::steady_clock::time_point t0 = std::chrono::steady_clock::now();
        ~FetchTimer() {
            ++g_fetch_count;
            g_fetch_us += std::chrono::duration_cast<std::chrono::microseconds>(
                              std::chrono::steady_clock::now() - t0).count();
        }
    } fetch_timer;
    // file:// URLs are read directly; libcurl is happy to do it, but the
    // sandboxed engine asks for them when a local page loads a local script and
    // the path may be relative to cwd.
    if (url.rfind("file://", 0) == 0) {
        const std::string path = url.substr(7);
        std::ifstream in(path, std::ios::binary);
        if (!in) {
            error = "cannot open " + path;
            return false;
        }
        std::stringstream ss;
        ss << in.rdbuf();
        body = ss.str();
        return true;
    }
    static const bool inited = [] {
        curl_global_init(CURL_GLOBAL_DEFAULT);
        return true;
    }();
    (void)inited;

    // One handle per thread, reused: a fresh handle per image means a fresh
    // TCP+TLS handshake (~150ms) for every request. Reset keeps the connection
    // cache, so 191 images on 24 threads reuse a handful of connections.
    struct CurlHandle {
        CURL* h = curl_easy_init();
        ~CurlHandle() { if (h) curl_easy_cleanup(h); }
    };
    static thread_local CurlHandle thread_handle;
    CURL* curl = thread_handle.h;
    if (!curl) {
        error = "curl_easy_init failed";
        return false;
    }
    curl_easy_reset(curl);

    body.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 45L);
    // The UA decides which document a site serves. With `nordwind/0.1` Google
    // answered with a stripped 90 KB variant whose stylesheet URL returns an empty
    // 200 — no CSS to lay out, which reads as "the CSS engine is broken". A
    // browser-shaped UA gets the 215 KB document and live CSS (2.8 KB+ per sheet).
    // NW_UA overrides it for tests that need the honest string.
    const char* ua = std::getenv("NW_UA");
    curl_easy_setopt(curl, CURLOPT_USERAGENT,
                     ua ? ua
                        : "Mozilla/5.0 (Macintosh; Intel Mac OS X 10_15_7) AppleWebKit/537.36 "
                          "(KHTML, like Gecko) Chrome/131.0.0.0 Safari/537.36");
    struct curl_slist* headers = nullptr;
    headers = curl_slist_append(headers, "Accept: text/html,application/xhtml+xml,"
                                         "application/xml;q=0.9,text/css,*/*;q=0.8");
    headers = curl_slist_append(headers, "Accept-Language: en-US,en;q=0.9");
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &body);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(curl, CURLOPT_HTTP_VERSION, CURL_HTTP_VERSION_2TLS);

    // CA bundle: an explicit override wins, then the bundle that ships with the
    // local conda/brew libcurl, then the platform defaults (macOS ships its own
    // trust store at /etc/ssl/cert.pem; Homebrew's curl uses openssl@3).
    const char* ca = std::getenv("NORDWIND_CAINFO");
    const char* const candidates[] = {
        "/home/hermes/browser_engine/env/ssl/cacert.pem",
        "/etc/ssl/cert.pem",
        "/opt/homebrew/etc/openssl@3/cert.pem",
        "/usr/local/etc/openssl@3/cert.pem",
        "/etc/ssl/certs/ca-certificates.crt",
    };
    if (ca && *ca) {
        curl_easy_setopt(curl, CURLOPT_CAINFO, ca);
    } else {
        for (const char* path : candidates) {
            if (access(path, R_OK) == 0) {
                curl_easy_setopt(curl, CURLOPT_CAINFO, path);
                break;
            }
        }
    }

    const CURLcode rc = curl_easy_perform(curl);
    long status = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    curl_slist_free_all(headers);

    if (rc != CURLE_OK) {
        error = curl_easy_strerror(rc);
        return false;
    }
    if (status >= 400) {
        error = "HTTP " + std::to_string(status);
        return false;
    }
    return true;
}

std::string url_join(const std::string& base, const std::string& ref) {
    if (ref.empty()) return base;
    if (is_http(ref) || ref.rfind("file://", 0) == 0) return ref;
    // A reference that carries its own scheme is already absolute and must never
    // be glued onto the base: Codex ships its search glyph as
    // `url('data:image/svg+xml;utf8,<svg…>')`, and rewriting that to
    // `/tmp/data:image/svg+xml;…` turned every such icon into a failed file read.
    if (ref[0] == '#') return base;
    {
        const size_t colon = ref.find(':');
        if (colon != std::string::npos && colon > 0) {
            bool scheme = true;
            for (size_t i = 0; i < colon; ++i) {
                const char c = ref[i];
                if (!(std::isalnum(static_cast<unsigned char>(c)) || c == '+' || c == '-' || c == '.')) {
                    scheme = false;
                    break;
                }
            }
            if (scheme) return ref;
        }
    }
    if (!is_http(base)) {
        // Local file: resolve relative to the file's directory.
        if (ref.rfind("//", 0) == 0) return ref.substr(2);
        const size_t slash = base.find_last_of('/');
        return slash == std::string::npos ? ref : base.substr(0, slash + 1) + ref;
    }
    if (ref.rfind("//", 0) == 0) return base.substr(0, base.find(':')) + ":" + ref;
    if (ref[0] == '/') return origin_of(base) + ref;
    if (ref.rfind("?", 0) == 0) {
        const size_t q = base.find('?');
        return (q == std::string::npos ? base : base.substr(0, q)) + ref;
    }

    // Relative path: drop the base's filename, then apply ../ segments.
    std::string dir = base;
    const size_t q = dir.find('?');
    if (q != std::string::npos) dir = dir.substr(0, q);
    const size_t hash = dir.find('#');
    if (hash != std::string::npos) dir = dir.substr(0, hash);
    const size_t scheme = dir.find("://");
    const size_t slash = dir.find_last_of('/');
    if (slash != std::string::npos && (scheme == std::string::npos || slash > scheme + 2)) {
        dir = dir.substr(0, slash + 1);
    } else {
        dir += "/";
    }

    std::string rel = ref;
    const size_t rq = rel.find('?');
    std::string query;
    if (rq != std::string::npos) {
        query = rel.substr(rq);
        rel = rel.substr(0, rq);
    }

    std::vector<std::string> parts;
    std::string cur;
    const std::string combined = dir + rel;
    // Start after the origin: its "http:" and host segments must not become
    // path components.
    const std::string origin = origin_of(combined);
    for (size_t i = origin.size(); i <= combined.size(); ++i) {
        if (i == combined.size() || combined[i] == '/') {
            if (cur == "..") {
                if (!parts.empty()) parts.pop_back();
            } else if (!cur.empty() && cur != ".") {
                parts.push_back(cur);
            }
            cur.clear();
        } else {
            cur.push_back(combined[i]);
        }
    }
    std::string out = origin;
    for (const std::string& p : parts) out += "/" + p;
    if (out.empty() || out == origin) out += "/";
    return out + query;
}

LoadedPage load_page(const std::string& arg) {
    LoadedPage page;
    if (is_http(arg)) {
        page.from_network = true;
        page.base_url = arg;
        if (!fetch_url(arg, page.html, page.error)) return page;
    } else {
        page.base_url = arg;
        page.html = read_file(arg);
        if (page.html.empty()) page.error = "cannot read " + arg;
    }
    return page;
}

std::string collect_css(const Node* doc, const std::string& base_url) {
    std::string out;
    walk_css(doc, base_url, out);
    return out;
}

void clear_css_cache() {
    sheet_cache().clear();
    cache_counters() = CssCacheCounters{};
}

CssCacheCounters css_cache_counters() {
    return cache_counters();
}

std::vector<std::string> collect_image_urls(const Node* doc, const std::string& base_url) {
    std::vector<std::string> out;
    std::vector<const Node*> stack{doc};
    while (!stack.empty()) {
        const Node* n = stack.back();
        stack.pop_back();
        for (const auto& c : n->children) stack.push_back(c.get());
        if (n->type != NodeType::Element || n->tag != "img") continue;
        std::string src = n->get_attr("src");
        if (src.empty()) src = n->get_attr("data-src");
        auto push = [&](std::string u) {
            if (u.empty() || u.rfind("data:", 0) == 0) return;
            if (!is_http(u)) u = is_http(base_url) ? url_join(base_url, u) : u;
            if (is_http(u)) out.push_back(u);
        };
        push(src);
        // layout picks a srcset candidate, not necessarily `src`; prefetch every
        // candidate so the layout-time URL is always a cache hit.
        const std::string srcset = n->get_attr("srcset");
        size_t i = 0;
        while (i < srcset.size()) {
            while (i < srcset.size() && (std::isspace(static_cast<unsigned char>(srcset[i])) || srcset[i] == ','))
                ++i;
            const size_t start = i;
            while (i < srcset.size() && !std::isspace(static_cast<unsigned char>(srcset[i]))) ++i;
            if (i > start) push(srcset.substr(start, i - start));
            while (i < srcset.size() && srcset[i] != ',') ++i;
        }
    }
    return out;
}

void load_font_faces(const std::vector<FontFace>& faces, const std::string& base_url) {
    if (faces.empty()) return;
    const bool debug = std::getenv("NW_DEBUG_TIME") != nullptr;
    const auto t0 = std::chrono::steady_clock::now();
    int fetched = 0, from_disk = 0, registered = 0, deduped = 0, unsupported = 0;
    long long fetched_bytes = 0;
    // A @font-face URL is content-addressed on every CDN this engine targets, so
    // the on-disk copy is authoritative: re-downloading it was 1.4s of the
    // load-time "cascade" figure, paid twice per page (before scripts and after
    // the post-script CSS re-collect).
    static std::set<std::string> registered_keys;
    const char* home = std::getenv("HOME");
    const std::string dir = std::string(home ? home : ".") + "/.hermes/cache/fonts";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    // This FreeType build has no Brotli, so a .woff2 face fails FT_New_Face with
    // "unknown file format". Downloading it anyway cost ~1.4s per page load for
    // zero glyphs. Prefer the first src url() this build can actually decode;
    // NW_FT_WOFF2=1 forces the attempt on a build that does have Brotli.
    static const bool woff2_ok = std::getenv("NW_FT_WOFF2") != nullptr;
    auto supported = [](const std::string& u) {
        if (woff2_ok) return true;
        std::string path = lowercase(u);
        const size_t q = path.find_first_of("?#");
        if (q != std::string::npos) path.resize(q);
        return !(path.size() >= 6 && path.compare(path.size() - 6, 6, ".woff2") == 0);
    };

    for (const FontFace& face : faces) {
        const std::string src_l = lowercase(face.src);
        std::string url;
        for (size_t at = src_l.find("url("); at != std::string::npos;
             at = src_l.find("url(", at + 4)) {
            const size_t close = face.src.find(')', at);
            if (close == std::string::npos) break;
            const std::string ref = strip_quotes(face.src.substr(at + 4, close - at - 4));
            if (ref.empty() || ref.rfind("data:", 0) == 0) continue;
            std::string candidate = ref;
            if (!is_http(candidate))
                candidate = is_http(base_url) ? url_join(base_url, ref) : ref;
            if (!supported(candidate)) continue;
            url = candidate;
            break;
        }
        if (url.empty()) {
            ++unsupported;
            if (debug) std::fprintf(stderr, "fonts-detail: skip unsupported %s\n", face.src.c_str());
            continue;
        }

        std::string ext = ".ttf";
        const std::string lu = lowercase(url);
        for (const char* e : {".woff2", ".woff", ".otf", ".ttf"}) {
            const size_t n = std::strlen(e);
            if (lu.size() > n && lu.compare(lu.size() - n, n, e) == 0) { ext = e; break; }
        }
        const std::string path = dir + "/" + std::to_string(std::hash<std::string>{}(url)) + ext;

        std::string body = read_file(path);
        bool disk = body.size() >= 64;
        if (disk) {
            ++from_disk;
        } else {
            body.clear();
            if (is_http(url)) {
                std::string err;
                if (!fetch_url(url, body, err) || body.empty()) continue;
            } else {
                body = read_file(url);
                if (body.empty()) continue;
            }
            if (body.size() < 64) continue;
            ++fetched;
            fetched_bytes += static_cast<long long>(body.size());
            std::ofstream out(path, std::ios::binary);
            if (!out) continue;
            out.write(body.data(), static_cast<std::streamsize>(body.size()));
        }

        // Only register a face FreeType can actually open: a registered path
        // that fails to load would paint no glyphs at all. A cached file that
        // FreeType rejects is a truncated earlier write, not a valid font:
        // delete it and fetch once more.
        if (!load_font(path, 16.0f)) {
            if (!disk) continue;
            std::filesystem::remove(path, ec);
            if (!is_http(url)) continue;
            std::string err;
            if (!fetch_url(url, body, err) || body.size() < 64) continue;
            ++fetched;
            fetched_bytes += static_cast<long long>(body.size());
            std::ofstream out(path, std::ios::binary);
            if (!out) continue;
            out.write(body.data(), static_cast<std::streamsize>(body.size()));
            if (!load_font(path, 16.0f)) continue;
        }

        std::string weight = lowercase(face.weight);
        const bool bold = weight.find("bold") != std::string::npos ||
                          (!weight.empty() && std::atoi(weight.c_str()) >= 600);
        // "\x1fb" would parse as one hex escape (0x1fb, out of range) and clang
        // rejects it; split the literal so the escape ends at the separator.
        const std::string key = face.family + "\x1f" + path + (bold ? "\x1f" "b" : "\x1f" "n");
        if (!registered_keys.insert(key).second) {
            ++deduped;
            continue;
        }
        register_font_face(face.family, path, bold);
        ++registered;
    }
    if (debug) {
        const double ms = std::chrono::duration<double, std::milli>(
                              std::chrono::steady_clock::now() - t0).count();
        std::fprintf(stderr,
                     "fonts-detail: faces %zu registered %d deduped %d unsupported %d | "
                     "disk %d fetch %d (%lld bytes) | %.1fms\n",
                     faces.size(), registered, deduped, unsupported, from_disk, fetched,
                     fetched_bytes, ms);
    }
}

}  // namespace nordwind
