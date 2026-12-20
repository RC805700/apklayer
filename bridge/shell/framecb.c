/* The refresh callback frame generation paces on, on Wayland: wl_surface.frame's next-refresh
 * callback wrapped so framegen.c is the same on every backend (framecb_x11.c is the X11 one). */
#include "shell.h"
#include "framegen_int.h"

struct fgc_cb {
    struct wl_callback *wl;
    void (*done)(void *data, uint32_t ms);
    void *data;
};

static void frame_done(void *d, struct wl_callback *cb, uint32_t ms)
{
    struct fgc_cb *c = d;
    wl_callback_destroy(cb);
    void (*done)(void *, uint32_t) = c->done;
    void *data = c->data;
    free(c);
    if (done) done(data, ms);
}
static const struct wl_callback_listener frame_listener = { frame_done };

struct fgc_cb *fgc_cb_request(void (*done)(void *data, uint32_t ms), void *data)
{
    struct fgwin *fg = data;
    struct fgc_cb *c = calloc(1, sizeof *c);
    if (!c) return NULL;
    c->done = done;
    c->data = data;
    c->wl = wl_surface_frame(fg->w->surface);
    wl_callback_add_listener(c->wl, &frame_listener, c);
    return c;
}

void fgc_cb_cancel(struct fgc_cb *c)
{
    if (!c) return;
    if (c->wl) wl_callback_destroy(c->wl);
    free(c);
}

/* Keep the callbacks coming while the same picture stays on screen. */
void fgc_commit(struct fgwin *fg)
{
    surface_damage(fg->w->surface, 0, 0, 1, 1);
    wl_surface_commit(fg->w->surface);
}
