#include "layout.h"
#include "text.h"

#include <cmath>
#include <cstdio>
#include <string>

using namespace nordwind;

static int failures = 0;
static void check(bool cond, const char* what) {
    if (!cond) {
        std::printf("FAIL: %s\n", what);
        ++failures;
    }
}

int main() {
    check(init_text(), "freetype initialises");
    Font* font = load_font(default_regular_font(), 48);
    check(font != nullptr, "DejaVu Sans loads at 48px");
    if (!font) return 1;
    check(font->ascent > 30 && font->ascent < 60, "ascent is plausible for 48px");

    auto glyphs = shape_text(*font, "Hello");
    check(glyphs.size() == 5, "Hello shapes to five glyphs");
    float w = 0;
    bool all_advancing = true;
    for (const Glyph& g : glyphs) {
        w += g.advance;
        if (g.advance <= 0) all_advancing = false;
    }
    std::printf("shaped 'Hello' at 48px -> %.2f px wide, %zu glyphs\n", w, glyphs.size());
    check(all_advancing, "every glyph has a positive advance");
    check(w > 90 && w < 140, "width of 'Hello' is in the expected band");

    // Kerning/last-glyph sanity: shaped width equals the measure hook.
    const float measured = measure_text_width("Hello", 48, false);
    check(std::fabs(measured - w) < 0.01f, "layout measurement uses shaped advances");

    Font* bold = load_font(default_bold_font(), 48);
    check(bold != nullptr, "bold face loads");
    if (bold) {
        const float bw = measure_text_width("Hello", 48, true);
        std::printf("bold 'Hello' -> %.2f px\n", bw);
        check(bw > w - 0.5f, "bold is at least as wide as regular");
    }

    // Caching: same face+size must return the same object.
    check(load_font(default_regular_font(), 48) == font, "font cache returns the same face");

    // Empty / UTF-8 beyond ASCII must not crash.
    check(shape_text(*font, "").empty(), "empty string shapes to nothing");
    check(!shape_text(*font, "\xE2\x86\x92").empty(), "UTF-8 arrow shapes to a glyph");

    if (failures == 0) std::printf("test_shaping: all checks passed\n");
    return failures == 0 ? 0 : 1;
}
