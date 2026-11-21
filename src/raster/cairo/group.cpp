// cairo backend: nordwind's opacity-group hook. cairo already sizes a group to
// the clip extents and composites it with pixman, so the box hint is ignored.
#include <cairo.h>

namespace nordwind {
void nw_push_group_rect(cairo_t* cr, double /*x*/, double /*y*/, double /*w*/, double /*h*/) {
    cairo_push_group(cr);
}
}  // namespace nordwind
