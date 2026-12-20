/* Cursors from the desktop's theme (xcb-cursor reads the XCURSOR_ environment variables, as a Wayland client reads its
 * icon theme): the arrow, the I-beam over text fields, and resize arrows over window edges. Pointer capture hides it
 * through XFixes (xi2.c). Without xcb-cursor the server's default cursor stays. */
#include "x11shell.h"

#ifdef HAVE_XCB_CURSOR
#include <xcb/xcb_cursor.h>
#endif

enum { CUR_DEFAULT, CUR_TEXT, CUR_LEFT, CUR_RIGHT, CUR_TOP, CUR_BOTTOM, CUR_TL, CUR_TR, CUR_BL, CUR_BR, CUR_MOVE, CUR_N };

#ifdef HAVE_XCB_CURSOR
static xcb_cursor_t cursors[CUR_N];
static xcb_cursor_context_t *ctx;
static xcb_cursor_t current = XCB_CURSOR_NONE;
#endif
static struct window *current_win;
static int current_kind = -1;

void cursor_init(void)
{
#ifdef HAVE_XCB_CURSOR
    if (xcb_cursor_context_new(xc, screen, &ctx) != 0) { fprintf(stderr, "[x11-shell] no cursor theme\n"); return; }
    static const char *const names[CUR_N] = {
        "default", "text", "left_side", "right_side", "top_side", "bottom_side",
        "top_left_corner", "top_right_corner", "bottom_left_corner", "bottom_right_corner", "fleur" };
    for (int i = 0; i < CUR_N; i++) cursors[i] = xcb_cursor_load_cursor(ctx, names[i]);
    for (int i = 0; i < CUR_N; i++) if (cursors[i] == XCB_CURSOR_NONE) cursors[i] = cursors[CUR_DEFAULT];
    current = cursors[CUR_DEFAULT];
#endif
}

/* Which cursor the pointer position (window-local pixels) calls for: resize arrows near an edge of a floating window. */
static int kind_at(const struct window *w, int x, int y)
{
    if (!w || w->mobile || w->fullscreen) return CUR_DEFAULT;
    const int edge = 8;
    int left = x < edge, right = x > w->client_w - edge, top = y < edge, bottom = y > w->client_h - edge;
    if (left && top) return CUR_TL;
    if (right && top) return CUR_TR;
    if (left && bottom) return CUR_BL;
    if (right && bottom) return CUR_BR;
    if (left) return CUR_LEFT;
    if (right) return CUR_RIGHT;
    if (top) return CUR_TOP;
    if (bottom) return CUR_BOTTOM;
    return CUR_DEFAULT;
}

static void set_cursor(struct window *w, int kind)
{
#ifdef HAVE_XCB_CURSOR
    if (!w || !ctx) return;
    if (w == current_win && kind == current_kind) return;
    current_win = w;
    current_kind = kind;
    current = cursors[kind];
    xcb_change_window_attributes(xc, w->xwin, XCB_CW_CURSOR, &current);
    xcb_flush(xc);
#else
    (void)w; (void)kind;
#endif
}

void cursor_for(struct window *w, int x, int y) { set_cursor(w, kind_at(w, x, y)); }
void cursor_text(struct window *w) { set_cursor(w, CUR_TEXT); }
