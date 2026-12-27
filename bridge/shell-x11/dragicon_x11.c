/* The picture under the pointer while an app's drag is on the desktop (MSG_DRAG_ICON, before
 * its MSG_DRAG_OUT): the app's drag shadow, shown as an override-redirect X window that follows
 * the pointer. Its input shape is empty, so XDND target lookup and the pointer go through it;
 * on an ARGB visual with a compositor it blends, and without one its alpha crops the bounding
 * shape. The pixels travel as premultiplied RGBA in a file of the clip directory. */
#include "x11shell.h"
#include <xcb/shape.h>

#define ICON_MAX 1024  /* pixels per side */

struct drag_icon { int32_t w, h, x, y; uint8_t *pixels; };  /* pixels: BGRA premultiplied, as X wants */
static struct drag_icon pending, active;                    /* pending: MSG_DRAG_ICON; active: shown */
static xcb_window_t win;
static xcb_colormap_t win_cmap = XCB_NONE;
static xcb_visualid_t visual;
static uint8_t depth;

/* A 32-bit TrueColor visual for ARGB blending under a compositor, else the screen's. */
static xcb_visualid_t pick_visual(uint8_t *d)
{
    xcb_depth_iterator_t di = xcb_screen_allowed_depths_iterator(screen);
    for (; di.rem; xcb_depth_next(&di)) {
        if (di.data->depth != 32) continue;
        for (xcb_visualtype_iterator_t vi = xcb_depth_visuals_iterator(di.data); vi.rem; xcb_visualtype_next(&vi))
            if (vi.data->_class == XCB_VISUAL_CLASS_TRUE_COLOR) { *d = 32; return vi.data->visual_id; }
    }
    *d = screen->root_depth;
    return screen->root_visual;
}

static int create_window_at(uint8_t d, xcb_visualid_t vis)
{
    win = xcb_generate_id(xc);
    xcb_colormap_t cmap = XCB_NONE;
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
    win_cmap = cmap;
    return 0;
}

/* {i32 w, i32 h, i32 hot x, i32 hot y} + the path of w * h premultiplied RGBA pixels in the clip directory */
void dragicon_set(const uint8_t *p, uint32_t len)
{
    int32_t v[4];
    free(pending.pixels);
    pending.pixels = NULL;
    if (len <= sizeof v || p[len - 1]) return;
    memcpy(v, p, sizeof v);
    size_t got = 0;
    uint8_t *pixels = (uint8_t *)clip_take_file((const char *)p + sizeof v, (size_t)ICON_MAX * ICON_MAX * 4, &got);
    if (!pixels || v[0] <= 0 || v[1] <= 0 || v[0] > ICON_MAX || v[1] > ICON_MAX || got != (size_t)v[0] * (size_t)v[1] * 4) {
        free(pixels);
        return;
    }
    for (size_t i = 0; i < got; i += 4) { uint8_t r = pixels[i]; pixels[i] = pixels[i + 2]; pixels[i + 2] = r; }
    pending = (struct drag_icon){ v[0], v[1], v[2], v[3], pixels };
}

static void draw_icon(void)
{
    if (!win || !active.pixels) return;
    xcb_gcontext_t gc = xcb_generate_id(xc);
    xcb_create_gc(xc, gc, win, 0, NULL);
    xcb_put_image(xc, XCB_IMAGE_FORMAT_Z_PIXMAP, win, gc, (uint16_t)active.w, (uint16_t)active.h, 0, 0, 0, depth,
                  (uint32_t)((size_t)active.w * 4 * (size_t)active.h), active.pixels);
    xcb_free_gc(xc, gc);
}

