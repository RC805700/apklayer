/* The navigation bar's cairo drawing (navbar.c): Android's bar with Back only (a triangle,
 * left of the centre; no Home or Recents: the compositor has its own, owner 2026-11-09),
 * light or dark like the instance, with the ripple of a held button. */
#include "navbar_draw.h"

#include <math.h>
#include <cairo.h>

enum { NAV_NONE = -1, NAV_BAR = 0, NAV_BACK = 1 };  /* navbar.h without its Wayland types */

/* The centre of Back, in logical pixels: a quarter of the width, where Android puts it. */
static double button_cx(int lw) { return lw / 4.0; }

void navbar_draw_pixels(void *px, int pw, int ph, int lw, int lh, int dark, int pressed)
{
    if (!px || pw <= 0 || ph <= 0 || lw <= 0 || lh <= 0) return;
    cairo_surface_t *sf = cairo_image_surface_create_for_data(px, CAIRO_FORMAT_ARGB32, pw, ph, pw * 4);
    cairo_t *cr = cairo_create(sf);
    cairo_scale(cr, (double)pw / lw, (double)ph / lh);
    double bg = dark ? 0.0 : 0.957, fg = dark ? 1.0 : 0.2, r = lh * 0.19;  /* Android: black bar, white icons; light: #f4f4f4, grey icons */
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgb(cr, bg, bg, bg);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    cairo_set_line_width(cr, lh / 24.0);
    cairo_set_line_join(cr, CAIRO_LINE_JOIN_ROUND);
    {
        double cx = button_cx(lw), cy = lh / 2.0;
        if (pressed == NAV_BACK) {  /* the ripple of a held button */
            cairo_set_source_rgba(cr, fg, fg, fg, 0.18);
            cairo_arc(cr, cx, cy, lh * 0.42, 0, 2 * M_PI);
            cairo_fill(cr);
        }
        cairo_set_source_rgba(cr, fg, fg, fg, 0.9);
        cairo_move_to(cr, cx - r * 0.85, cy);
        cairo_line_to(cr, cx + r * 0.75, cy - r);
        cairo_line_to(cr, cx + r * 0.75, cy + r);
        cairo_close_path(cr);
        cairo_stroke(cr);
    }
    cairo_destroy(cr);
    cairo_surface_destroy(sf);
}
