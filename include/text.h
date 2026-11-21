#pragma once
#include <ft2build.h>
#include FT_FREETYPE_H

#include <hb.h>

#include <cstdint>
#include <string>
#include <vector>

namespace nordwind {

struct Font {
    FT_Face face = nullptr;
    std::string path;
    float size_px = 0;
    float ascent = 0;   // px
    float descent = 0;  // px
};

struct Glyph {
    uint32_t glyph_id = 0;
    float x = 0, y = 0;
    float advance = 0;
};

// Initialises FreeType + HarfBuzz once; safe to call repeatedly.
bool init_text();

// Loads (and caches) a face at a pixel size. Returns nullptr on failure.
Font* load_font(const std::string& path, float size_px);

// Generic families: "serif" (default), "sans-serif"/"sans", "monospace"/"mono".
// `family` may be a CSS font-family list; the first generic wins, else the
// first name is matched loosely.
const char* font_path_for_family(const std::string& family, bool bold);
Font* load_font_for(const std::string& family, float size_px, bool bold);

// Registers a webfont face from @font-face: `family` is matched before the
// generic mapping in font_path_for_family(). The file must be a local path the
// loader has already downloaded.
void register_font_face(const std::string& family, const std::string& path, bool bold);

// `normal` line-height contribution as a multiple of font-size, from the face's
// ascent/descent/line-gap the way browsers compute it.
float normal_line_height_ratio(const std::string& family, bool bold);

// Default faces: DejaVu Sans regular / bold.
const char* default_regular_font();
const char* default_bold_font();

std::vector<Glyph> shape_text(const Font& font, const std::string& utf8);
}
