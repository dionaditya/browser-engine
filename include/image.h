#pragma once
#include <string>
#include <vector>

namespace nordwind {

// A decoded RGBA8 bitmap, cached for the life of the process.
struct Image {
    int width = 0;
    int height = 0;
    std::vector<unsigned char> rgba;
};

// Loads (and caches) the image at `url`, which may be http(s) or a local path.
// Returns nullptr when the bytes cannot be fetched or decoded.
const Image* load_image(const std::string& url);

// Fetches and decodes `urls` in parallel (N threads) so layout does not pay one
// network round-trip per image, serially. Safe to call before a layout pass.
void prefetch_images(const std::vector<std::string>& urls, int workers = 24);

}  // namespace nordwind
