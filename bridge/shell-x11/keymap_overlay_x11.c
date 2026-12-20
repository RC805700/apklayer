/* The key mapping editor's overlay on X11. The Wayland shell draws it into a
 * subsurface over the app's window (bridge/shell/keymap_overlay.c); X11 windows
 * have no subsurfaces and the app's window contents belong to the display's
 * frames, so the editor's live overlay is not shown here yet. The PNG export
 * (tests) is kept: it is plain cairo. */
#include "x11shell.h"

void keymap_overlay_draw(struct window *w, void (*draw)(cairo_t *, int, int, void *), void *ctx)
{
    (void)w; (void)draw; (void)ctx;
    if (debug_input) fprintf(stderr, "[x11-shell] keymap editor overlay: not shown on X11\n");
}

void keymap_overlay_forget(struct window *w) { (void)w; }

void keymap_overlay_png(struct window *w, void (*draw)(cairo_t *, int, int, void *), void *ctx, const char *path)
{
    if (!w || !path) return;
    int lw, lh;
    window_app_size(w, &lw, &lh);
    if (lw <= 0 || lh <= 0) return;
    int scale = output_scale > 0 ? output_scale : 100;
    int pw = (lw * scale + 99) / 100, ph = (lh * scale + 99) / 100;
    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, pw, ph);
    cairo_t *cr = cairo_create(sf);
    cairo_scale(cr, (double)pw / lw, (double)ph / lh);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    draw(cr, lw, lh, ctx);
    cairo_destroy(cr);
    cairo_surface_write_to_png(sf, path);
    cairo_surface_destroy(sf);
}
