// Skity backend's stand-in for cairo-ft.h: the FT_Face -> font-face bridge.
#pragma once
#include "cairo.h"

#include <ft2build.h>
#include FT_FREETYPE_H

#ifdef __cplusplus
extern "C" {
#endif

// In this backend the returned font face resolves the FreeType face back to the
// font file it was loaded from (nordwind's text.cpp keeps that mapping), because
// Skity builds its typeface from a path. `load_flags` is accepted and ignored.
cairo_font_face_t* cairo_ft_font_face_create_for_ft_face(FT_Face face, int load_flags);
void cairo_font_face_destroy(cairo_font_face_t* font_face);

#ifdef __cplusplus
}
#endif
