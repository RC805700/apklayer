/* X11 window lifecycle and the CONFIGURE/STATE/CLOSE messages the app expects.
 * X11 has no per-surface scale or subsurfaces: windows are 1:1 pixels at scale 100, the window manager
 * owns the frame, and the navigation bar is always composed by the window's display owner (MSG_NAVBAR_LAYER,
 * as on Lipstick), so the app is told its height as a bottom inset and the shell turns presses in that
 * strip into Back. */
#include "x11shell.h"
#include "appinfo.h"
#include <cairo.h>
#include <limits.h>
#include <math.h>
#include <xcb/xcb_icccm.h>
#include <xcb/present.h>
#include <xcb/xfixes.h>

struct window *window_find(struct client *c, int id)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].client == c && windows[i].id == id) return &windows[i];
    return NULL;
}

struct window *window_find_input(struct client *c, int id)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if ((windows[i].proxy ? windows[i].proxy : windows[i].client) == c && W_ID(&windows[i]) == id)
            return &windows[i];
    return NULL;
}

struct window *window_for_window(xcb_window_t xw)
{
    if (!xw) return NULL;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].xwin == xw) return &windows[i];
    return NULL;
}

/* The navigation bar's logical thickness beside a turned app (geometry.c turned_nav). */
static int turned_nav(const struct window *w) { return w->turn && !w->nav_hidden && w->nav_h > 0 ? w->nav_h : 0; }

/* Mobile style and the app's orientation lock (MSG_WINDOW_SIZE) disagree with the window's
 * shape: the app renders in its locked orientation and the display owner composes it turned
 * into the window (geometry.c want_turn; a desktop window is simply resized instead). */
static int want_turn(const struct window *w)
{
    if (!w->mobile || !w->lock || !w->proxy || w->cfg_w <= 0 || w->cfg_h <= 0) return 0;
    if ((w->cfg_w > w->cfg_h) == (w->lock == 1)) return 0;
    return w->lock == 1 ? 90 : 270;
}

/* The app's logical content size: the window's logical size, swapped when it is turned. */
void window_app_size(const struct window *w, int *aw, int *ah)
{
    if (w->turn) { *aw = w->cfg_h - turned_nav(w); *ah = w->cfg_w; }
    else { *aw = w->cfg_w; *ah = w->cfg_h; }
}

/* (x, y) in the window's logical coordinates to the app's content: the inverse of the display's turn. */
void window_to_app(const struct window *w, int *x, int *y)
{
    int sx = *x, sy = *y;
    if (w->turn == 90) { *x = sy; *y = w->cfg_w - sx; }
    else if (w->turn == 270) { *x = w->cfg_h - turned_nav(w) - sy; *y = sx; }
}

/* Logical -> physical pixels of that window (the app renders logical * scale). */
void window_output_px(const struct window *w, int lw, int lh, int *ow, int *oh)
{
    int scale = window_scale(w);
    *ow = (lw * scale + 99) / 100;
    *oh = (lh * scale + 99) / 100;
}

int window_scale(const struct window *w) { return w && w->pref_scale > 0 ? w->pref_scale : window_monitor_scale(w); }

/* The largest output's physical size, APKLAYER_OUTPUT_MM=<w>x<h> (a phone simulated on a desktop, tests). */
static void x11_output_mm(int *w, int *h)
{
    *w = output_mm_w; *h = output_mm_h;
    const char *sim = getenv("APKLAYER_OUTPUT_MM");
    if (sim && sscanf(sim, "%dx%d", w, h) != 2) *w = *h = 0;
}
static void x11_output_px(int *w, int *h)
{
    *w = output_w; *h = output_h;
    const char *sim = getenv("APKLAYER_OUTPUT_PX");
    if (sim && sscanf(sim, "%dx%d", w, h) != 2) { *w = output_w; *h = output_h; }
}

/* The physical density of a handheld's panel (dpi), 0 when the output is not one (as mobile.c). */
static double x11_handheld_dpi(void)
{
    int mw, mh, pw, ph;
    x11_output_mm(&mw, &mh);
    x11_output_px(&pw, &ph);
    if (mw < 20 || mh < 20 || pw <= 0 || ph <= 0) return 0;
    double inches = hypot(mw, mh) / 25.4;
    if (inches < 3 || inches > 9.5) return 0;
    double a = (double)pw / mw, b = (double)ph / mh, c = (double)ph / mw, d = (double)pw / mh;
    if (fabs(a - b) > 0.2 * fmax(a, b) && fabs(c - d) > 0.2 * fmax(c, d)) return 0;
    return hypot(pw, ph) / inches;
}

