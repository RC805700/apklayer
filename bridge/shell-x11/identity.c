/* Window identity: the app a platform dialog belongs to, and the app's icon (_NET_WM_ICON). */
#include "x11shell.h"
#include "appinfo.h"
#include <cairo.h>
#include <limits.h>

/* The app window a dialog belongs to (Wayland's dialog_owner): the focused one, else any other app's. */
struct window *window_dialog_owner(const struct client *c)
{
    if (strcmp(c->pkg, "apklayer.installer")) return NULL;
    if (c->dialog_app[0]) {  /* the host names the app that asked (upstream HELLO suffix) */
        for (int i = 0; i < MAX_WINDOWS; i++) {
            struct window *w = &windows[i];
            if (!w->client || !strcmp(w->client->pkg, c->pkg)) continue;
            if (!strcmp(w->package, c->dialog_app) || !strcmp(w->client->pkg, c->dialog_app)) return w;
        }
        return NULL;
    }
    if (keyboard_focus && keyboard_focus->client && strcmp(keyboard_focus->client->pkg, c->pkg)) return keyboard_focus;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].client && strcmp(windows[i].client->pkg, c->pkg)) return &windows[i];
    return NULL;
}

/* The app's icon (the launcher's PNG) as _NET_WM_ICON: width, height, then ARGB CARD32s. */
void window_set_wm_icon(xcb_window_t xwin, const char *package)
{
    if (!package || !*package) return;
    char path[PATH_MAX];
    const char *xdg = getenv("XDG_DATA_HOME"), *home = getenv("HOME");
    if (xdg && *xdg) snprintf(path, sizeof path, "%s/apklayer/apps/%s/icon.png", xdg, package);
    else snprintf(path, sizeof path, "%s/.local/share/apklayer/apps/%s/icon.png", home ? home : "", package);
    cairo_surface_t *s = cairo_image_surface_create_from_png(path);
    if (cairo_surface_status(s) != CAIRO_STATUS_SUCCESS) { cairo_surface_destroy(s); return; }
    int iw = cairo_image_surface_get_width(s), ih = cairo_image_surface_get_height(s);
    if (iw <= 0 || ih <= 0 || iw > 512 || ih > 512) { cairo_surface_destroy(s); return; }
    cairo_surface_flush(s);
    const unsigned char *data = cairo_image_surface_get_data(s);
    int stride = cairo_image_surface_get_stride(s);
    size_t n = 2 + (size_t)iw * (size_t)ih;
    uint32_t *icon = malloc(n * 4);
    if (icon) {
        icon[0] = (uint32_t)iw; icon[1] = (uint32_t)ih;
        for (int y = 0; y < ih; y++) {
            const uint32_t *row = (const uint32_t *)(data + (size_t)y * (size_t)stride);
            for (int x = 0; x < iw; x++) {
                uint32_t p = row[x];   /* cairo ARGB32: premultiplied, native order */
                uint32_t a = p >> 24, r = (p >> 16) & 0xff, g = (p >> 8) & 0xff, b = p & 0xff;
                if (a && a < 255) {   /* _NET_WM_ICON wants straight ARGB */
                    r = (r * 255 + a / 2) / a; g = (g * 255 + a / 2) / a; b = (b * 255 + a / 2) / a;
                    if (r > 255) r = 255; if (g > 255) g = 255; if (b > 255) b = 255;
                }
                icon[2 + (size_t)y * (size_t)iw + (size_t)x] = (a << 24) | (r << 16) | (g << 8) | b;
            }
        }
        xcb_change_property(xc, XCB_PROP_MODE_REPLACE, xwin, atom_net_wm_icon, XCB_ATOM_CARDINAL, 32, (uint32_t)n, icon);
        free(icon);
    }
    cairo_surface_destroy(s);
}

