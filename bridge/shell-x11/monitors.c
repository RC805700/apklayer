/* The monitors of the X screen (RandR 1.5: geometry and physical size of each) and what
 * each window's output is: a window on a monitor gets its pixel size, physical size and
 * density; moving it to another monitor reconfigures the app for that output. The scale
 * itself is the session's Xft.dpi (X11 has no per-monitor scale setting). */
#include "x11shell.h"
#include <math.h>
#include <xcb/randr.h>
#include <stdlib.h>

/* ---- monitors (RandR 1.5): each window's output is the monitor it is on (size, physical size and density); a move to another monitor reconfigures it ---- */
#define X11_MAX_MONITORS 8
struct x11_monitor { int x, y, w, h, mmw, mmh, primary; };
static struct x11_monitor monitors[X11_MAX_MONITORS];
static int nmon;

void x11_monitors_reload(void)
{
    nmon = 0;
    if (have_randr) {
        xcb_randr_get_monitors_reply_t *r = xcb_randr_get_monitors_reply(xc,
            xcb_randr_get_monitors(xc, root_window, 1), NULL);
        if (r) {
            xcb_randr_monitor_info_iterator_t it = xcb_randr_get_monitors_monitors_iterator(r);
            for (; it.rem && nmon < X11_MAX_MONITORS; xcb_randr_monitor_info_next(&it)) {
                const xcb_randr_monitor_info_t *m = it.data;
                if (m->width <= 0 || m->height <= 0) continue;
                monitors[nmon++] = (struct x11_monitor){ m->x, m->y, m->width, m->height, (int)m->width_in_millimeters, (int)m->height_in_millimeters, m->primary };
            }
            free(r);
        }
    }
    if (!nmon) monitors[nmon++] = (struct x11_monitor){ 0, 0, screen->width_in_pixels, screen->height_in_pixels,
                                                        screen->width_in_millimeters, screen->height_in_millimeters, 1 };
}

static int monitor_for_window(const struct window *w)
{
    if (nmon <= 1) return 0;
    int x = 0, y = 0;
    xcb_translate_coordinates_reply_t *t = xcb_translate_coordinates_reply(xc,
        xcb_translate_coordinates(xc, w->xwin, root_window, 0, 0), NULL);
    if (t) { x = t->dst_x; y = t->dst_y; free(t); }
    int cx = x + (w->client_w > 0 ? w->client_w : w->w) / 2, cy = y + (w->client_h > 0 ? w->client_h : w->h) / 2;
    int best = 0;
    for (int i = 0; i < nmon; i++) {
        if (cx >= monitors[i].x && cx < monitors[i].x + monitors[i].w && cy >= monitors[i].y && cy < monitors[i].y + monitors[i].h) return i;
        if (monitors[i].primary) best = i;
    }
    return best;
}

int window_monitor_index(const struct window *w) { return monitor_for_window(w); }
/* Test input (TEST_OUTPUT): the window moved to the index-th monitor, -1: the real one; 0 done, -2 no such monitor. */
int window_test_output(struct window *w, int index)
{
    if (index >= nmon) return -2;
    w->test_out_idx = index;
    window_send_configure(w);
    return 0;
}


/* The window's monitor size in pixels and mm; APKLAYER_OUTPUT_MM/PX simulate a handheld on one screen (tests). */
int window_output_dims(const struct window *w, int *ow, int *oh, int *omw, int *omh)
{
    int i = (w->test_out_idx >= 0 && w->test_out_idx < nmon) ? w->test_out_idx : monitor_for_window(w);
    *ow = monitors[i].w; *oh = monitors[i].h; *omw = monitors[i].mmw; *omh = monitors[i].mmh;
    const char *sim = getenv("APKLAYER_OUTPUT_MM");
    if (sim) { int a, b; if (sscanf(sim, "%dx%d", &a, &b) == 2) { *omw = a; *omh = b; } }
    sim = getenv("APKLAYER_OUTPUT_PX");
    if (sim) { int a, b; if (sscanf(sim, "%dx%d", &a, &b) == 2) { *ow = a; *oh = b; } }
    return i;
}

/* Android's density bucket for a panel (mobile.c's rule): a handheld panel gets its physical density, a monitor 160 * the UI scale. */
int x11_density_dims(int ow, int oh, int mw, int mh, int scale)
{
    static const int dpis[] = { 120, 140, 160, 180, 200, 213, 220, 240, 260, 280, 300, 320, 340, 360, 400, 420, 440, 450, 480, 560, 600, 640 };
    double inches = mw >= 20 && mh >= 20 && ow > 0 && oh > 0 ? hypot(mw, mh) / 25.4 : 0;
    if (inches >= 3 && inches <= 9.5) {
        double dpi = hypot(ow, oh) / inches;
        int best = dpis[0];
        for (size_t i = 0; i < sizeof dpis / sizeof dpis[0]; i++) if (fabs(dpis[i] - dpi) < fabs(best - dpi)) best = dpis[i];
        return best;
    }
    return 160 * (scale > 0 ? scale : 100) / 100;
}

int window_dpi(const struct window *w)
{
    int ow, oh, mw, mh;
    window_output_dims(w, &ow, &oh, &mw, &mh);
    return x11_density_dims(ow, oh, mw, mh, window_scale(w));
}