/* The alpha of the icon as a 1-bit bounding shape: without a compositor fully transparent pixels are clipped. */
static void shape_icon(void)
{
    xcb_pixmap_t mask = xcb_generate_id(xc);
    xcb_create_pixmap(xc, 1, mask, win, (uint16_t)active.w, (uint16_t)active.h);
    size_t row_bytes = ((size_t)active.w + 31) / 32 * 4;
    uint8_t *bits = calloc(row_bytes, (size_t)active.h);
    if (bits) {
        for (int y = 0; y < active.h; y++)
            for (int x = 0; x < active.w; x++)
                if (active.pixels[((size_t)y * (size_t)active.w + (size_t)x) * 4 + 3] > 16)
                    bits[(size_t)y * row_bytes + (size_t)x / 8] |= (uint8_t)(0x80 >> ((size_t)x % 8));
        xcb_gcontext_t mgc = xcb_generate_id(xc);
        xcb_create_gc(xc, mgc, mask, 0, NULL);
        xcb_put_image(xc, XCB_IMAGE_FORMAT_XY_BITMAP, mask, mgc, (uint16_t)active.w, (uint16_t)active.h, 0, 0, 0, 1,
                      (uint32_t)(row_bytes * (size_t)active.h), bits);
        xcb_free_gc(xc, mgc);
        xcb_shape_mask(xc, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_BOUNDING, win, 0, 0, mask);
        free(bits);
    }
    xcb_free_pixmap(xc, mask);
}

void dragicon_show(int scale)
{
    (void)scale;  /* the icon's pixels are physical, as the X11 pointer and root coordinates are */
    dragicon_done();
    if (!pending.pixels) return;
    active = pending;
    pending = (struct drag_icon){ 0 };
    depth = 0;
    visual = pick_visual(&depth);
    if (depth != 32 || create_window_at(32, visual) < 0) {
        depth = (uint8_t)screen->root_depth;
        visual = screen->root_visual;
        if (create_window_at(depth, visual) < 0) { free(active.pixels); active = (struct drag_icon){ 0 }; return; }
    }
    static const char name[] = "apklayer-dragicon";
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, win, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, sizeof name - 1, name);
    uint32_t vals[2] = { (uint32_t)active.w, (uint32_t)active.h };
    xcb_configure_window(xc, win, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
    /* no input: the drag icon must never take the pointer (XDND target lookup sees through it) */
    xcb_shape_rectangles(xc, XCB_SHAPE_SO_SET, XCB_SHAPE_SK_INPUT, XCB_CLIP_ORDERING_UNSORTED, win, 0, 0, 0, NULL);
    shape_icon();
    xcb_query_pointer_reply_t *q = xcb_query_pointer_reply(xc, xcb_query_pointer(xc, root_window), NULL);
    int rx = q ? q->root_x : 0, ry = q ? q->root_y : 0;
    free(q);
    uint32_t xy[2] = { (uint32_t)(rx - active.x), (uint32_t)(ry - active.y) };
    xcb_configure_window(xc, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
    xcb_map_window(xc, win);
    xcb_flush(xc);
    draw_icon();
    xcb_flush(xc);
    if (debug_input) fprintf(stderr, "[x11-shell] drag icon %dx%d\n", active.w, active.h);
}

void dragicon_move(int root_x, int root_y)
{
    if (!win || !active.pixels) return;
    uint32_t xy[2] = { (uint32_t)(root_x - active.x), (uint32_t)(root_y - active.y) };
    xcb_configure_window(xc, win, XCB_CONFIG_WINDOW_X | XCB_CONFIG_WINDOW_Y, xy);
    xcb_flush(xc);
}

void dragicon_done(void)
{
    if (win) {
        xcb_unmap_window(xc, win);
        xcb_destroy_window(xc, win);
        if (win_cmap != XCB_NONE) { xcb_free_colormap(xc, win_cmap); win_cmap = XCB_NONE; }
        xcb_flush(xc);
        win = 0;
    }
    free(active.pixels);
    active = (struct drag_icon){ 0 };
}

void dragicon_discard(void)
{
    dragicon_done();
    free(pending.pixels);
    pending = (struct drag_icon){ 0 };
}

int dragicon_event(xcb_generic_event_t *ev)
{
    if (!win || (ev->response_type & 0x7f) != XCB_EXPOSE) return 0;
    xcb_expose_event_t *e = (void *)ev;
    if (e->window != win) return 0;
    if (e->count == 0) { draw_icon(); xcb_flush(xc); }
    return 1;
}
