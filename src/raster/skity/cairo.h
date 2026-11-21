// Cairo-compatible drawing API implemented on top of Skity's software
// rasteriser. This is NOT cairo: it implements exactly the subset of the cairo
// API that nordwind's painter uses, so paint.cpp can be compiled against either
// backend (CMake option NW_RASTER=cairo|skity) without a single line of paint
// logic changing. Built for A/B rendering: same geometry, different rasteriser.
#pragma once

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct _cairo_surface cairo_surface_t;
typedef struct _cairo cairo_t;
typedef struct _cairo_pattern cairo_pattern_t;
typedef struct _cairo_font_face cairo_font_face_t;

typedef enum {
    CAIRO_STATUS_SUCCESS = 0,
    CAIRO_STATUS_INVALID_STATUS,
    CAIRO_STATUS_NULL_POINTER,
    CAIRO_STATUS_NO_MEMORY,
    CAIRO_STATUS_SURFACE_TYPE_MISMATCH,
} cairo_status_t;

typedef enum {
    CAIRO_FORMAT_ARGB32 = 0,
    CAIRO_FORMAT_RGB24 = 1,
    CAIRO_FORMAT_A8 = 2,
} cairo_format_t;

typedef enum {
    CAIRO_SURFACE_TYPE_IMAGE = 0,
    CAIRO_SURFACE_TYPE_OTHER = 1,
} cairo_surface_type_t;

typedef enum {
    CAIRO_FILL_RULE_WINDING = 0,
    CAIRO_FILL_RULE_EVEN_ODD = 1,
} cairo_fill_rule_t;

typedef enum {
    CAIRO_EXTEND_NONE = 0,
    CAIRO_EXTEND_REPEAT = 1,
    CAIRO_EXTEND_REFLECT = 2,
    CAIRO_EXTEND_PAD = 3,
} cairo_extend_t;

typedef struct {
    double xx, yx, xy, yy, x0, y0;
} cairo_matrix_t;

typedef struct {
    unsigned long index;
    double x, y;
} cairo_glyph_t;

void cairo_matrix_init(cairo_matrix_t* matrix, double xx, double yx, double xy, double yy,
                       double x0, double y0);

// --- surfaces -----------------------------------------------------------
cairo_surface_t* cairo_image_surface_create(cairo_format_t format, int width, int height);
cairo_surface_t* cairo_image_surface_create_for_data(unsigned char* data, cairo_format_t format,
                                                     int width, int height, int stride);
cairo_surface_t* cairo_image_surface_create_from_png(const char* filename);
void cairo_surface_destroy(cairo_surface_t* surface);
cairo_status_t cairo_surface_status(cairo_surface_t* surface);
void cairo_surface_flush(cairo_surface_t* surface);
void cairo_surface_mark_dirty(cairo_surface_t* surface);
unsigned char* cairo_image_surface_get_data(cairo_surface_t* surface);
int cairo_image_surface_get_stride(cairo_surface_t* surface);
int cairo_image_surface_get_width(cairo_surface_t* surface);
int cairo_image_surface_get_height(cairo_surface_t* surface);
cairo_surface_type_t cairo_surface_get_type(cairo_surface_t* surface);
cairo_status_t cairo_surface_write_to_png(cairo_surface_t* surface, const char* filename);
typedef cairo_status_t (*cairo_write_func_t)(void* closure, const unsigned char* data,
                                             unsigned int length);
cairo_status_t cairo_surface_write_to_png_stream(cairo_surface_t* surface,
                                                 cairo_write_func_t write_func, void* closure);
const char* cairo_status_to_string(cairo_status_t status);

// --- context ------------------------------------------------------------
cairo_t* cairo_create(cairo_surface_t* target);
void cairo_destroy(cairo_t* cr);
cairo_surface_t* cairo_get_target(cairo_t* cr);

void cairo_save(cairo_t* cr);
void cairo_restore(cairo_t* cr);

void cairo_new_path(cairo_t* cr);
void cairo_new_sub_path(cairo_t* cr);
void cairo_move_to(cairo_t* cr, double x, double y);
void cairo_line_to(cairo_t* cr, double x, double y);
void cairo_curve_to(cairo_t* cr, double x1, double y1, double x2, double y2, double x3, double y3);
void cairo_close_path(cairo_t* cr);
void cairo_rectangle(cairo_t* cr, double x, double y, double w, double h);
void cairo_arc(cairo_t* cr, double cx, double cy, double radius, double angle1, double angle2);
void cairo_fill(cairo_t* cr);
void cairo_fill_preserve(cairo_t* cr);
void cairo_stroke(cairo_t* cr);
void cairo_clip(cairo_t* cr);
void cairo_set_fill_rule(cairo_t* cr, cairo_fill_rule_t rule);
void cairo_set_line_width(cairo_t* cr, double width);

void cairo_translate(cairo_t* cr, double tx, double ty);
void cairo_scale(cairo_t* cr, double sx, double sy);
void cairo_rotate(cairo_t* cr, double angle);
void cairo_transform(cairo_t* cr, const cairo_matrix_t* matrix);
void cairo_user_to_device(cairo_t* cr, double* x, double* y);
void cairo_user_to_device_distance(cairo_t* cr, double* dx, double* dy);

void cairo_set_source_rgb(cairo_t* cr, double red, double green, double blue);
void cairo_set_source_rgba(cairo_t* cr, double red, double green, double blue, double alpha);
void cairo_set_source(cairo_t* cr, cairo_pattern_t* pattern);
void cairo_set_source_surface(cairo_t* cr, cairo_surface_t* surface, double x, double y);
void cairo_paint(cairo_t* cr);
void cairo_paint_with_alpha(cairo_t* cr, double alpha);

void cairo_push_group(cairo_t* cr);
void cairo_pop_group_to_source(cairo_t* cr);

// --- patterns -----------------------------------------------------------
cairo_pattern_t* cairo_pattern_create_linear(double x0, double y0, double x1, double y1);
cairo_pattern_t* cairo_pattern_create_radial(double cx0, double cy0, double radius0, double cx1,
                                             double cy1, double radius1);
void cairo_pattern_add_color_stop_rgba(cairo_pattern_t* pattern, double offset, double red,
                                       double green, double blue, double alpha);
void cairo_pattern_set_matrix(cairo_pattern_t* pattern, const cairo_matrix_t* matrix);
void cairo_pattern_set_extend(cairo_pattern_t* pattern, cairo_extend_t extend);
void cairo_pattern_destroy(cairo_pattern_t* pattern);

// --- text ---------------------------------------------------------------
void cairo_set_font_face(cairo_t* cr, cairo_font_face_t* font_face);
void cairo_set_font_size(cairo_t* cr, double size);
void cairo_show_glyphs(cairo_t* cr, const cairo_glyph_t* glyphs, int num_glyphs);

#ifdef __cplusplus
}
#endif