static int x11_desktop_session(void)
{
    static const char *names[] = { "kde", "gnome", "gnome-classic", "gnome-flashback", "xfce", "x-cinnamon", "cinnamon", "mate", "lxqt", "lxde",
                                   "budgie", "budgie-desktop", "unity", "cosmic", "pantheon", "deepin" };
    if (getenv("APKLAYER_OUTPUT_MM") || getenv("APKLAYER_OUTPUT_PX")) return 0;
    const char *vars[] = { getenv("XDG_CURRENT_DESKTOP"), getenv("XDG_SESSION_DESKTOP"), getenv("DESKTOP_SESSION") };
    for (size_t v = 0; v < 3; v++) {
        if (!vars[v]) continue;
        char list[256]; snprintf(list, sizeof list, "%s", vars[v]);
        for (char *save = NULL, *t = strtok_r(list, ":", &save); t; t = strtok_r(NULL, ":", &save))
            for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!strcasecmp(t, names[i])) return 1;
    }
    return 0;
}

static int x11_mobile_session(void)
{
    static const char *names[] = { "lomiri", "unity8", "ubuntu-touch", "phosh", "plasma-mobile", "plasmamobile", "sailfish", "lipstick", "gnome-mobile" };
    const char *vars[] = { getenv("XDG_CURRENT_DESKTOP"), getenv("XDG_SESSION_DESKTOP"), getenv("DESKTOP_SESSION") };
    for (size_t v = 0; v < 3; v++) {
        if (!vars[v]) continue;
        char list[256]; snprintf(list, sizeof list, "%s", vars[v]);
        for (char *save = NULL, *t = strtok_r(list, ":", &save); t; t = strtok_r(NULL, ":", &save))
            for (size_t i = 0; i < sizeof names / sizeof names[0]; i++) if (!strcasecmp(t, names[i])) return 1;
    }
    const char *plasma = getenv("PLASMA_PLATFORM");
    return (plasma && !strncmp(plasma, "phone", 5)) || access("/etc/sailfish-release", F_OK) == 0;
}

/* WM_AUTO style, as mobile.c's display_mobile(): a mobile session, else a desktop session,
 * else a handheld panel (or no physical size and a phone-sized logical output). */
int x11_display_mobile(void)
{
    if (x11_mobile_session()) return 1;
    if (x11_desktop_session()) return 0;
    if (x11_handheld_dpi() > 0) return 1;
    int mw, mh, pw, ph;
    x11_output_mm(&mw, &mh);
    x11_output_px(&pw, &ph);
    int shortest = pw < ph ? pw : ph;
    return mw <= 0 && shortest > 0 && shortest < 600;
}

/* Android density bucket nearest the screen's real dpi (mobile.c's rule: a handheld panel gets its physical density,
 * a monitor 160 * the UI scale). */
int x11_display_density(void)
{
    static const int dpis[] = { 120, 140, 160, 180, 200, 213, 220, 240, 260, 280, 300, 320, 340, 360, 400, 420, 440, 450, 480, 560, 600, 640 };
    double dpi = x11_handheld_dpi();
    if (dpi <= 0) return 160 * output_scale / 100;
    int best = dpis[0];
    for (size_t i = 0; i < sizeof dpis / sizeof dpis[0]; i++) if (fabs(dpis[i] - dpi) < fabs(best - dpi)) best = dpis[i];
    return best;
}

/* W_NAVBAR (mobile style, or a desktop window with the bar) and the bar's height in logical pixels: Android's 48 dp at the
 * window's density (mobile.c metrics). The display owner composes the bar, so this is the inset the app lays out above. */
int window_has_navbar(const struct window *w)
{
    int deskbar = !w->mobile && (w->navbar_pref == NB_ON || w->navbar_pref == NB_AUTO);
    if (deskbar && w->fullscreen) deskbar = 0;   /* fullscreen: the whole output, no bar (geometry.c window_nav) */
    return (w->mobile || deskbar) && !w->nav_hidden;
}

void window_metrics(struct window *w)
{
    int s = window_scale(w);
    int dpi = window_dpi(w);
    int px = (48 * dpi + 80) / 160;   /* physical pixels of Android's 48 dp bar */
    /* logical pixels like Wayland's mobile.c metrics: nav.c draws it at the scale and
     * window_send_configure converts to the app's pixels */
    w->nav_h = window_has_navbar(w) ? (px * 100 + s / 2) / s : 0;
}

