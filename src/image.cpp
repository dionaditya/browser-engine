#include "image.h"

#include "page.h"

#include <cstdio>
#include <cstdlib>
#include <atomic>
#include <algorithm>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <sstream>

#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"

namespace nordwind {
namespace {

bool is_http(const std::string& s) {
    return s.rfind("http://", 0) == 0 || s.rfind("https://", 0) == 0;
}

std::string read_file(const std::string& path) {
    std::ifstream in(path, std::ios::binary);
    if (!in) return {};
    std::stringstream ss;
    ss << in.rdbuf();
    return ss.str();
}

}  // namespace

namespace {
std::map<std::string, std::unique_ptr<Image>>& image_cache() {
    static std::map<std::string, std::unique_ptr<Image>> cache;
    return cache;
}
std::mutex& image_cache_mutex() {
    static std::mutex m;
    return m;
}
}  // namespace

const Image* load_image(const std::string& url) {
    // Cache, including negative results, so a page full of broken <img> does not
    // re-fetch on every layout pass.
    auto& cache = image_cache();
    {
        std::lock_guard<std::mutex> lock(image_cache_mutex());
        auto it = cache.find(url);
        if (it != cache.end()) return it->second.get();
    }

    std::string bytes;
    std::string err;
    if (is_http(url)) {
        fetch_url(url, bytes, err);
    } else {
        bytes = read_file(url);
    }

    auto img = std::make_unique<Image>();
    if (!bytes.empty()) {
        int w = 0, h = 0, comp = 0;
        unsigned char* pixels = stbi_load_from_memory(
            reinterpret_cast<const unsigned char*>(bytes.data()), static_cast<int>(bytes.size()),
            &w, &h, &comp, 4);
        if (pixels) {
            img->width = w;
            img->height = h;
            img->rgba.assign(pixels, pixels + static_cast<size_t>(w) * h * 4);
            stbi_image_free(pixels);
        } else if (bytes.rfind("<svg", 0) != std::string::npos ||
                   bytes.find("<svg") < 4000) {
            // Vector art: we cannot rasterise it yet, but its intrinsic size
            // still matters for layout, so scrape width/height or viewBox.
            auto num = [&](const char* key) -> int {
                const size_t at = bytes.find(key);
                if (at == std::string::npos) return 0;
                return std::atoi(bytes.c_str() + at + std::strlen(key));
            };
            int sw = num("width=\"");
            int sh = num("height=\"");
            if ((sw <= 0 || sh <= 0)) {
                const size_t vb = bytes.find("viewBox=\"");
                if (vb != std::string::npos) {
                    int a = 0, b = 0, c = 0, d = 0;
                    if (std::sscanf(bytes.c_str() + vb + 9, "%d %d %d %d", &a, &b, &c, &d) == 4) {
                        sw = c - a;
                        sh = d - b;
                    }
                }
            }
            img->width = sw;
            img->height = sh;
        } else {
            std::fprintf(stderr, "nordwind: image decode failed: %s\n", url.c_str());
        }
    }

    const Image* raw = img.get();
    {
        std::lock_guard<std::mutex> lock(image_cache_mutex());
        cache[url] = std::move(img);
    }
    return raw->width > 0 ? raw : nullptr;
}

void prefetch_images(const std::vector<std::string>& urls, int workers) {
    if (urls.empty()) return;
    std::unordered_set<std::string> seen;
    std::vector<std::string> todo;
    for (const std::string& u : urls) {
        if (u.empty() || u.rfind("data:", 0) == 0) continue;
        if (seen.insert(u).second) todo.push_back(u);
    }
    if (todo.empty()) return;
    std::atomic<size_t> next{0};
    auto run = [&] {
        for (;;) {
            const size_t i = next.fetch_add(1);
            if (i >= todo.size()) return;
            load_image(todo[i]);
        }
    };
    const int n = std::max(1, std::min<int>(workers, static_cast<int>(todo.size())));
    std::vector<std::thread> pool;
    pool.reserve(static_cast<size_t>(n));
    for (int i = 0; i < n; ++i) pool.emplace_back(run);
    for (auto& t : pool) t.join();
}

}  // namespace nordwind
