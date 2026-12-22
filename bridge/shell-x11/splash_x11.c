/* The splash a window shows until the app presents its first frame (as bridge/shell/splash.c):
 * the app's logo (icon.png of the installed app) centred on a background colour derived from
 * the logo (its saturated average, darkened). Only the icon decides the colours (no theme). */
#include "x11shell.h"
#include <cairo.h>
#include <limits.h>
#include <math.h>
#include <xcb/xcb_image.h>

/* Average colour of the icon weighted by opacity and saturation, then softened: value 0.58, saturation 0.35..0.7. Greys give a neutral dark. */
static void pick_color(cairo_surface_t *icon, double *r, double *g, double *b)
{
    int w = cairo_image_surface_get_width(icon), h = cairo_image_surface_get_height(icon), st = cairo_image_surface_get_stride(icon);
    unsigned char *d = cairo_image_surface_get_data(icon);
    double sr = 0, sg = 0, sb = 0, sw = 0;
    for (int y = 0; y < h; y++)
        for (int x = 0; x < w; x++) {
            uint32_t p = *(uint32_t *)(d + y * st + x * 4);
            double a = (p >> 24) / 255.0;
            if (a < 0.1) continue;
            double pr = ((p >> 16) & 255) / 255.0 / a, pg = ((p >> 8) & 255) / 255.0 / a, pb = (p & 255) / 255.0 / a;
            double mx = fmax(pr, fmax(pg, pb)), mn = fmin(pr, fmin(pg, pb)), sat = mx > 0 ? (mx - mn) / mx : 0;
            double wt = a * sat * sat * (0.3 + mx);
            sr += pr * wt; sg += pg * wt; sb += pb * wt; sw += wt;
        }
    if (sw < 1e-3) { *r = *g = *b = 0.17; return; }
    double cr = fmin(sr / sw, 1), cg = fmin(sg / sw, 1), cb = fmin(sb / sw, 1);
    double mx = fmax(cr, fmax(cg, cb)), mn = fmin(cr, fmin(cg, cb)), sat = mx > 0 ? (mx - mn) / mx : 0;
    double sat2 = fmin(fmax(sat, 0.35), 0.7), v = 0.58, lo = v * (1 - sat2);
    double span = mx - mn;
    if (span < 1e-6) { *r = *g = *b = v; return; }
    *r = lo + (cr - mn) / span * (v - lo);
    *g = lo + (cg - mn) / span * (v - lo);
    *b = lo + (cb - mn) / span * (v - lo);
}

/* The splash as an X pixmap of the window's size (NULL when it could not be made). */
xcb_pixmap_t window_splash_pixmap(struct window *w, int width, int height)
{
    if (!w || !w->xwin || width <= 0 || height <= 0) return XCB_NONE;
    char path[PATH_MAX];
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    const char *pkg = w->package[0] ? w->package : "apklayer";
    if (xdg && *xdg) snprintf(path, sizeof path, "%s/apklayer/apps/%s/icon.png", xdg, pkg);
    else snprintf(path, sizeof path, "%s/.local/share/apklayer/apps/%s/icon.png", home ? home : "", pkg);
    cairo_surface_t *img = cairo_image_surface_create(CAIRO_FORMAT_RGB24, width, height);
    if (cairo_surface_status(img) != CAIRO_STATUS_SUCCESS) { cairo_surface_destroy(img); return XCB_NONE; }
    cairo_t *cr = cairo_create(img);
    cairo_surface_t *icon = cairo_image_surface_create_from_png(path);
    double r = 0.17, g = 0.17, b = 0.17;
    int have = cairo_surface_status(icon) == CAIRO_STATUS_SUCCESS;
    if (have) pick_color(icon, &r, &g, &b);
    cairo_pattern_t *bg = cairo_pattern_create_radial(width / 2.0, height / 2.0, 0, width / 2.0, height / 2.0, hypot(width, height) / 2);
    cairo_pattern_add_color_stop_rgb(bg, 0, fmin(r * 1.18, 1), fmin(g * 1.18, 1), fmin(b * 1.18, 1));
    cairo_pattern_add_color_stop_rgb(bg, 1, r * 0.82, g * 0.82, b * 0.82);
    cairo_set_source(cr, bg);
    cairo_paint(cr);
    cairo_pattern_destroy(bg);
    if (have) {
        double sz = fmin(width, height) * 0.3, iw = cairo_image_surface_get_width(icon), ih = cairo_image_surface_get_height(icon);
        double cap = 192.0 * window_scale(w) / 100;
        if (sz > cap) sz = cap;
        cairo_translate(cr, (width - sz) / 2, (height - sz) / 2);
        cairo_scale(cr, sz / iw, sz / ih);
        cairo_set_source_surface(cr, icon, 0, 0);
        cairo_pattern_set_filter(cairo_get_source(cr), CAIRO_FILTER_BEST);
        cairo_paint(cr);
    }
    cairo_surface_destroy(icon);
    cairo_destroy(cr);
    cairo_surface_flush(img);
    int stride = cairo_image_surface_get_stride(img);
    xcb_pixmap_t p = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 24, p, w->xwin, (uint16_t)width, (uint16_t)height);
    xcb_gcontext_t gc = xcb_generate_id(xc);
    xcb_create_gc(xc, gc, p, 0, NULL);
    if (stride == width * 4) {
        xcb_image_t *xi = xcb_image_create(width, height, XCB_IMAGE_FORMAT_Z_PIXMAP, 32, 24, 32, 32,
                                           XCB_IMAGE_ORDER_LSB_FIRST, XCB_IMAGE_ORDER_LSB_FIRST, NULL, 0, cairo_image_surface_get_data(img));
        if (xi) { xcb_image_put(xc, p, gc, xi, 0, 0, 0); xcb_image_destroy(xi); }
    } else for (int y = 0; y < height; y++) {
        const uint8_t *row = cairo_image_surface_get_data(img) + (size_t)y * (size_t)stride;
        xcb_put_image(xc, XCB_IMAGE_FORMAT_Z_PIXMAP, p, gc, (uint16_t)width, 1, 0, (int16_t)y, 0, 24, (uint32_t)(width * 4), row);
    }
    xcb_free_gc(xc, gc);
    cairo_surface_destroy(img);
    return p;
}