void window_send_configure(struct window *w)
{
    /* The X window is in physical pixels; the app gets logical ones (as a Wayland app at that scale) and renders
     * logical * scale pixels, which is the window's size. */
    int pw = w->client_w > 0 ? w->client_w : w->w;
    int ph = w->client_h > 0 ? w->client_h : w->h;
    int scale = window_scale(w);
    int ow, oh, omw, omh;
    int mi = window_output_dims(w, &ow, &oh, &omw, &omh);
    w->out_idx = mi;
    int dpi = x11_density_dims(ow, oh, omw, omh, scale);
    int cw = pw * 100 / scale;
    int ch = ph * 100 / scale;
    window_metrics(w);
    w->cfg_w = cw; w->cfg_h = ch;          /* the window's logical shape (the panel) */
    w->shown_lw = cw;
    w->scale = scale;
    w->turn = want_turn(w);
    int aw, ah;
    window_app_size(w, &aw, &ah);
    int nav_px = !w->turn ? (w->nav_h * scale + 50) / 100 : 0;   /* the app's pixels (CONFIGURE: navigation bar px) */
    int ime = w->turn ? 0 : w->ime_px;
    /* the output's physical pixels, as Wayland sends (Display.getRealSize / maximum window metrics) */
    int32_t v[10] = { W_ID(w), aw, ah, scale, dpi, nav_px, w->mobile, ow, oh, ime };
    send_msg(W_TARGET(w), MSG_CONFIGURE, v, 10);
    /* the display's owner (the app's window process, vdisplay) needs the window's size too: it composes
     * the app's layers into the output, so a size it never hears leaves SurfaceFlinger scaling the app
     * into the old one (the "dpi changed" look on a window resize). As geometry.c on Wayland: the
     * window's own id, the window's logical size (the stack when turned), and the turn (0, 90, 270). */
    if (w->proxy) {
        int dw = w->turn ? ah : aw;
        int dh = w->turn ? aw + turned_nav(w) : ah;
        send_msg(w->client, MSG_CONFIGURE, (int32_t[]){ w->id, dw, dh, scale, dpi, nav_px, w->mobile, ow, oh, ime, w->turn }, 11);
    }
    send_msg(W_TARGET(w), MSG_DISPLAY, (int32_t[]){ output_refresh_mhz }, 1);
    w->configured = 1;
    nav_update(w);   /* the bar the display composes, at the new size (nav.c) */
    if (!w->framed && w->mapped) window_show_splash(w);   /* a resize during the app's boot: the splash at the new size */
}

/* {id, flags}: bit0 active (focused), bit1 minimized (Android's stop state), as geometry.c */
void window_send_state(struct window *w)
{
    send_msg(W_TARGET(w), MSG_STATE, (int32_t[]){ W_ID(w), (w->activated ? 1 : 0) | (w->minimized ? 2 : 0) }, 2);
}

/* The window manager changed the window's EWMH state: minimized (_NET_WM_STATE_HIDDEN or
 * ICCCM WM_STATE IconicState), maximized, or fullscreen. A desktop leaving fullscreen clears
 * WO_FULLSCREEN's keep_fullscreen, so the app's own fullscreen works from then on (geometry.c). */
