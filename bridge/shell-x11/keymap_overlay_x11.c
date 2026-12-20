/* The key mapping editor's overlay on X11 (docs/KEYMAP.md): where the Wayland shell puts a
 * subsurface over the app's window, this is an override-redirect X window over it, its input
 * shape empty so the pointer and touches reach the app below, its bounding shape from the
 * drawing's alpha so only the marks show (with or without a compositing manager). The editor's
 * cairo code (km_edit_draw, keymap_edit.c) draws it, and it follows the app window's position
 * and size (keymap_overlay_follow on configure events). */
#include "x11shell.h"
#include <xcb/shape.h>

static struct window *owner;
static xcb_window_t win;
static xcb_visualid_t visual;
static uint8_t depth;
static int vw, vh;                      /* the overlay's size now */
static void (*last_draw)(cairo_t *, int, int, void *);
static void *last_ctx;
static uint32_t last_serial;            /* the app window's last seen configure */

/* A 32-bit TrueColor visual for ARGB blending under a compositor, else the screen's. */
static xcb_visualid_t pick_visual(uint8_t *d)
{
    xcb_depth_iterator_t di = xcb_screen_allowed_depths_iterator(screen);
    for (; di.rem; xcb_depth_next(&di)) {
        if (di.data->depth != 32) continue;
        for (xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data); vi.rem; xcb_visualtype_next(&vi)) {
            if (vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR) { *d = 32; return vi.data->visual_id; }
        }
    }
    *d = screen->root_depth;
    return screen->root_visual;
}

static void place(void)
{
    if (!owner || !win) return;
    xcb_translate_coordinates_reply_t *t = xcb_translate_coordinates_reply(xc,
        xcb_translate_coordinates(xc, owner->xwin, root_window, 0, 0), NULL);
    if (!t) return;
    int w = owner->client_w > 0 ? owner->client_w : owner->w;
    int h = owner->client_h > 0 ? owner->client_h : owner->h;
    if (w <= 0 || h <= 0) { free(t); return; }
    uint32_t vals[4] = { (uint32_t)t->dst_x, (uint32_t)t->dst_y, (uint32_t)w, (uint32_t)h };
    xcb_configure_window(xc, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y | XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
    uint32_t stack = XCB_STACK_MODE_ABOVE;
    xcb_configure_window(xc, win, XCB_CONFIG_WINDOW_STACK_MODE, &stack);
    vw = w;
    vh = h;
    free(t);
}

/* Creates the overlay window at a depth and visual; 0 on success. An ARGB window needs
 * its visual's colormap and an explicit border pixel, and some servers still refuse it. */
static int create_window_at(uint8_t d, xcb_visualid_t vis)
{
    win = xcb_generate_id(xc);
    xcb_colormap_t cmap = XCB_NONE;
    /* the values follow the mask's bit order: BACK_PIXEL, BORDER_PIXEL, OVERRIDE_REDIRECT, EVENT_MASK, COLORMAP */
    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_BORDER_PIXEL | XCB_CW_OVERRIDE_REDIRECT | XCB_CW_EVENT_MASK;
    uint32_t vals[5] = { 0, 0, 1, XCB_EVENT_MASK_EXPOSURE, 0 };
    if (d != screen->root_depth) {
        cmap = xcb_generate_id(xc);
        xcb_create_colormap(xc, XCB_COLORMAP_ALLOC_NONE, cmap, root_window, vis);
        mask |= XCB_CW_COLORMAP;
        vals[4] = cmap;
    }
    xcb_void_cookie_t ck = xcb_create_window_checked(xc, d, win, root_window, 0, 0, 1, 1, 0,
                                                    XCB_WINDOW_CLASS_INPUT_OUTPUT, vis, mask, vals);
    xcb_generic_error_t *e = xcb_request_check(xc, ck);
    if (e) {
        free(e);
        if (cmap != XCB_NONE) xcb_free_colormap(xc, cmap);
        win = 0;
        return -1;
    }
    return 0;
}

static void ensure_window(struct window *w)
{
    if (owner == w && win) return;
    keymap_overlay_forget(owner);
    owner = w;
    depth = 0;
    visual = pick_visual(&depth);
    if (depth != 32 || create_window_at(32, visual) < 0) {
        depth = (uint8_t)screen->root_depth;
        visual = screen->root_visual;
        if (create_window_at(depth, visual) < 0) return;
    }
    static const char name[] = "apklayer-keymap";
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof name - 1, name);
    /* no input: an empty input shape, as the Wayland overlay's empty input region */
    xcb_shape_rectangles(xc, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, win, 0, 0, 0, NULL);
    xcb_shape_select_input(xc, win, 1);
    xcb_map_window(xc, win);
    xcb_flush(xc);
}

