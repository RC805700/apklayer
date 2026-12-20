/* Interfaces not yet implemented in the X11 backend. Keeping the message handlers
 * present means the app never waits for an answer the shell cannot give. */
#include "x11shell.h"

/* Halium's android_wlegl gralloc handles have no X11 path (desktops use dmabuf). */
void window_gralloc_frame(struct window *w, const int32_t *m, uint32_t len, const int *fds, int nfds)
{ (void)w; (void)m; (void)len; (void)fds; (void)nfds; }
void window_gamemode(int on)
{
    for (int i = 0; i < MAX_WINDOWS; i++)
        if (windows[i].xwin) window_set_fullscreen(&windows[i], on);
}

/* The key mapping (docs/KEYMAP.md) is not ported: keys and axes reach the app as
 * themselves. bridge/shell/gamepad.c asks these before it forwards one. */
int keymap_key(struct window *w, int code, int down) { (void)w; (void)code; (void)down; return 0; }
int keymap_abs(struct window *w, int code, int value, int fd) { (void)w; (void)code; (void)value; (void)fd; return 0; }

/* Message: {utf8 window title "\0" utf8 xdg-activation token or ""}. On X11 we
 * approximate xdg_activation_v1 with EWMH _NET_ACTIVE_WINDOW. */
void activate_message(const uint8_t *p, uint32_t len)
{
    char title[128] = { 0 };
    size_t n = len < sizeof title - 1 ? len : sizeof title - 1;
    memcpy(title, p, n);
    for (int i = 0; i < MAX_WINDOWS; i++) {
        struct window *w = &windows[i];
        if (!w->xwin || strncmp(w->title, title, sizeof w->title - 1)) continue;
        xcb_client_message_event_t ev = { 0 };
        ev.response_type = XCB_CLIENT_MESSAGE;
        ev.format = 32;
        ev.window = w->xwin;
        ev.type = atom_net_active;
        ev.data.data32[0] = 1;              /* _NET_ACTIVE_WINDOW source: application */
        ev.data.data32[1] = XCB_CURRENT_TIME;
        xcb_send_event(xc, 0, root_window,
                       XCB_EVENT_MASK_SUBSTRUCTURE_REDIRECT | XCB_EVENT_MASK_SUBSTRUCTURE_NOTIFY,
                       (const char *)&ev);
        xcb_flush(xc);
        return;
    }
}