void window_check_wm_state(struct window *w)
{
    if (!w->client || !w->xwin) return;
    int hidden = 0, full = 0, maxv = 0, maxh = 0;
    xcb_get_property_reply_t *r = xcb_get_property_reply(xc,
        xcb_get_property(xc, 0, w->xwin, atom_net_wm_state, XCB_ATOM_ATOM, 0, 64), NULL);
    if (r) {
        if (r->format == 32 && r->type == XCB_ATOM_ATOM) {
            int n = xcb_get_property_value_length(r) / 4;
            xcb_atom_t *a = xcb_get_property_value(r);
            for (int i = 0; i < n; i++) {
                if (a[i] == atom_net_wm_state_hidden) hidden = 1;
                else if (a[i] == atom_net_wm_state_fullscreen) full = 1;
                else if (a[i] == atom_net_wm_state_max_v) maxv = 1;
                else if (a[i] == atom_net_wm_state_max_h) maxh = 1;
            }
        }
        free(r);
    }
    if (!hidden) {
        r = xcb_get_property_reply(xc, xcb_get_property(xc, 0, w->xwin, atom_wm_state, XCB_ATOM_ANY, 0, 2), NULL);
        if (r) {
            if (r->format == 32 && r->type == atom_wm_state && xcb_get_property_value_length(r) >= 4)
                hidden = *(uint32_t *)xcb_get_property_value(r) == 3;   /* IconicState */
            free(r);
        }
    }
    if (hidden != w->minimized) {
        w->minimized = hidden;
        if (debug_input) fprintf(stderr, "[x11-shell] window %d %s\n", w->id, hidden ? "minimized" : "restored");
        window_send_state(w);
    }
    int maxed = maxv && maxh;
    if (maxed != w->maximized) {
        w->maximized = maxed;
        if (debug_input) fprintf(stderr, "[x11-shell] window %d %s\n", w->id, maxed ? "maximized" : "restored size");
    }
    if (full) {
        w->fullscreen_seen = 1;
        if (!w->fullscreen) {
            w->fullscreen = 1;
            if (w->configured) window_send_configure(w);
        }
    } else if (w->fullscreen_seen) {
        w->fullscreen_seen = 0;
        if (w->fullscreen) {
            w->fullscreen = 0;
            if (w->keep_fullscreen) {
                w->keep_fullscreen = 0;
                if (debug_input) fprintf(stderr, "[x11-shell] window %d: fullscreen left by the desktop\n", w->id);
            }
            if (w->configured) window_send_configure(w);
        }
    }
}

void window_focus(struct window *w, int focused)
{
    w->activated = focused;
    window_send_state(w);
    if (focused) { last_input_serial++; clipboard_push_to(w); kb_layout_report(1); }
}

void window_close(struct window *w)
{
    if (debug_input) fprintf(stderr, "[x11-shell] close window %d (client fd %d)\n", w->id, w->client ? w->client->fd : -1);
    send_msg(W_TARGET(w), MSG_CLOSE, (int32_t[]){ W_ID(w) }, 1);
    window_destroy(w);
}

void ewmh_state(xcb_window_t xwin, xcb_atom_t state, int on)
{
    xcb_client_message_event_t ev = { 0 };
    ev.response_type = XCB_CLIENT_MESSAGE;
    ev.format = 32;
    ev.window = xwin;
    ev.type = atom_net_wm_state;
    ev.data.data32[0] = on ? 1 : 0;   /* _NET_WM_STATE_ADD / REMOVE */
    ev.data.data32[1] = state;
    xcb_send_event(xc, 0, root_window, XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY, (const char *)&ev);
}

void window_set_fullscreen(struct window *w, int on)
{
    if (w->fullscreen == on) return;
    w->fullscreen = on;
    ewmh_state(w->xwin, atom_net_wm_state_fullscreen, on);
    xcb_flush(xc);
    if (w->configured) window_send_configure(w);   /* the desktop bar hides in fullscreen (window_has_navbar) */
}

/* The default for WO_AUTO (mobile.c): maximized on an x86 PC and on a device with a touchscreen,
 * at the app's own size on other ARM computers. */
static int opens_maximized(void)
{
#if defined(__x86_64__) || defined(__i386__)
    return 1;
#else
    return xi2_seat_touch();
#endif
}

/* How a new window opens (window-open, asked before it is mapped): dialogs keep their own size
 * under WO_AUTO; a window opened fullscreen by the setting ignores the app's own immersive off
 * until F11 or the desktop leaves fullscreen. */
static void window_open_state(struct window *w, int open, int dialog)
{
    if (open == WO_AUTO) open = opens_maximized() && !dialog ? WO_MAXIMIZED : WO_NORMAL;
    if (open == WO_MAXIMIZED && !w->mobile) {
        w->maximized = 1;
        ewmh_state(w->xwin, atom_net_wm_state_max_v, 1);
        ewmh_state(w->xwin, atom_net_wm_state_max_h, 1);
    } else if (open == WO_FULLSCREEN) {
        w->keep_fullscreen = 1;
        window_set_fullscreen(w, 1);
    }
    xcb_flush(xc);
}

void window_set_mode(struct window *w, int mode)
{
    w->mode = mode;
    w->mobile = mode == WM_MOBILE || (mode == WM_AUTO && x11_display_mobile());
    if (w->mobile) {
        ewmh_state(w->xwin, atom_net_wm_state_max_v, 1);
        ewmh_state(w->xwin, atom_net_wm_state_max_h, 1);
    } else {
        ewmh_state(w->xwin, atom_net_wm_state_fullscreen, 0);
        ewmh_state(w->xwin, atom_net_wm_state_max_v, 0);
        ewmh_state(w->xwin, atom_net_wm_state_max_h, 0);
    }
    xcb_flush(xc);
    window_send_configure(w);
}