/* The app window moved or resized (configure event): follow it. */
void keymap_overlay_follow(struct window *w)
{
    if (!win || owner != w) return;
    place();
    xcb_flush(xc);
}

/* An Expose of the overlay (it was uncovered): draw it again. 1 when the event was its. */
int keymap_overlay_event(xcb_generic_event_t *ev)
{
    if (!win || (ev->response_type & 0x7f) != XCB_EXPOSE) return 0;
    xcb_expose_event_t *e = (void *)ev;
    if (e->window != win) return 0;
    if (last_draw && owner) keymap_overlay_draw(owner, last_draw, last_ctx);
    return 1;
}

void keymap_overlay_draw(struct window *w, void (*draw)(cairo_t *, int, int, void *), void *ctx)
{
    if (!w) return;
    ensure_window(w);
    if (!win) return;
    last_draw = draw;
    last_ctx = ctx;
    place();
    int lw = w->cfg_w > 0 ? w->cfg_w : vw, lh = w->cfg_h > 0 ? w->cfg_h : vh;
    if (lw <= 0 || lh <= 0 || vw <= 0 || vh <= 0) return;
    cairo_surface_t *sf = cairo_image_surface_create(CAIRO_FORMAT_ARGB32, vw, vh);
    cairo_t *cr = cairo_create(sf);
    cairo_scale(cr, (double)vw / lw, (double)vh / lh);
    cairo_set_operator(cr, CAIRO_OPERATOR_SOURCE);
    cairo_set_source_rgba(cr, 0, 0, 0, 0);
    cairo_paint(cr);
    cairo_set_operator(cr, CAIRO_OPERATOR_OVER);
    draw(cr, lw, lh, ctx);
    cairo_destroy(cr);
    cairo_surface_flush(sf);
    uint8_t *px = cairo_image_surface_get_data(sf);
    int stride = cairo_image_surface_get_stride(sf);

    xcb_gcontext_t gc = xcb_generate_id(xc);
    xcb_create_gc(xc, gc, win, 0, NULL);
    xcb_put_image(xc, XCB_IMAGE_FORMAT_Z_PIXMAP, win, gc, vw, vh, 0, 0, 0, depth, (uint32_t)(stride * vh), px);
    xcb_free_gc(xc, gc);

    /* the bounding shape from alpha: without a compositor the transparent area would be
     * a black window; with one, the shape only trims what is fully transparent */
    xcb_pixmap_t mask = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 1, mask, win, vw, vh);
    size_t row_bytes = ((size_t)vw + 31) / 32 * 4;
    uint8_t *bits = calloc(row_bytes, (size_t)vh);
    if (bits) {
        for (int y = 0; y < vh; y++)
            for (int x = 0; x < vw; x++)
                if (px[y * stride + x * 4 + 3] > 16)
                    bits[y * row_bytes + x / 8] |= (uint8_t)(0x80 >> (x % 8));
        xcb_gcontext_t mgc = xcb_generate_id(xc);
        xcb_create_gc(xc, mgc, mask, 0, NULL);
        xcb_put_image(xc, XCB_IMAGE_FORMAT_XY_BITMAP, mask, mgc, vw, vh, 0, 0, 0, 1, (uint32_t)(row_bytes * vh), bits);
        xcb_free_gc(xc, mgc);
        xcb_shape_mask(xc, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, win, 0, 0, mask);
        xcb_free_pixmap(xc, mask);
        free(bits);
    }
    cairo_surface_destroy(sf);
    xcb_flush(xc);
}

void keymap_overlay_forget(struct window *w)
{
    if (!win || owner != w) return;
    xcb_unmap_window(xc, win);
    xcb_destroy_window(xc, win);
    xcb_flush(xc);
    win = 0;
    owner = NULL;
    vw = vh = 0;
    last_draw = NULL;
    last_ctx = NULL;
}

/* Test input: the editor's overlay as the PNG the compositor would show (the app's
 * screenshot is SurfaceFlinger's and has no shell overlay). Plain cairo, no window. */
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
