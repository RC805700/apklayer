/* The navigation bar of a mobile-style window (navbar.h): its subsurface and buffer, like the title bar (decor.c). The drawing is
 * navbar_draw.c, shared with the X11 shell (which sends the pixels to the display owner). */
#define _GNU_SOURCE
#include "navbar.h"

#include <cairo.h>
#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>
#include "viewporter-client-protocol.h"
#include "navbar_draw.h"

static struct wl_compositor *compositor;
static struct wl_subcompositor *subcompositor;
static struct wl_shm *shm;
static struct wp_viewporter *viewporter;

/* phoc's thumbnails (Phosh's overview) paint every surface at the window's top-left corner, so there the bar's surface is the whole window,
 * transparent above the bar */
static int full_window(void)
{
    const char *d = getenv("XDG_CURRENT_DESKTOP");
    return d && strstr(d, "Phosh");
}

void navbar_setup(struct wl_compositor *c, struct wl_subcompositor *sc, struct wl_shm *s, struct wp_viewporter *vp)
{
    compositor = c;
    subcompositor = sc;
    shm = s;
    viewporter = vp;
}

void navbar_create(struct navbar *n, struct wl_surface *parent)
{
    memset(n, 0, sizeof *n);
    n->pressed = NAV_NONE;
    if (!subcompositor) return;
    n->surface = wl_compositor_create_surface(compositor);
    n->sub = wl_subcompositor_get_subsurface(subcompositor, n->surface, parent);
    wl_subsurface_set_desync(n->sub);  /* redrawn independently of the app's frames */
    if (viewporter) n->viewport = wp_viewporter_get_viewport(viewporter, n->surface);
}

void navbar_set_remote(struct navbar *n, void (*send)(void *ctx, int fd, int pw, int ph), void *ctx)
{
    if (n->surface || n->remote) return;
    n->remote = 1;
    n->send = send;
    n->ctx = ctx;
}

int navbar_hit(const struct navbar *n, int x)
{
    if ((!n->surface && !n->remote) || x < 0 || x >= n->lw) return NAV_NONE;
    if (x < n->lw * 3 / 8) return NAV_BACK;
    return NAV_BAR;
}

void navbar_update(struct navbar *n, int y, int lw, int lh, int scale, int dark, int pressed)
{
    if ((!n->surface && !n->remote) || lw <= 0 || lh <= 0) return;
    int top = n->sub && !n->remote && y > 0 && full_window() ? y : 0;  /* transparent rows above the bar, in the same surface */
    int moved = n->sub && y != n->y && n->shown;
    if (n->sub && (y != n->y || !n->shown)) { wl_subsurface_set_position(n->sub, 0, y - top); n->y = y; }
    /* Lomiri's screenshot of the X23 showed the bar 20 px low (the first configure is 1528 px, the next 1508: the first position, 1444, not the last, 1424)
     * though the shell sent set_position(0, 1424) and committed the parent: a commit of the bar's own surface after a move */
    if (n->shown && n->top == top && n->lw == lw && n->lh == lh && n->scale == scale && n->dark == dark && n->pressed == pressed) { if (moved) wl_surface_commit(n->surface); return; }
    int s = scale > 0 ? scale : 100;
    if (!n->viewport && !n->remote) s = (s + 50) / 100 * 100;  /* without wp_viewporter: whole multiples only (wl_surface.set_buffer_scale) */
    int pw = (lw * s + 99) / 100, ph = ((top + lh) * s + 99) / 100, skip = top * s / 100;
    size_t len = (size_t)pw * ph * 4;
    if (!n->map || n->top != top || n->lw != lw || n->lh != lh || n->scale != scale) {
        int fd = memfd_create("apklayer-navbar", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)len) < 0) { if (fd >= 0) close(fd); return; }
        void *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) { close(fd); return; }
        if (n->map) munmap(n->map, n->map_len);
        n->map = map;
        n->map_len = len;
        if (n->remote) {  /* the memfd itself goes to the display owner */
            if (n->fd > 0) close(n->fd);
            n->fd = fd;
        } else {
            struct wl_shm_pool *pool = wl_shm_create_pool(shm, fd, (int32_t)len);
            struct wl_buffer *buf = wl_shm_pool_create_buffer(pool, 0, pw, ph, pw * 4, top ? WL_SHM_FORMAT_ARGB8888 : WL_SHM_FORMAT_XRGB8888);
            wl_shm_pool_destroy(pool);
            close(fd);
            if (n->buffer) wl_buffer_destroy(n->buffer);
            n->buffer = buf;
            if (n->viewport) wp_viewport_set_destination(n->viewport, lw, top + lh);
            else wl_surface_set_buffer_scale(n->surface, s / 100);
            if (top) {  /* input and opacity: the bar only */
                struct wl_region *r = wl_compositor_create_region(compositor);
                wl_region_add(r, 0, top, lw, lh);
                wl_surface_set_input_region(n->surface, r);
                wl_surface_set_opaque_region(n->surface, r);
                wl_region_destroy(r);
            }
        }
    }
    n->top = top;
    n->lw = lw;
    n->lh = lh;
    n->scale = scale;
    n->dark = dark;
    n->pressed = pressed;
    navbar_draw_pixels((uint32_t *)n->map + (size_t)skip * pw, pw, ph - skip, lw, lh, dark, pressed);
    n->shown = 1;
    if (n->remote) { n->send(n->ctx, n->fd, pw, ph); return; }
    wl_surface_attach(n->surface, n->buffer, 0, 0);
    wl_surface_damage_buffer(n->surface, 0, 0, pw, ph);
    wl_surface_commit(n->surface);
}

void navbar_hide(struct navbar *n)
{
    if ((!n->surface && !n->remote) || !n->shown) return;
    n->shown = 0;
    if (n->remote) { n->send(n->ctx, -1, 0, 0); return; }
    wl_surface_attach(n->surface, NULL, 0, 0);  /* unmapped: the content under it shows and takes the input */
    wl_surface_commit(n->surface);
}

void navbar_destroy(struct navbar *n)
{
    if (n->remote) {
        navbar_hide(n);  /* its layer goes */
        if (n->fd > 0) close(n->fd);
    }
    if (n->buffer) wl_buffer_destroy(n->buffer);
    if (n->map) munmap(n->map, n->map_len);
    if (n->viewport) wp_viewport_destroy(n->viewport);
    if (n->sub) wl_subsurface_destroy(n->sub);
    if (n->surface) wl_surface_destroy(n->surface);
    memset(n, 0, sizeof *n);
    n->pressed = NAV_NONE;
}
