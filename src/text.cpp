#include "text.h"

#include <hb-ft.h>

#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>
#include <unistd.h>

namespace nordwind {
namespace {

FT_Library g_ft = nullptr;
std::map<std::string, std::unique_ptr<Font>> g_cache;
// FT_Face -> source file, for paint backends that cannot derive a font object
// from a face (see font_path_for_face in text.h).
std::map<const void*, std::string> g_face_paths;

// Font files are resolved at first use: NW_FONT_DIR first (the macOS package
// ships DejaVu next to the binary so text metrics match the Linux renders),
// then the usual Linux and Homebrew locations. The last entry is the historical
// hard-coded path, kept so a missing install fails the same way it always did.
std::string find_font_file(const char* name) {
    std::vector<std::string> dirs;
    if (const char* env = std::getenv("NW_FONT_DIR"); env && *env) dirs.emplace_back(env);
    dirs.emplace_back("/usr/share/fonts/truetype/dejavu");
    dirs.emplace_back("/usr/local/share/fonts/dejavu");
    dirs.emplace_back("/usr/share/fonts/dejavu");
    dirs.emplace_back("/opt/homebrew/share/fonts/dejavu");
    dirs.emplace_back("/Library/Fonts");
    for (const std::string& dir : dirs) {
        const std::string path = dir + "/" + name;
        if (access(path.c_str(), R_OK) == 0) return path;
    }
    return std::string("/usr/share/fonts/truetype/dejavu/") + name;
}

const char* font_file(const char* name) {
    static std::map<std::string, std::string> resolved;
    auto it = resolved.find(name);
    if (it != resolved.end()) return it->second.c_str();
    return resolved.emplace(name, find_font_file(name)).first->second.c_str();
}

const char* kRegular() { return font_file("DejaVuSerif.ttf"); }
const char* kBold() { return font_file("DejaVuSerif-Bold.ttf"); }
const char* kSans() { return font_file("DejaVuSans.ttf"); }
const char* kSansBold() { return font_file("DejaVuSans-Bold.ttf"); }
const char* kMono() { return font_file("DejaVuSansMono.ttf"); }
const char* kMonoBold() { return font_file("DejaVuSansMono-Bold.ttf"); }

std::string key_of(const std::string& path, float size_px) {
    return path + "|" + std::to_string(static_cast<int>(size_px * 64));
}

std::string lower_ascii(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

}  // namespace

namespace {
// @font-face families, "lowercased family|bold" -> file path.
std::map<std::string, std::string> g_faces_reg;
std::string face_key(const std::string& family, bool bold) {
    std::string f = lower_ascii(family);
    // A CSS font-family list: the first name is the one a @font-face defines.
    const size_t comma = f.find(',');
    if (comma != std::string::npos) f = f.substr(0, comma);
    while (!f.empty() && (f.front() == ' ' || f.front() == '"' || f.front() == '\'')) f.erase(f.begin());
    while (!f.empty() && (f.back() == ' ' || f.back() == '"' || f.back() == '\'')) f.pop_back();
    return f + "|" + (bold ? "b" : "r");
}
}  // namespace

void register_font_face(const std::string& family, const std::string& path, bool bold) {
    if (family.empty() || path.empty()) return;
    g_faces_reg[face_key(family, bold)] = path;
}

const char* default_regular_font() { return kRegular(); }
const char* default_bold_font() { return kBold(); }

const char* font_path_for_family(const std::string& family, bool bold) {
    // A @font-face for this family wins over the generic mapping; a regular
    // face also serves bold when no bold face was declared.
    auto it = g_faces_reg.find(face_key(family, bold));
    if (it == g_faces_reg.end() && bold) it = g_faces_reg.find(face_key(family, false));
    if (it != g_faces_reg.end()) return it->second.c_str();
    const std::string f = lower_ascii(family);
    if (f.find("mono") != std::string::npos || f.find("courier") != std::string::npos)
        return bold ? kMonoBold() : kMono();
    if (f.find("sans") != std::string::npos || f.find("arial") != std::string::npos ||
        f.find("helvetica") != std::string::npos || f.find("verdana") != std::string::npos ||
        f.find("roboto") != std::string::npos || f.find("inter") != std::string::npos ||
        f.find("segoe") != std::string::npos || f.find("system") != std::string::npos ||
        f.find("ui-") != std::string::npos)
        return bold ? kSansBold() : kSans();
    // Everything else (serif, times, georgia, and the default) uses the serif
    // face, which is what a browser picks for unstyled documents.
    return bold ? kBold() : kRegular();
}

Font* load_font_for(const std::string& family, float size_px, bool bold) {
    return load_font(font_path_for_family(family, bold), size_px);
}

namespace {

bool font_covers(FT_Face face, const std::string& utf8) {
    if (!face) return true;
    size_t i = 0;
    while (i < utf8.size()) {
        unsigned char c = static_cast<unsigned char>(utf8[i]);
        uint32_t cp = 0;
        size_t n = 0;
        if (c < 0x80) { cp = c; n = 1; }
        else if ((c & 0xE0) == 0xC0) { cp = c & 0x1F; n = 2; }
        else if ((c & 0xF0) == 0xE0) { cp = c & 0x0F; n = 3; }
        else if ((c & 0xF8) == 0xF0) { cp = c & 0x07; n = 4; }
        else { ++i; continue; }
        if (i + n > utf8.size()) return false;
        for (size_t k = 1; k < n; ++k)
            cp = (cp << 6) | (static_cast<unsigned char>(utf8[i + k]) & 0x3F);
        i += n;
        // Whitespace and controls never need a glyph.
        if (cp < 0x20 || cp == 0x7F) continue;
        if (FT_Get_Char_Index(face, cp) == 0) return false;
    }
    return true;
}

std::vector<std::string> fallback_font_paths() {
    std::vector<std::string> out;
    if (const char* p = std::getenv("NW_FALLBACK_FONT")) out.push_back(p);
    if (const char* home = std::getenv("HOME")) {
        const std::string dir = std::string(home) + "/.hermes/cache/fonts/";
        out.push_back(dir + "NotoSansThai.ttf");
        out.push_back(dir + "NotoSansThai-Regular.ttf");
    }
    out.push_back("/usr/share/fonts/truetype/noto/NotoSansThai-Regular.ttf");
    out.push_back("/usr/share/fonts/opentype/noto/NotoSansThai-Regular.ttf");
    return out;
}

}  // namespace

// Picks a face that can actually draw `text`. Browsers fall back per glyph; a
// single primary face here meant a Thai page rendered as boxes because the
// requested family (Arial/Google Sans) only resolves to DejaVu, which has no
// Thai coverage. Run-level fallback is enough for labels and paragraphs: the
// whole run is shaped with the face that covers it.
Font* load_font_for_text(const std::string& family, float size_px, bool bold,
                         const std::string& text) {
    Font* primary = load_font_for(family, size_px, bold);
    if (!primary || text.empty()) return primary;
    // ASCII is covered by every face we load; only non-ASCII can need a fallback.
    // Scanning coverage per word on a text-heavy page cost more than shaping
    // itself (Wikipedia's article: 11k unique words).
    bool non_ascii = false;
    for (unsigned char c : text)
        if (c >= 0x80) { non_ascii = true; break; }
    if (!non_ascii) return primary;
    if (font_covers(primary->shape_face, text)) return primary;
    for (const std::string& path : fallback_font_paths()) {
        Font* fb = load_font(path, size_px);
        if (fb && font_covers(fb->shape_face, text)) return fb;
    }
    return primary;
}

float normal_line_height_ratio(const std::string& family, bool bold) {
    // Browsers derive `normal` from the face metrics: (ascender - descender +
    // lineGap) / unitsPerEm. DejaVu Serif/Sans both come out near 1.164.
    Font* font = load_font(font_path_for_family(family, bold), 100.0f);
    if (!font || !font->face) return 1.164f;
    FT_Face face = font->face;
    const float upem = static_cast<float>(face->units_per_EM ? face->units_per_EM : 2048);
    const float ratio = (static_cast<float>(face->ascender) - static_cast<float>(face->descender) +
                         static_cast<float>(face->height) * 0.0f) /
                        upem;
    if (ratio <= 0.5f || ratio > 3.0f) return 1.164f;
    return ratio;
}

bool init_text() {
    if (g_ft) return true;
    if (FT_Init_FreeType(&g_ft) != 0) {
        g_ft = nullptr;
        return false;
    }
    return true;
}

Font* load_font(const std::string& path, float size_px) {
    if (!init_text()) return nullptr;
    const std::string key = key_of(path, size_px);
    auto it = g_cache.find(key);
    if (it != g_cache.end()) return it->second.get();

    auto font = std::make_unique<Font>();
    font->path = path;
    font->size_px = size_px;
    FT_Face face = nullptr;
    if (FT_New_Face(g_ft, path.c_str(), 0, &face) != 0) return nullptr;
    if (FT_Set_Char_Size(face, 0, static_cast<FT_F26Dot6>(size_px * 64.0f), 72, 72) != 0) {
        FT_Done_Face(face);
        return nullptr;
    }
    font->face = face;
    g_face_paths[face] = path;
    // Shaping face: same file, same size, never handed to cairo.
    FT_Face shape_face = nullptr;
    if (FT_New_Face(g_ft, path.c_str(), 0, &shape_face) == 0) {
        if (FT_Set_Char_Size(shape_face, 0, static_cast<FT_F26Dot6>(size_px * 64.0f), 72, 72) != 0) {
            FT_Done_Face(shape_face);
            shape_face = nullptr;
        }
    }
    font->shape_face = shape_face;
    if (shape_face) g_face_paths[shape_face] = path;
    font->ascent = static_cast<float>(face->size->metrics.ascender) / 64.0f;
    font->descent = static_cast<float>(face->size->metrics.descender) / 64.0f;
    Font* raw = font.get();
    g_cache.emplace(key, std::move(font));
    return raw;
}

std::vector<Glyph> shape_text(const Font& font, const std::string& utf8) {
    std::vector<Glyph> out;
    // Never shape through `face`: cairo owns its size and moves it per device
    // scale. `shape_face` is ours and stays at the design size.
    FT_Face face = font.shape_face ? font.shape_face : font.face;
    if (!face || utf8.empty()) return out;

    // Cross-pass shaped-run cache, the same idea as Nordstjernen's
    // ns-shape-cache.c: a word is measured for line breaking, then shaped again
    // when its TextBox is emitted, and the whole document is laid out twice (a
    // pre-script frame, then the post-script one), so identical bytes are
    // shaped over and over. hb_shape on a run depends only on the face, the
    // size and the text here (no pre/post context is set), so that is the key.
    struct ShapeKey {
        std::string text, path;
        int size64;
        bool operator==(const ShapeKey& o) const {
            return size64 == o.size64 && path == o.path && text == o.text;
        }
    };
    struct ShapeKeyHash {
        size_t operator()(const ShapeKey& k) const {
            size_t h = std::hash<std::string>{}(k.text);
            h ^= std::hash<std::string>{}(k.path) + 0x9e3779b97f4a7c15ull + (h << 6) + (h >> 2);
            h ^= static_cast<size_t>(k.size64) * 0x9e3779b97f4a7c15ull;
            return h;
        }
    };
    static std::unordered_map<ShapeKey, std::vector<Glyph>, ShapeKeyHash> cache;
    static long long hits = 0, misses = 0;
    const ShapeKey key{utf8, font.path, static_cast<int>(font.size_px * 64.0f)};
    auto hit = cache.find(key);
    if (hit != cache.end()) {
        ++hits;
        if (std::getenv("NW_DEBUG_TEXT_CACHE"))
            std::fprintf(stderr, "shape-cache: hit %lld miss %lld entries %zu\n", hits, misses,
                         cache.size());
        return hit->second;
    }
    ++misses;
    if (cache.size() >= 50000) cache.clear();

    // A HarfBuzz font wraps an FT_Face and is expensive to build; one per face
    // is enough. Reusing the buffer too — line breaking shapes thousands of
    // words, and create/destroy per call was ~1ms each (11k unique words = 14s
    // on a Wikipedia article).
    static std::unordered_map<FT_Face, hb_font_t*> hb_fonts;
    auto it = hb_fonts.find(face);
    hb_font_t* hbfont = nullptr;
    if (it == hb_fonts.end()) {
        hbfont = hb_ft_font_create_referenced(face);
        hb_fonts.emplace(face, hbfont);
    } else {
        hbfont = it->second;
    }
    static hb_buffer_t* buf = nullptr;
    if (!buf) buf = hb_buffer_create();
    hb_buffer_clear_contents(buf);
    hb_buffer_add_utf8(buf, utf8.c_str(), static_cast<int>(utf8.size()), 0,
                       static_cast<int>(utf8.size()));
    hb_buffer_guess_segment_properties(buf);
    hb_shape(hbfont, buf, nullptr, 0);

    unsigned int count = 0;
    const hb_glyph_info_t* infos = hb_buffer_get_glyph_infos(buf, &count);
    const hb_glyph_position_t* pos = hb_buffer_get_glyph_positions(buf, &count);

    out.reserve(count);
    float cursor = 0;
    for (unsigned int i = 0; i < count; ++i) {
        Glyph g;
        g.glyph_id = infos[i].codepoint;
        g.x = cursor + static_cast<float>(pos[i].x_offset) / 64.0f;
        g.y = static_cast<float>(pos[i].y_offset) / 64.0f;
        g.advance = static_cast<float>(pos[i].x_advance) / 64.0f;
        cursor += g.advance;
        out.push_back(g);
    }

    // Only runs that fit the cache: a huge text node (a script's pre block,
    // an inline JSON blob) would evict everything useful for one hit.
    if (utf8.size() <= 4096) cache.emplace(key, out);
    if (std::getenv("NW_DEBUG_TEXT_CACHE"))
        std::fprintf(stderr, "shape-cache: hit %lld miss %lld entries %zu\n", hits, misses,
                     cache.size());
    return out;
}

std::string font_path_for_face(FT_Face face) {
    auto it = g_face_paths.find(face);
    return it == g_face_paths.end() ? std::string() : it->second;
}

}  // namespace nordwind
