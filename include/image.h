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

}  // namespace nordwind
