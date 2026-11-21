#include "page.h"

#include "text.h"

#include <curl/curl.h>

#include <cctype>
#include <cstring>
#include <filesystem>
#include <cstdio>
#include <cstdlib>
#include <fcntl.h>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace nordwind {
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

void walk_css(const Node* n, const std::string& base_url, std::string& out,
              std::map<std::string, std::string>& cache) {
    if (n->tag == "style" && !n->children.empty()) {
        std::string css;
        for (const auto& c : n->children) {
            if (c->type == NodeType::Text) css += c->text;
        }
        out += css;
        out += "\n";
    } else if (wants_stylesheet(n)) {
        const std::string url = url_join(base_url, n->get_attr("href"));
        auto it = cache.find(url);
        if (it == cache.end()) {
            std::string body, err;
            if (is_http(url) && fetch_url(url, body, err)) {
                it = cache.emplace(url, body).first;
            } else {
                it = cache.emplace(url, std::string()).first;
                std::fprintf(stderr, "nordwind: stylesheet skipped: %s (%s)\n", url.c_str(),
                             err.c_str());
            }
        }
        out += it->second;
        out += "\n";
    }
    for (const auto& c : n->children) walk_css(c.get(), base_url, out, cache);
}

}  // namespace

bool fetch_url(const std::string& url, std::string& body, std::string& error) {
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

    CURL* curl = curl_easy_init();
    if (!curl) {
        error = "curl_easy_init failed";
        return false;
    }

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
    curl_easy_cleanup(curl);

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
    std::map<std::string, std::string> cache;
    walk_css(doc, base_url, out, cache);
    return out;
}

void load_font_faces(const std::vector<FontFace>& faces, const std::string& base_url) {
    if (faces.empty()) return;
    const char* home = std::getenv("HOME");
    const std::string dir = std::string(home ? home : ".") + "/.hermes/cache/fonts";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);

    for (const FontFace& face : faces) {
        const size_t at = lowercase(face.src).find("url(");
        if (at == std::string::npos) continue;
        const size_t close = face.src.find(')', at);
        if (close == std::string::npos) continue;
        const std::string ref = strip_quotes(face.src.substr(at + 4, close - at - 4));
        if (ref.empty() || ref.rfind("data:", 0) == 0) continue;
        std::string url = ref;
        if (!is_http(url)) url = is_http(base_url) ? url_join(base_url, ref) : ref;

        std::string body;
        if (is_http(url)) {
            std::string err;
            if (!fetch_url(url, body, err) || body.empty()) continue;
        } else {
            body = read_file(url);
            if (body.empty()) continue;
        }
        if (body.size() < 64) continue;

        std::string ext = ".ttf";
        const std::string lu = lowercase(url);
        for (const char* e : {".woff2", ".woff", ".otf", ".ttf"}) {
            const size_t n = std::strlen(e);
            if (lu.size() > n && lu.compare(lu.size() - n, n, e) == 0) { ext = e; break; }
        }
        const std::string path = dir + "/" + std::to_string(std::hash<std::string>{}(url)) + ext;
        {
            std::ofstream out(path, std::ios::binary);
            if (!out) continue;
            out.write(body.data(), static_cast<std::streamsize>(body.size()));
        }
        // Only register a face FreeType can actually open: a registered path
        // that fails to load would paint no glyphs at all.
        if (!load_font(path, 16.0f)) continue;

        std::string weight = lowercase(face.weight);
        const bool bold = weight.find("bold") != std::string::npos ||
                          (!weight.empty() && std::atoi(weight.c_str()) >= 600);
        register_font_face(face.family, path, bold);
    }
}

}  // namespace nordwind