/* ICCCM size hints: a minimum size and the locked shape while the app fixes its orientation. */
static void apply_size_hints(struct window *w)
{
    xcb_size_hints_t hints = { 0 };
    xcb_icccm_size_hints_set_min_size(&hints, 160, 160);
    if (w->lock && w->cfg_w > 0 && w->cfg_h > 0 && (w->cfg_w > w->cfg_h) == (w->lock == 1))
        xcb_icccm_size_hints_set_aspect(&hints, w->cfg_w, w->cfg_h, w->cfg_w, w->cfg_h);
    xcb_icccm_set_wm_size_hints(xc, w->xwin, XCB_ATOM_WM_NORMAL_HINTS, &hints);
}

/* The app fixed its orientation (MSG_WINDOW_SIZE): the window takes that shape, fitted to
 * 85% of the work area (geometry.c's fit_size), and returns to the shape before when the
 * other orientation is asked for. X11 has no content rotation (turn): a mobile window is
 * maximized and keeps the output's shape. */
void window_request_size(struct window *w, int lw, int lh)
{
    w->lock = lw <= 0 || lh <= 0 ? 0 : lw > lh ? 1 : lw < lh ? 2 : 0;
    apply_size_hints(w);
    if (!w->configured || !w->lock || (w->cfg_w > w->cfg_h) == (w->lock == 1)) {
        if (w->configured && w->turn != want_turn(w)) window_send_configure(w);   /* the lock released: stop turning */
        return;   /* already that shape */
    }
    if (w->mobile) {   /* a phone showing the app in its locked orientation: the display is turned (want_turn) */
        if (w->turn != want_turn(w)) window_send_configure(w);
        return;
    }
    int fw, fh;
    if (w->pre_w > 0 && (w->pre_w > w->pre_h) == (w->lock == 1)) { fw = w->pre_w; fh = w->pre_h; w->pre_w = w->pre_h = 0; }
    else {
        if (!w->pre_w && !w->fullscreen) { w->pre_w = w->cfg_w; w->pre_h = w->cfg_h; }
        int scale = window_scale(w);
        int ow2, oh2, mw2, mh2;
        window_output_dims(w, &ow2, &oh2, &mw2, &mh2);
        int aw = ow2 * 100 / scale, ah = oh2 * 100 / scale - 32;
        int maxw = aw * 85 / 100, maxh = ah * 85 / 100;
        fw = lw; fh = lh;
        if (maxw <= 0 || maxh <= 0 || fw <= 0 || fh <= 0) return;
        if (fw > maxw || fh > maxh) {
            if ((long)lw * maxh > (long)lh * maxw) { fw = maxw; fh = (int)((long)lh * maxw / lw); }
            else { fh = maxh; fw = (int)((long)lw * maxh / lh); }
        }
    }
    if (fw == w->cfg_w && fh == w->cfg_h) return;
    int scale = window_scale(w);
    uint32_t vals[2] = { (uint32_t)((fw * scale + 50) / 100), (uint32_t)((fh * scale + 50) / 100) };
    if (debug_input) fprintf(stderr, "[x11-shell] request size %dx%d lock=%d cfg %dx%d -> %dx%d logical (%ux%u px)\n",
                             lw, lh, w->lock, w->cfg_w, w->cfg_h, fw, fh, vals[0], vals[1]);
    xcb_configure_window(xc, w->xwin, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
    xcb_flush(xc);
}

void window_nav_visible(struct window *w, int visible)
{
    w->nav_hidden = !visible;
    if (w->configured) window_send_configure(w);
}
void window_nav_layer(struct window *w)
{
    if (w->nav_layer) return;
    w->nav_layer = 1;   /* every X11 window: the display composes the bar */
    if (w->configured) nav_update(w);
}

/* The bottom strip of the content is the navigation bar's (touch.c/pointer.c's check against a remote bar). y and the
 * window's size are physical pixels; nav_h is the logical inset the app was told. */
int window_nav_strip(const struct window *w, int y)
{
    int scale = window_scale(w);
    int bar_px = w ? w->nav_h * scale / 100 : 0;
    return w && window_has_navbar(w) && bar_px > 0 && y >= (w->client_h > 0 ? w->client_h : w->h) - bar_px;
}

/* A Back press from the bar (KEYMETA_NAVBAR: the host gives a haptic tick) or a mouse's back button. */
void window_send_back(struct window *w, int from_navbar)
{
    if (!w) return;
    int32_t meta = from_navbar ? KEYMETA_NAVBAR : 0;
    send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), 0, 4, 0, meta }, 5);   /* KEYCODE_BACK down */
    send_msg(W_TARGET(w), MSG_KEY, (int32_t[]){ W_ID(w), 1, 4, 0, meta }, 5);   /* up */
}

