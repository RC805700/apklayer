/* The navigation bar on X11. A window has no subsurface here, so the display owner
 * composes the bar into the app's frames and the shell draws it (navbar_draw.c: cairo)
 * into a memfd it sends as MSG_NAVBAR_PIXELS (shell.h 116), as the Wayland shell does
 * for a remote bar (bridge/shell/mobile.c nav_send). Press feedback: a press in the
 * strip redraws the bar with the button's ripple; releasing over the button is Back. */
#include "x11shell.h"
#include "navbar_draw.h"

enum { NAV_NONE = -1, NAV_BAR = 0, NAV_BACK = 1 };  /* navbar.h's values, without its Wayland types */

/* Redraws and sends the bar; hides the display's layer when the window has none. */
void nav_update(struct window *w)
{
    if (!w || !w->client) return;
    if (!window_has_navbar(w) || w->nav_hidden || w->nav_h <= 0) {
        if (w->nav.shown) {
            w->nav.shown = 0;
            send_msg_fd(w->client, MSG_NAVBAR_PIXELS, (int32_t[]){ w->id, -1, 0, 0 }, 3, -1);
        }
        return;
    }
    int lw = w->cfg_w > 0 ? w->cfg_w : w->w, lh = w->nav_h;
    int scale = output_scale > 0 ? output_scale : 100;
    if (lw <= 0 || lh <= 0) return;
    int pw = (lw * scale + 99) / 100, ph = (lh * scale + 99) / 100;
    size_t len = (size_t)pw * ph * 4;
    if (!w->nav.map || w->nav.lw != lw || w->nav.lh != lh || w->nav.scale != scale) {
        int fd = memfd_create("apklayer-navbar", MFD_CLOEXEC);
        if (fd < 0 || ftruncate(fd, (off_t)len) < 0) { if (fd >= 0) close(fd); return; }
        void *map = mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) { close(fd); return; }
        if (w->nav.map) munmap(w->nav.map, w->nav.len);
        if (w->nav.fd >= 0) close(w->nav.fd);
        w->nav.map = map;
        w->nav.len = len;
        w->nav.fd = fd;
    }
    w->nav.lw = lw;
    w->nav.lh = lh;
    w->nav.scale = scale;
    w->nav.dark = w->dark;
    navbar_draw_pixels(w->nav.map, pw, ph, lw, lh, w->dark, w->nav.pressed);
    w->nav.shown = 1;
    send_msg_fd(w->client, MSG_NAVBAR_PIXELS, (int32_t[]){ w->id, pw, ph }, 3, w->nav.fd);
}

/* x: pointer x in the window (physical pixels). pressed: the button went down (1) or up (0). */
void nav_press(struct window *w, int x, int pressed)
{
    if (!w || !window_has_navbar(w) || w->nav_hidden) return;
    int scale = output_scale > 0 ? output_scale : 100;
    int lx = x * 100 / scale;
    int hit = lx < w->cfg_w * 3 / 8 ? NAV_BACK : NAV_BAR;
    if (pressed) {
        w->nav.pressed = hit;
        nav_update(w);
    } else {
        int held = w->nav.pressed;
        w->nav.pressed = NAV_NONE;
        nav_update(w);
        if (held != NAV_NONE && held == hit) window_press_nav(w, 0);  /* the button acts when let go over it */
    }
}

/* A finger on the bar: down shows the ripple, up acts only when it lifted over the bar. */
void nav_touch(struct window *w, int down, int inside)
{
    if (!w || !window_has_navbar(w) || w->nav_hidden) return;
    if (down) { w->nav.pressed = NAV_BACK; nav_update(w); }
    else {
        int held = w->nav.pressed;
        w->nav.pressed = NAV_NONE;
        nav_update(w);
        if (held == NAV_BACK && inside) window_press_nav(w, 0);
    }
}

void nav_destroy(struct window *w)
{
    if (w->nav.map) munmap(w->nav.map, w->nav.len);
    if (w->nav.fd >= 0) close(w->nav.fd);
    memset(&w->nav, 0, sizeof w->nav);
    w->nav.fd = -1;
    w->nav.pressed = NAV_NONE;
}