void window_press_nav(struct window *w, int pressed)
{
    /* The bar is the display's; the pressed look would need new pixels from it (MSG_NAVBAR_PIXELS), so only the action follows. */
    if (!pressed) window_send_back(w, 1);
}
void window_set_dark(struct window *w, int dark)
{
    if (w->dark == dark) return;
    w->dark = dark;
    if (w->configured) nav_update(w);
}

void window_attach_input(struct client *c, int own_id, const char *title)
{
    snprintf(c->attach_title, sizeof c->attach_title, "%s", title);   /* remembered: the window may not exist yet */
    c->attach_id = own_id;
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        if (w->client && !strcmp(w->title, c->attach_title)) {
            w->proxy = c; w->proxy_id = own_id;
            c->attach_title[0] = 0;
            fprintf(stderr, "[x11-shell] %s took over window '%s'\n", c->pkg, title);
            window_send_configure(w);
            window_send_state(w);
            return;
        }
    }
}

void window_drop_proxy(struct client *c)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].proxy == c) { windows[i].proxy = NULL; windows[i].proxy_id = 0; }
}

void window_destroy(struct window *w)
{
    if (!w->client) return;
    struct client *c = w->client;
    xcb_window_t xwin = w->xwin;
    dnd_source_window_gone(w);  /* an app drag out of this window ends with it */
    pointer_forget_window(w);
    xi2_forget_window(w);
    present_forget_window(w);   /* releases the buffers and filter slots of its presents still in flight */
    if (xwin) {
        xcb_destroy_window(xc, xwin);
        if (pointer_focus == w) pointer_focus = NULL;
        if (keyboard_focus == w) keyboard_focus = NULL;
    }
    fgwin_destroy(w);         /* frame generation releases its held buffers and state first */
    sharpen_win_destroy(w);   /* its helper threads and slots before the buffers they read */
    for (int i = 0; i < DBUF_MAX; i++)
        if (w->dbufs[i].pixmap) xcb_free_pixmap(xc, w->dbufs[i].pixmap);
    if (w->damage_region) xcb_xfixes_destroy_region(xc, w->damage_region);
    nav_destroy(w);
    if (w->map) munmap(w->map, w->map_len);
    if (w->shm_fd >= 0) close(w->shm_fd);
    for (int i = 0; i < 2; i++) if (w->img[i]) xcb_image_destroy(w->img[i]);
    memset(w, 0, sizeof *w);
    (void)c;
}

void window_create(struct client *c, int id, int width, int height, const char *path, const char *title)
{
    struct window *w = window_find(c, id);
    if (w) {
        /* The same window id again: a new buffer (shm) or size (dmabuf), as Wayland's
         * window_buffers does in place - the X window, its WM placement and state stay. */
        if (!path || !*path) {
            w->w = width > 0 ? width : w->w; w->h = height > 0 ? height : w->h;
            if (w->configured) window_send_configure(w);
            return;
        }
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        struct stat st;
        if (fd < 0 || fstat(fd, &st) != 0 || st.st_size < (off_t)((size_t)width * (size_t)height * 4 * 2)) {
            fprintf(stderr, "[x11-shell] window %d: %s: %s\n", id, path, fd < 0 ? strerror(errno) : "file too small");
            if (fd >= 0) close(fd);
            return;
        }
        void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_SHARED, fd, 0);
        if (map == MAP_FAILED) { close(fd); return; }
        if (w->map) munmap(w->map, w->map_len);
        if (w->shm_fd >= 0) close(w->shm_fd);
        w->map = map; w->map_len = (size_t)st.st_size; w->shm_fd = fd;
        w->map_w = width > 0 ? width : w->map_w; w->map_h = height > 0 ? height : w->map_h;
        w->w = w->map_w; w->h = w->map_h;
        w->last_buf = 0; w->have_last = 0;
        fprintf(stderr, "[x11-shell] window %d rebuffered %dx%d\n", id, w->map_w, w->map_h);
        if (w->map_w != w->client_w || w->map_h != w->client_h) {
            uint32_t vals[2] = { (uint32_t)w->map_w, (uint32_t)w->map_h };
            xcb_configure_window(xc, w->xwin, XCB_CONFIG_WINDOW_WIDTH | XCB_CONFIG_WINDOW_HEIGHT, vals);
            xcb_flush(xc);
        } else if (w->configured) window_send_configure(w);
        return;
    }
    for (int i = 0; i < MAX_WINDOWS && !w; i++) if (!windows[i].client) w = &windows[i];
    if (!w) return;
    memset(w, 0, sizeof *w);
    w->client = c; w->id = id;
    int iw = width > 0 ? width : 256, ih = height > 0 ? height : 256;
    w->mode = c->window_mode ? c->window_mode - 1 : WM_AUTO;
    w->mobile = w->mode == WM_MOBILE || (w->mode == WM_AUTO && x11_display_mobile());
    w->navbar_pref = c->navbar_pref;
    w->dark = c->dark;
    w->pref_scale = 0;
    w->test_out_idx = -1;
    /* A floating desktop window opens fitted to 85% of the work area, as Wayland's fit_size: the
     * 720x1280 display a phone app asks for is taller than a monitor (mobile style is maximized). */
    if (!w->mobile) {
        int scale = window_scale(w);
        int lw = iw * 100 / scale, lh = ih * 100 / scale;
        int aw = output_w * 100 / scale, ah = output_h * 100 / scale - 32;
        int maxw = aw * 85 / 100, maxh = ah * 85 / 100;
        if (lw > 0 && lh > 0 && maxw > 0 && maxh > 0 && (lw > maxw || lh > maxh)) {
            int fw = lw, fh = lh;
            if ((long)lw * maxh > (long)lh * maxw) { fw = maxw; fh = (int)((long)lh * maxw / lw); }
            else { fh = maxh; fw = (int)((long)lw * maxh / lh); }
            iw = (fw * scale + 50) / 100; ih = (fh * scale + 50) / 100;
        }
    }
    w->w = iw; w->h = ih;
    w->client_w = w->w; w->client_h = w->h;
    w->shown_lw = w->w;
    w->scale = 100;
    w->out_idx = -1;
    w->shm_fd = -1;
    w->nav.fd = -1;
    w->nav.pressed = -1;   /* NAV_NONE */
    snprintf(w->title, sizeof w->title, "%s", title ? title : "");
    /* A window of a package that already has one is a dialog over it (Android's permission
     * prompt and the like): a tiling WM needs WM_TRANSIENT_FOR and the dialog type, or it
     * makes it a second tile beside the app. The platform's own dialogs (the installer's
     * permission prompts) belong to no app window: they go over the app that asked (the
     * focused one, else any other app's). */
    struct window *owner = window_dialog_owner(c);
    xcb_window_t parent = 0;
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].xwin && windows[i].client && !strcmp(windows[i].client->pkg, c->pkg)) { parent = windows[i].xwin; break; }
    if (!parent && owner) parent = owner->xwin;
    int dialog = parent || !strcmp(c->pkg, "apklayer.installer");
    /* Window identity as on Wayland (window.c + appinfo.c): the app's real label as the
     * title, the package (the desktop entry's StartupWMClass) as WM_CLASS and app_id
     * equivalent, and its icon as _NET_WM_ICON; a dialog keeps its question as the title
     * and takes its owner's identity. */
    char package[256], wm_title[256];
    if (strcmp(c->pkg, "apklayer.installer") == 0) {
        if (owner && owner->client) snprintf(package, sizeof package, "%s", appinfo_package(owner->title[0] ? owner->title : owner->client->pkg));
        else if (c->dialog_app[0]) snprintf(package, sizeof package, "%s", c->dialog_app);
        else snprintf(package, sizeof package, "%s", "apklayer");
        snprintf(wm_title, sizeof wm_title, "%s", w->title);
    } else {
        snprintf(package, sizeof package, "%s", appinfo_package(w->title[0] ? w->title : c->pkg));
        appinfo_label(package, wm_title, sizeof wm_title);
    }
    snprintf(w->package, sizeof w->package, "%s", package);

    uint32_t mask = XCB_CW_BACK_PIXEL | XCB_CW_EVENT_MASK;
    uint32_t values[2] = { screen->black_pixel, XCB_EVENT_MASK_STRUCTURE_NOTIFY | XCB_EVENT_MASK_FOCUS_CHANGE |
        XCB_EVENT_MASK_EXPOSURE | XCB_EVENT_MASK_KEY_PRESS | XCB_EVENT_MASK_KEY_RELEASE |
        XCB_EVENT_MASK_BUTTON_PRESS | XCB_EVENT_MASK_BUTTON_RELEASE | XCB_EVENT_MASK_POINTER_MOTION |
        XCB_EVENT_MASK_ENTER_WINDOW | XCB_EVENT_MASK_LEAVE_WINDOW | XCB_EVENT_MASK_PROPERTY_CHANGE };
    w->xwin = xcb_generate_id(xc);
    xcb_create_window(xc, 24, w->xwin, root_window, 0, 0, w->w, w->h, 0,
                      XCB_WINDOW_CLASS_INPUT_OUTPUT, screen->root_visual, mask, values);
    w->map_w = w->w; w->map_h = w->h;
    dnd_init_window(w->xwin);

    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, XCB_ATOM_WM_NAME, XCB_ATOM_STRING, 8, strlen(wm_title), wm_title);
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, atom_net_wm_name, atom_utf8, 8, strlen(wm_title), wm_title);
    char cls[513];
    size_t plen = strlen(package); if (plen > 254) plen = 254;
    memcpy(cls, package, plen); cls[plen] = 0; memcpy(cls + plen + 1, package, plen); cls[plen + 1 + plen] = 0;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, XCB_ATOM_WM_CLASS, XCB_ATOM_STRING, 8, (uint32_t)(2 * plen + 2), cls);
    window_set_wm_icon(w->xwin, package);
    uint32_t pid = (uint32_t)c->pid;
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, atom_net_wm_pid, XCB_ATOM_CARDINAL, 32, 1, &pid);
    xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, atom_wm_protocols, XCB_ATOM_ATOM, 32, 1, &atom_wm_delete);
    if (parent) xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, XCB_ATOM_WM_TRANSIENT_FOR, XCB_ATOM_WINDOW, 32, 1, &parent);
    if (dialog) xcb_change_property(xc, XCB_PROP_MODE_REPLACE, w->xwin, atom_net_wm_window_type, XCB_ATOM_ATOM, 32, 1, &atom_net_wm_window_type_dialog);

    apply_size_hints(w);
    if (w->mobile) {
        ewmh_state(w->xwin, atom_net_wm_state_max_v, 1);
        ewmh_state(w->xwin, atom_net_wm_state_max_h, 1);
    }
    if (have_present) {
        w->present_eid = xcb_generate_id(xc);
        xcb_present_select_input(xc, w->present_eid, w->xwin, XCB_PRESENT_EVENT_MASK_COMPLETE_NOTIFY);
    }
    xcb_flush(xc);

    if (path && *path) {
        int fd = open(path, O_RDONLY | O_CLOEXEC);
        if (fd >= 0) {
            struct stat st;
            if (!fstat(fd, &st) && st.st_size > 0) {
                void *map = mmap(NULL, st.st_size, PROT_READ, MAP_SHARED, fd, 0);
                if (map != MAP_FAILED) { w->map = map; w->map_len = st.st_size; w->shm_fd = fd; }
                else close(fd);
            } else close(fd);
        }
    }
    fprintf(stderr, "[x11-shell] window %d for %s: %dx%d '%s' (%s)\n", id, c->pkg, w->w, w->h, w->title, package);
    if (gamemode_wanted()) window_set_fullscreen(w, 1);   /* SteamOS Game Mode: fullscreen, as on Wayland */
    else window_open_state(w, c->window_open, dialog);
    window_send_configure(w);
    window_show_splash(w);   /* maps at once with the app's logo until its first frame */
    /* WMs like KWin honour _NET_WM_STATE before the map, others (mwm) only once the client
     * is managed: ask again now that the map request is queued. */
    if (w->mobile || w->maximized) {
        ewmh_state(w->xwin, atom_net_wm_state_max_v, 1);
        ewmh_state(w->xwin, atom_net_wm_state_max_h, 1);
    }
    if (w->fullscreen) ewmh_state(w->xwin, atom_net_wm_state_fullscreen, 1);
    if (w->mobile || w->maximized || w->fullscreen) xcb_flush(xc);
    /* an app that asked to attach before the window was created (window_attach_input) */
    for (int i = 0; i < MAX_CLIENTS; i++)
        if (clients[i].fd >= 0 && clients[i].attach_title[0] && !strcmp(clients[i].attach_title, w->title))
            window_attach_input(&clients[i], clients[i].attach_id, w->title);
}
